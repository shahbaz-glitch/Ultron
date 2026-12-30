#if !defined(__ANDROID__)
#error "This universal runtime targets Android only."
#endif

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <GLES3/gl3.h>

#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/EventListener.h>

#include "api.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

struct api::RegistryAccess {
    static const std::vector<api::ModuleEntry>& freezeAndGet() {
        api::Registry::frozenFlag().store(true, std::memory_order_release);
        return api::Registry::entries();
    }
};

namespace {

// -----------------------------------------------------------------------------
// Runtime State (Reset Cleanly on Every Android Activity Entry)
// -----------------------------------------------------------------------------

constexpr int kFallbackWidth            = 1280;
constexpr int kFallbackHeight           = 720;
constexpr Sint32 kRetryWaitMs           = 8;
constexpr Sint32 kRecoveryRetryWaitMs   = 16;
constexpr Sint32 kFallbackWakeWaitMs    = 100;
constexpr size_t kMaxPendingTasks       = 2048;
constexpr int kMaxRebindFailures        = 15;
constexpr int kMaxRecoveryAttempts      = 30;
constexpr uint64_t kDropLogInterval     = 256;

struct RuntimeModule {
    const api::ModuleEntry* entry = nullptr;
    bool initAttempted = false;
    bool initialized = false;
};

enum class RecoverResult { Ok, Retry, Fatal };
enum class FrameResult   { Presented, Retry, Fatal };

std::atomic_bool g_running{true};
std::atomic_bool g_paused{false};
std::atomic_bool g_low_memory{false};
std::atomic_bool g_accept_tasks{false};
std::atomic_bool g_in_frame{false};
std::atomic_bool g_context_dirty{false};
std::atomic_bool g_context_lost{false};
std::atomic_bool g_metrics_dirty{true};
std::atomic_bool g_teardown_complete{false};
std::atomic<Uint32> g_wake_event_type{0};

std::atomic<int> g_width{kFallbackWidth};
std::atomic<int> g_height{kFallbackHeight};
std::atomic<float> g_dpi{1.0f};
std::atomic<float> g_fps{60.0f};
std::atomic<float> g_refresh_rate{60.0f};

std::thread::id g_main_thread_id{};
std::mutex g_pause_mutex;
std::condition_variable g_pause_cv;

SDL_Window* g_window = nullptr;
SDL_GLContext g_gl_context = nullptr;
Rml::Context* g_rml = nullptr;
api::SafeArea g_safe_area{};

bool g_pause_notified = false;
bool g_terminating = false;
bool g_resume_reset = false;
bool g_vsync_enabled = false;
bool g_graphics_available = false;
bool g_swap_error_logged = false;
int g_rebind_failures = 0;
int g_recovery_failures = 0;
int g_dispatch_depth = 0;
uint64_t g_dropped_tasks = 0;

std::vector<RuntimeModule> g_modules;
std::vector<RuntimeModule*> g_render_order;

// -----------------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------------

inline void AssertMainThread(const char* fn_name) {
#if !defined(NDEBUG)
    if (g_main_thread_id != std::thread::id{} &&
        std::this_thread::get_id() != g_main_thread_id) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Core: '%s' must be called on the main thread.", fn_name);
        SDL_assert(false && "Main-thread API called off main thread");
    }
#else
    (void)fn_name;
#endif
}

inline bool IsWakeEvent(const SDL_Event& ev) noexcept {
    const Uint32 wakeType = g_wake_event_type.load(std::memory_order_relaxed);
    return wakeType != 0 && ev.type == wakeType;
}

void PushWakeEvent() {
    const Uint32 wakeType = g_wake_event_type.load(std::memory_order_acquire);
    if (wakeType == 0) {
        return;
    }
    SDL_Event wake{};
    wake.type = wakeType;
    if (!SDL_PushEvent(&wake)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Core: wake event push failed: %s", SDL_GetError());
    }
}

const char* SafeModuleName(const api::Module* mod) noexcept {
    if (mod == nullptr) {
        return "<unnamed>";
    }
    try {
        const char* n = mod->name();
        return (n != nullptr && n[0] != '\0') ? n : "<unnamed>";
    } catch (...) {
        return "<unnamed>";
    }
}

template <typename Fn>
bool SafeCall(const char* label, Fn&& fn) noexcept {
    const char* safeLabel = (label != nullptr && label[0] != '\0') ? label : "callback";
    try {
        std::forward<Fn>(fn)();
        return true;
    } catch (const std::exception& e) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: %s threw: %s", safeLabel, e.what());
    } catch (...) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: %s threw unknown exception.", safeLabel);
    }
    return false;
}

template <typename Fn>
bool SafeModuleCall(const api::Module* mod, const char* hook, Fn&& fn) noexcept {
    try {
        std::forward<Fn>(fn)();
        return true;
    } catch (const std::exception& e) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Core: '%s' %s threw: %s", SafeModuleName(mod), hook, e.what());
    } catch (...) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Core: '%s' %s threw unknown exception.", SafeModuleName(mod), hook);
    }
    return false;
}

// -----------------------------------------------------------------------------
// Service Locator Storage
// -----------------------------------------------------------------------------

std::mutex& ServiceMutex() {
    static std::mutex m;
    return m;
}

std::unordered_map<std::string, void*>& Services() {
    static std::unordered_map<std::string, void*> map;
    return map;
}

// -----------------------------------------------------------------------------
// Thread-Safe Main-Thread Task Queue (Bounded, Double-Buffered, Zero Deadlock)
// -----------------------------------------------------------------------------

std::mutex& TaskMutex() {
    static std::mutex m;
    return m;
}

std::vector<api::TaskFn>& PendingTasks() {
    static std::vector<api::TaskFn> queue;
    return queue;
}

std::vector<api::TaskFn>& TaskBatch() {
    static std::vector<api::TaskFn> batch;
    return batch;
}

void DrainTasks() {
    auto& batch = TaskBatch();
    batch.clear();
    {
        std::lock_guard lock(TaskMutex());
        if (PendingTasks().empty()) {
            return;
        }
        batch.swap(PendingTasks());
    }

    for (auto& task : batch) {
        if (!g_running.load(std::memory_order_acquire)) {
            break;
        }
        if (task) {
            SafeCall("posted task", task);
        }
    }
    batch.clear();
}

void ClearTasks() {
    std::vector<api::TaskFn> trash;
    {
        std::lock_guard lock(TaskMutex());
        trash.swap(PendingTasks());
    }
    // Destroy queued lambdas outside TaskMutex to prevent destructor deadlocks
    trash.clear();
    TaskBatch().clear();
}

// -----------------------------------------------------------------------------
// Re-Entrancy Safe RmlUi Event Listeners (Deferred Deletion)
// -----------------------------------------------------------------------------

struct DispatchGuard {
    DispatchGuard()  { ++g_dispatch_depth; }
    ~DispatchGuard() { --g_dispatch_depth; }
};

struct FnListener final : Rml::EventListener {
    api::Handle handle = 0;
    Rml::Element* target = nullptr;
    std::string eventName;
    api::EventFn fn;
    bool dead = false;

    void ProcessEvent(Rml::Event& event) override {
        if (dead || !fn) {
            return;
        }
        DispatchGuard guard;
        auto cb = fn;
        SafeCall(eventName.c_str(), [&] { cb(event); });
    }

    void OnDetach(Rml::Element*) override {
        target = nullptr;
        fn = nullptr;
        dead = true;
    }
};

std::vector<std::unique_ptr<FnListener>>& Listeners() {
    static std::vector<std::unique_ptr<FnListener>> list;
    return list;
}

// Monotonic across Android Activity re-entries to prevent stale handle collisions
api::Handle g_next_handle = 1;

void PruneDeadListeners() {
    if (g_dispatch_depth > 0) {
        return;
    }
    std::erase_if(Listeners(), [](const std::unique_ptr<FnListener>& l) {
        return !l || l->dead;
    });
}

void ClearAllListeners() {
    auto& list = Listeners();
    for (size_t i = 0; i < list.size(); ++i) {
        auto& l = list[i];
        if (!l) {
            continue;
        }
        l->dead = true;
        l->fn = nullptr;
        if (l->target != nullptr) {
            Rml::Element* t = l->target;
            l->target = nullptr;
            t->RemoveEventListener(l->eventName, l.get());
        }
    }
    if (g_dispatch_depth == 0) {
        list.clear();
    }
}

// -----------------------------------------------------------------------------
// Display Metrics & Safe Area
// -----------------------------------------------------------------------------

void UpdateDisplayRefreshRate(bool force = false) {
    if (g_window == nullptr) {
        return;
    }

    float hz = 60.0f;
    const SDL_DisplayID displayId = SDL_GetDisplayForWindow(g_window);
    if (displayId != 0) {
        if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(displayId)) {
            if (mode->refresh_rate >= 30.0f && mode->refresh_rate <= 240.0f) {
                hz = mode->refresh_rate;
            }
        }
    }

    if (force || hz != g_refresh_rate.load(std::memory_order_relaxed)) {
        g_refresh_rate.store(hz, std::memory_order_relaxed);
        if (force) {
            g_fps.store(hz, std::memory_order_relaxed);
        }
    }
}

api::SafeArea QuerySafeArea(int pxW, int pxH) {
    api::SafeArea area{};
    if (g_window == nullptr || pxW <= 0 || pxH <= 0) {
        return area;
    }

    SDL_Rect rect{};
    int winW = 0, winH = 0;
    if (!SDL_GetWindowSafeArea(g_window, &rect) ||
        !SDL_GetWindowSize(g_window, &winW, &winH) ||
        winW <= 0 || winH <= 0) {
        return area;
    }

    const float sx = static_cast<float>(pxW) / static_cast<float>(winW);
    const float sy = static_cast<float>(pxH) / static_cast<float>(winH);

    area.left   = std::clamp(static_cast<int>(std::lround(rect.x * sx)), 0, pxW);
    area.top    = std::clamp(static_cast<int>(std::lround(rect.y * sy)), 0, pxH);
    area.right  = std::clamp(static_cast<int>(std::lround((winW - (rect.x + rect.w)) * sx)), 0, pxW);
    area.bottom = std::clamp(static_cast<int>(std::lround((winH - (rect.y + rect.h)) * sy)), 0, pxH);
    return area;
}

// -----------------------------------------------------------------------------
// OpenGL ES 3.0 Lifecycle (Owned by SDL3)
// -----------------------------------------------------------------------------

bool InitGraphics() {
    g_gl_context = SDL_GL_CreateContext(g_window);
    if (g_gl_context == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Core: SDL_GL_CreateContext failed: %s", SDL_GetError());
        return false;
    }

    if (!SDL_GL_MakeCurrent(g_window, g_gl_context)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Core: SDL_GL_MakeCurrent failed: %s", SDL_GetError());
        SDL_GL_DestroyContext(g_gl_context);
        g_gl_context = nullptr;
        return false;
    }

    int stencilBits = 0;
    if (SDL_GL_GetAttribute(SDL_GL_STENCIL_SIZE, &stencilBits)) {
        if (stencilBits < 8) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Core: requested 8-bit stencil buffer, got %d-bit "
                        "(RmlUi clipping may degrade).",
                        stencilBits);
        }
    } else {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Core: failed to query stencil size: %s", SDL_GetError());
    }

    g_vsync_enabled = SDL_GL_SetSwapInterval(1);
    if (!g_vsync_enabled) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Core: SDL_GL_SetSwapInterval(1) unavailable (%s); using software frame cap.",
                    SDL_GetError());
    }

    g_graphics_available = true;
    UpdateDisplayRefreshRate(true);
    return true;
}

void ShutdownGraphics() {
    g_graphics_available = false;
    g_vsync_enabled = false;
    if (g_gl_context != nullptr) {
        if (g_window != nullptr) {
            SDL_GL_MakeCurrent(g_window, nullptr);
        }
        SDL_GL_DestroyContext(g_gl_context);
        g_gl_context = nullptr;
    }
}

// -----------------------------------------------------------------------------
// Android UI-Thread Event Watch
// - Never calls SDL_PushEvent() recursively (SDL queues the watched event itself).
// - Waits briefly for an active frame to finish before Android destroys the surface.
// -----------------------------------------------------------------------------

bool SDLCALL AndroidLifecycleWatch(void*, SDL_Event* event) {
    if (event == nullptr) {
        return true;
    }

    switch (event->type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND: {
            std::unique_lock lock(g_pause_mutex);
            g_paused.store(true, std::memory_order_release);
            g_context_dirty.store(true, std::memory_order_release);

            if (std::this_thread::get_id() != g_main_thread_id &&
                g_in_frame.load(std::memory_order_acquire)) {
                g_pause_cv.wait_for(lock, std::chrono::milliseconds(500), [] {
                    return !g_in_frame.load(std::memory_order_acquire) ||
                           g_teardown_complete.load(std::memory_order_acquire);
                });
            }
            break;
        }

        case SDL_EVENT_WILL_ENTER_FOREGROUND: {
            std::lock_guard lock(g_pause_mutex);
            g_paused.store(true, std::memory_order_release);
            g_context_dirty.store(true, std::memory_order_release);
            break;
        }

        case SDL_EVENT_DID_ENTER_FOREGROUND: {
            std::lock_guard lock(g_pause_mutex);
            g_context_dirty.store(true, std::memory_order_release);
            g_metrics_dirty.store(true, std::memory_order_release);
            g_paused.store(false, std::memory_order_release);
            break;
        }

        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            g_context_dirty.store(true, std::memory_order_release);
            g_metrics_dirty.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_RENDER_DEVICE_RESET:
        case SDL_EVENT_RENDER_DEVICE_LOST:
            g_context_lost.store(true, std::memory_order_release);
            g_context_dirty.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_LOW_MEMORY:
            g_low_memory.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_TERMINATING:
            g_running.store(false, std::memory_order_release);
            g_accept_tasks.store(false, std::memory_order_release);
            g_pause_cv.notify_all();
            if (std::this_thread::get_id() != g_main_thread_id) {
                std::unique_lock lock(g_pause_mutex);
                g_pause_cv.wait_for(lock, std::chrono::milliseconds(1000), [] {
                    return g_teardown_complete.load(std::memory_order_acquire);
                });
            }
            break;

        default:
            break;
    }
    return true;
}

// -----------------------------------------------------------------------------
// Module Ordering & Safe Dispatch
// -----------------------------------------------------------------------------

void BuildModuleOrders() {
    const auto& entries = api::RegistryAccess::freezeAndGet();
    g_modules.clear();
    g_render_order.clear();
    g_modules.reserve(entries.size());
    g_render_order.reserve(entries.size());

    for (const api::ModuleEntry& e : entries) {
        if (e.module != nullptr) {
            g_modules.push_back({&e, false, false});
        }
    }

    std::stable_sort(g_modules.begin(), g_modules.end(),
        [](const RuntimeModule& a, const RuntimeModule& b) {
            return a.entry->initPriority < b.entry->initPriority;
        });

    for (RuntimeModule& m : g_modules) {
        g_render_order.push_back(&m);
    }

    std::stable_sort(g_render_order.begin(), g_render_order.end(),
        [](const RuntimeModule* a, const RuntimeModule* b) {
            return a->entry->renderLayer < b->entry->renderLayer;
        });
}

void InitModules() {
    for (RuntimeModule& m : g_modules) {
        if (m.initAttempted) {
            continue;
        }
        m.initAttempted = true;
        const bool ok = SafeModuleCall(m.entry->module, "onInit", [&] {
            m.entry->module->onInit();
        });
        if (ok) {
            m.initialized = true;
        } else {
            // Roll back partial initialization immediately (onShutdown must be null-safe)
            SafeModuleCall(m.entry->module, "onShutdown(rollback)", [&] {
                m.entry->module->onShutdown();
            });
        }
    }
}

void NotifyPause(bool paused) {
    if (paused) {
        for (auto it = g_modules.rbegin(); it != g_modules.rend(); ++it) {
            if (it->initialized) {
                SafeModuleCall(it->entry->module, "onPause(true)", [&] {
                    it->entry->module->onPause(true);
                });
            }
        }
    } else {
        for (RuntimeModule& m : g_modules) {
            if (m.initialized) {
                SafeModuleCall(m.entry->module, "onPause(false)", [&] {
                    m.entry->module->onPause(false);
                });
            }
        }
    }
}

void SyncPauseState() {
    const bool paused = g_paused.load(std::memory_order_acquire);
    if (paused && !g_pause_notified) {
        g_pause_notified = true;
        g_resume_reset = true;
        NotifyPause(true);
    } else if (!paused && g_pause_notified) {
        g_pause_notified = false;
        g_resume_reset = true;
        UpdateDisplayRefreshRate();
        NotifyPause(false);
    }
}

void NotifyLowMemory() {
    for (auto it = g_modules.rbegin(); it != g_modules.rend(); ++it) {
        if (it->initialized) {
            SafeModuleCall(it->entry->module, "onLowMemory", [&] {
                it->entry->module->onLowMemory();
            });
        }
    }
}

void NotifyGraphicsLost() {
    for (auto it = g_modules.rbegin(); it != g_modules.rend(); ++it) {
        if (it->initialized) {
            SafeModuleCall(it->entry->module, "onGraphicsLost", [&] {
                it->entry->module->onGraphicsLost();
            });
        }
    }
}

bool NotifyGraphicsRestored() {
    bool allOk = true;
    for (RuntimeModule& m : g_modules) {
        if (!m.initialized) {
            continue;
        }
        bool restored = false;
        const bool ok = SafeModuleCall(m.entry->module, "onGraphicsRestored", [&] {
            restored = m.entry->module->onGraphicsRestored();
        });
        if (!ok || !restored) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Core: '%s' failed to restore graphics resources.",
                         SafeModuleName(m.entry->module));
            allOk = false;
        }
    }
    return allOk;
}

void NotifyResize(int w, int h, float dpi) {
    for (RuntimeModule& m : g_modules) {
        if (m.initialized) {
            SafeModuleCall(m.entry->module, "onResize", [&] {
                m.entry->module->onResize(w, h, dpi);
            });
        }
    }
}

bool IsNonConsumableEvent(Uint32 type) {
    if (type >= SDL_EVENT_WINDOW_FIRST && type <= SDL_EVENT_WINDOW_LAST) {
        return true;
    }
    switch (type) {
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
        case SDL_EVENT_MOUSE_BUTTON_UP:
        case SDL_EVENT_KEY_UP:
            return true;
        default:
            return false;
    }
}

bool DispatchEvent(const SDL_Event& event) {
    const bool allowConsume = !IsNonConsumableEvent(event.type);

    for (auto it = g_render_order.rbegin(); it != g_render_order.rend(); ++it) {
        RuntimeModule* m = *it;
        if (!m->initialized) {
            continue;
        }
        bool consumed = false;
        SafeModuleCall(m->entry->module, "onEvent", [&] {
            consumed = m->entry->module->onEvent(event);
        });
        if (consumed && allowConsume) {
            return true;
        }
    }
    return false;
}

void UpdateModules(float dt) {
    for (RuntimeModule& m : g_modules) {
        if (m.initialized) {
            SafeModuleCall(m.entry->module, "onUpdate", [&] {
                m.entry->module->onUpdate(dt);
            });
        }
    }
}

void RenderModules() {
    for (RuntimeModule* m : g_render_order) {
        if (m->initialized) {
            SafeModuleCall(m->entry->module, "onRender", [&] {
                m->entry->module->onRender();
            });
        }
    }
}

void ShutdownModules() {
    for (auto it = g_modules.rbegin(); it != g_modules.rend(); ++it) {
        if (!it->initialized) {
            continue;
        }
        it->initialized = false;
        SafeModuleCall(it->entry->module, "onShutdown", [&] {
            it->entry->module->onShutdown();
        });
    }
    g_modules.clear();
    g_render_order.clear();
}

// -----------------------------------------------------------------------------
// Synchronized Frame Execution, Recovery & Lifecycle Events
// -----------------------------------------------------------------------------

struct FrameGuard {
    ~FrameGuard() {
        {
            std::lock_guard lock(g_pause_mutex);
            g_in_frame.store(false, std::memory_order_release);
        }
        g_pause_cv.notify_all();
    }
};

RecoverResult RecoverGraphics() {
    if (g_graphics_available) {
        g_graphics_available = false;
        NotifyGraphicsLost();
    }

    ShutdownGraphics();

    if (g_paused.load(std::memory_order_acquire) || !g_running.load(std::memory_order_acquire)) {
        return RecoverResult::Retry;
    }

    if (!InitGraphics()) {
        return RecoverResult::Retry;
    }

    g_context_lost.store(false, std::memory_order_release);
    g_context_dirty.store(false, std::memory_order_release);
    g_rebind_failures = 0;
    g_recovery_failures = 0;
    g_swap_error_logged = false;
    g_resume_reset = true;

    if (!NotifyGraphicsRestored()) {
        return RecoverResult::Fatal;
    }

    SDL_Log("Core: OpenGL ES context recovered successfully.");
    return RecoverResult::Ok;
}

FrameResult RenderFrame() {
    const int w = g_width.load(std::memory_order_relaxed);
    const int h = g_height.load(std::memory_order_relaxed);
    if (w <= 0 || h <= 0) {
        return FrameResult::Retry;
    }

    {
        std::lock_guard lock(g_pause_mutex);
        if (g_paused.load(std::memory_order_acquire) ||
            !g_running.load(std::memory_order_acquire)) {
            return FrameResult::Retry;
        }
        g_in_frame.store(true, std::memory_order_release);
    }
    FrameGuard guard;

    if (g_context_lost.load(std::memory_order_acquire) || g_gl_context == nullptr) {
        const RecoverResult res = RecoverGraphics();
        if (res == RecoverResult::Fatal) {
            return FrameResult::Fatal;
        }
        if (res == RecoverResult::Retry) {
            if (!g_paused.load(std::memory_order_acquire) &&
                ++g_recovery_failures >= kMaxRecoveryAttempts) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Core: GL context recovery failed after %d attempts; shutting down.",
                             g_recovery_failures);
                return FrameResult::Fatal;
            }
            return FrameResult::Retry;
        }
    } else if (g_context_dirty.exchange(false, std::memory_order_acq_rel)) {
        if (!SDL_GL_MakeCurrent(g_window, g_gl_context)) {
            g_context_dirty.store(true, std::memory_order_release);
            if (!g_paused.load(std::memory_order_acquire) &&
                ++g_rebind_failures >= kMaxRebindFailures) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Core: SDL_GL_MakeCurrent failed repeatedly (%s); recovering context.",
                            SDL_GetError());
                g_context_lost.store(true, std::memory_order_release);
            }
            return FrameResult::Retry;
        }
        g_rebind_failures = 0;
        g_vsync_enabled = SDL_GL_SetSwapInterval(1);
    }

    if (!g_graphics_available) {
        return FrameResult::Retry;
    }

    // Reset GL state so no module can poison the next frame's clear
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilMask(0xFF);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClearStencil(0);
    glViewport(0, 0, w, h);
    glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    RenderModules();

    if (!SDL_GL_SwapWindow(g_window)) {
        if (!g_swap_error_logged) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Core: SDL_GL_SwapWindow failed: %s", SDL_GetError());
            g_swap_error_logged = true;
        }
        g_context_dirty.store(true, std::memory_order_release);
        return FrameResult::Retry;
    }

    g_swap_error_logged = false;
    return FrameResult::Presented;
}

void HandleLifecycleEvent(const SDL_Event& event) {
    switch (event.type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
        case SDL_EVENT_WILL_ENTER_FOREGROUND:
            g_resume_reset = true;
            g_context_dirty.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_DID_ENTER_FOREGROUND:
            g_resume_reset = true;
            g_context_dirty.store(true, std::memory_order_release);
            g_metrics_dirty.store(true, std::memory_order_release);
            UpdateDisplayRefreshRate();
            break;

        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            g_metrics_dirty.store(true, std::memory_order_release);
            UpdateDisplayRefreshRate();
            break;

        case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            g_metrics_dirty.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_RENDER_DEVICE_RESET:
        case SDL_EVENT_RENDER_DEVICE_LOST:
            SDL_Log("Core: graphics device lost; scheduling GL context recovery.");
            g_resume_reset = true;
            g_context_lost.store(true, std::memory_order_release);
            g_context_dirty.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_TERMINATING:
            g_terminating = true;
            g_accept_tasks.store(false, std::memory_order_release);
            g_running.store(false, std::memory_order_release);
            break;

        default:
            break;
    }
}

void HandleForegroundEvent(const SDL_Event& event) {
    if (IsWakeEvent(event)) {
        return;
    }

    HandleLifecycleEvent(event);

    if (event.type == SDL_EVENT_QUIT) {
        g_running.store(false, std::memory_order_release);
        return;
    }
    if (!g_running.load(std::memory_order_acquire)) {
        return;
    }

    const bool consumed = DispatchEvent(event);

    if (!consumed &&
        event.type == SDL_EVENT_KEY_DOWN &&
        event.key.key == SDLK_AC_BACK &&
        !event.key.repeat) {
        if (!SDL_MinimizeWindow(g_window)) {
            g_running.store(false, std::memory_order_release);
        }
    }
}

void ProcessPendingLowMemory() {
    if (g_low_memory.exchange(false, std::memory_order_acq_rel)) {
        SDL_Log("Core: Android low-memory event; notifying modules.");
        NotifyLowMemory();
    }
}

} // namespace

// -----------------------------------------------------------------------------
// Public api:: Implementation
// -----------------------------------------------------------------------------

namespace api {

SDL_Window* window()       { AssertMainThread("api::window"); return g_window; }
SDL_GLContext glContext()  { AssertMainThread("api::glContext"); return g_gl_context; }
SafeArea safeArea()        { AssertMainThread("api::safeArea"); return g_safe_area; }
Rml::Context* rml()        { AssertMainThread("api::rml"); return g_rml; }

void setRml(Rml::Context* ctx) {
    AssertMainThread("api::setRml");
    if (ctx != g_rml) {
        ClearAllListeners();
        g_rml = ctx;
    }
}

int width() noexcept         { return g_width.load(std::memory_order_relaxed); }
int height() noexcept        { return g_height.load(std::memory_order_relaxed); }
float dpi() noexcept         { return g_dpi.load(std::memory_order_relaxed); }
float fps() noexcept         { return g_fps.load(std::memory_order_relaxed); }
float refreshRate() noexcept { return g_refresh_rate.load(std::memory_order_relaxed); }
bool running() noexcept      { return g_running.load(std::memory_order_acquire); }

void quit() {
    if (g_running.exchange(false, std::memory_order_acq_rel)) {
        g_accept_tasks.store(false, std::memory_order_release);
        g_pause_cv.notify_all();
        PushWakeEvent();
    }
}

Rml::Element* el(const char* id) {
    AssertMainThread("api::el");
    if (g_rml == nullptr || id == nullptr || id[0] == '\0') {
        return nullptr;
    }
    const int count = g_rml->GetNumDocuments();
    for (int i = count - 1; i >= 0; --i) {
        if (Rml::ElementDocument* doc = g_rml->GetDocument(i)) {
            if (Rml::Element* found = doc->GetElementById(id)) {
                return found;
            }
        }
    }
    return nullptr;
}

Handle on(Rml::Element* element, const char* event, EventFn fn) {
    AssertMainThread("api::on");
    if (g_rml == nullptr || element == nullptr || event == nullptr || event[0] == '\0' || !fn) {
        return 0;
    }

    auto& list = Listeners();
    FnListener* raw = nullptr;
    Handle h = 0;

    try {
        auto listener = std::make_unique<FnListener>();
        listener->handle = g_next_handle++;
        listener->target = element;
        listener->eventName = event;
        listener->fn = std::move(fn);

        h = listener->handle;
        // Transfer ownership BEFORE attaching to RmlUi so allocation failure never leaks/dangles
        list.push_back(std::move(listener));
        raw = list.back().get();
    } catch (...) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: failed to allocate UI listener.");
        return 0;
    }

    try {
        element->AddEventListener(raw->eventName, raw);
    } catch (...) {
        raw->dead = true;
        raw->target = nullptr;
        raw->fn = nullptr;
        if (g_dispatch_depth == 0 && !list.empty() && list.back().get() == raw) {
            list.pop_back();
        }
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: failed to attach UI listener.");
        return 0;
    }

    return h;
}

Handle on(const char* id, const char* event, EventFn fn) {
    return on(el(id), event, std::move(fn));
}

void off(Handle handle) {
    AssertMainThread("api::off");
    if (handle == 0) {
        return;
    }
    for (auto& l : Listeners()) {
        if (l && l->handle == handle && !l->dead) {
            l->dead = true;
            l->fn = nullptr;
            if (l->target != nullptr) {
                Rml::Element* t = l->target;
                l->target = nullptr;
                t->RemoveEventListener(l->eventName, l.get());
            }
            break;
        }
    }
}

bool provideRaw(const char* name, void* ptr) {
    if (name == nullptr || name[0] == '\0' || ptr == nullptr) {
        return false;
    }
    std::lock_guard lock(ServiceMutex());
    return Services().try_emplace(name, ptr).second;
}

void* getRaw(const char* name) {
    if (name == nullptr || name[0] == '\0') {
        return nullptr;
    }
    std::lock_guard lock(ServiceMutex());
    const auto it = Services().find(name);
    return it != Services().end() ? it->second : nullptr;
}

void removeService(const char* name) {
    if (name == nullptr || name[0] == '\0') {
        return;
    }
    std::lock_guard lock(ServiceMutex());
    Services().erase(name);
}

bool post(TaskFn fn) noexcept {
    if (!fn || !g_accept_tasks.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard lock(TaskMutex());
    if (!g_accept_tasks.load(std::memory_order_acquire)) {
        return false;
    }
    if (PendingTasks().size() >= kMaxPendingTasks) {
        const uint64_t dropped = ++g_dropped_tasks;
        if (dropped == 1 || (dropped % kDropLogInterval) == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Core: task queue full (%zu); dropped %llu task(s).",
                        kMaxPendingTasks, static_cast<unsigned long long>(dropped));
        }
        return false;
    }
    try {
        PendingTasks().push_back(std::move(fn));
        return true;
    } catch (...) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: failed to enqueue posted task.");
        return false;
    }
}

} // namespace api

// -----------------------------------------------------------------------------
// Android Entry Point (SDL3 + OpenGL ES 3.0 Microkernel)
// -----------------------------------------------------------------------------

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    g_main_thread_id = std::this_thread::get_id();

    // Clean reset for Android Activity re-entry within the same process
    g_running.store(true, std::memory_order_relaxed);
    g_paused.store(false, std::memory_order_relaxed);
    g_low_memory.store(false, std::memory_order_relaxed);
    g_accept_tasks.store(false, std::memory_order_relaxed);
    g_in_frame.store(false, std::memory_order_relaxed);
    g_context_dirty.store(false, std::memory_order_relaxed);
    g_context_lost.store(false, std::memory_order_relaxed);
    g_metrics_dirty.store(true, std::memory_order_relaxed);
    g_wake_event_type.store(0, std::memory_order_relaxed);
    g_teardown_complete.store(false, std::memory_order_release);

    g_width.store(kFallbackWidth, std::memory_order_relaxed);
    g_height.store(kFallbackHeight, std::memory_order_relaxed);
    g_dpi.store(1.0f, std::memory_order_relaxed);
    g_fps.store(60.0f, std::memory_order_relaxed);
    g_refresh_rate.store(60.0f, std::memory_order_relaxed);

    g_window = nullptr;
    g_gl_context = nullptr;
    g_rml = nullptr;
    g_safe_area = {};

    g_pause_notified = false;
    g_terminating = false;
    g_resume_reset = false;
    g_vsync_enabled = false;
    g_graphics_available = false;
    g_swap_error_logged = false;
    g_rebind_failures = 0;
    g_recovery_failures = 0;
    g_dispatch_depth = 0;
    g_dropped_tasks = 0;

    SDL_SetLogPriority(SDL_LOG_CATEGORY_APPLICATION, SDL_LOG_PRIORITY_INFO);

    // Keep main thread unblocked during Android pause so we can finish the
    // active frame cleanly and wake on low-memory/termination events.
    SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: SDL_Init failed: %s", SDL_GetError());
        return 1;
    }

    const Uint32 wakeType = SDL_RegisterEvents(1);
    if (wakeType == 0 || wakeType == static_cast<Uint32>(-1)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Core: SDL_RegisterEvents failed; using timed pause wake fallback.");
        g_wake_event_type.store(0, std::memory_order_release);
    } else {
        g_wake_event_type.store(wakeType, std::memory_order_release);
    }

    // OpenGL ES 3.0 with 8-bit stencil (required by RmlUi clipping/masks) and no depth buffer
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

    SDL_PropertiesID props = SDL_CreateProperties();
    if (props == 0) {
        SDL_Quit();
        return 2;
    }

    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Ultron");
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, kFallbackWidth);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, kFallbackHeight);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_OPENGL_BOOLEAN, true);

    g_window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);

    if (g_window == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Core: window failed: %s", SDL_GetError());
        SDL_Quit();
        return 3;
    }

    SDL_AddEventWatch(AndroidLifecycleWatch, nullptr);

    int pxW = kFallbackWidth;
    int pxH = kFallbackHeight;
    if (SDL_GetWindowSizeInPixels(g_window, &pxW, &pxH) && pxW > 0 && pxH > 0) {
        g_width.store(pxW, std::memory_order_relaxed);
        g_height.store(pxH, std::memory_order_relaxed);
    }
    const float initScale = SDL_GetWindowDisplayScale(g_window);
    const float initDpi = initScale > 0.0f ? initScale : 1.0f;
    g_dpi.store(initDpi, std::memory_order_relaxed);
    g_safe_area = QuerySafeArea(g_width.load(std::memory_order_relaxed),
                                g_height.load(std::memory_order_relaxed));
    g_metrics_dirty.store(false, std::memory_order_relaxed);

    int exitCode = 0;

    if (!InitGraphics()) {
        exitCode = 4;
    } else {
        g_accept_tasks.store(true, std::memory_order_release);
        BuildModuleOrders();
        InitModules();
        NotifyResize(g_width.load(std::memory_order_relaxed),
                     g_height.load(std::memory_order_relaxed),
                     initDpi);

        const Uint64 perfFreq = SDL_GetPerformanceFrequency();
        const double invFreq = perfFreq > 0 ? (1.0 / static_cast<double>(perfFreq)) : 0.001;

        Uint64 lastUpdateCounter = SDL_GetPerformanceCounter();
        Uint64 lastPresentCounter = lastUpdateCounter;

        while (g_running.load(std::memory_order_acquire)) {
            SyncPauseState();

            if (g_paused.load(std::memory_order_acquire)) {
                ProcessPendingLowMemory();

                SDL_Event ev{};
                const bool gotEvent = (g_wake_event_type.load(std::memory_order_relaxed) != 0)
                    ? SDL_WaitEvent(&ev)
                    : SDL_WaitEventTimeout(&ev, kFallbackWakeWaitMs);

                if (gotEvent && !IsWakeEvent(ev)) {
                    HandleLifecycleEvent(ev);
                    if (ev.type == SDL_EVENT_QUIT) {
                        g_running.store(false, std::memory_order_release);
                        break;
                    }
                }
                ProcessPendingLowMemory();
                continue;
            }

            const Uint64 frameStartCounter = SDL_GetPerformanceCounter();

            // 1. Drain all pending input & lifecycle events
            SDL_Event ev{};
            while (SDL_PollEvent(&ev)) {
                HandleForegroundEvent(ev);
                if (!g_running.load(std::memory_order_acquire)) {
                    break;
                }
            }

            if (!g_running.load(std::memory_order_acquire)) {
                break;
            }

            ProcessPendingLowMemory();
            DrainTasks();
            PruneDeadListeners();

            if (!g_running.load(std::memory_order_acquire)) {
                break;
            }
            if (g_paused.load(std::memory_order_acquire)) {
                continue;
            }

            // Guarantee clean dt after any pause or surface reset
            if (g_resume_reset) {
                g_resume_reset = false;
                lastUpdateCounter = SDL_GetPerformanceCounter();
                lastPresentCounter = lastUpdateCounter;
            }

            // 2. Check window / DPI / safe area changes
            int newW = 0, newH = 0;
            bool metricsChanged = false;
            const int curW = g_width.load(std::memory_order_relaxed);
            const int curH = g_height.load(std::memory_order_relaxed);
            if (SDL_GetWindowSizeInPixels(g_window, &newW, &newH) &&
                newW > 0 && newH > 0 &&
                (newW != curW || newH != curH)) {
                g_width.store(newW, std::memory_order_relaxed);
                g_height.store(newH, std::memory_order_relaxed);
                metricsChanged = true;
            }
            const float newScale = SDL_GetWindowDisplayScale(g_window);
            if (newScale > 0.0f && newScale != g_dpi.load(std::memory_order_relaxed)) {
                g_dpi.store(newScale, std::memory_order_relaxed);
                metricsChanged = true;
            }
            if (metricsChanged || g_metrics_dirty.exchange(false, std::memory_order_acq_rel)) {
                const api::SafeArea newArea = QuerySafeArea(
                    g_width.load(std::memory_order_relaxed),
                    g_height.load(std::memory_order_relaxed));
                if (newArea != g_safe_area) {
                    g_safe_area = newArea;
                    metricsChanged = true;
                }
            }
            if (metricsChanged) {
                UpdateDisplayRefreshRate();
                NotifyResize(g_width.load(std::memory_order_relaxed),
                             g_height.load(std::memory_order_relaxed),
                             g_dpi.load(std::memory_order_relaxed));
            }

            // 3. Update modules
            const Uint64 nowCounter = SDL_GetPerformanceCounter();
            const double rawDt = nowCounter >= lastUpdateCounter
                ? static_cast<double>(nowCounter - lastUpdateCounter) * invFreq
                : 0.0;
            lastUpdateCounter = nowCounter;

            const float dt = static_cast<float>(std::clamp(rawDt, 0.0, 0.05));
            UpdateModules(dt);

            // 4. Render and present (hardware VSync paced, with software cap fallback)
            const FrameResult frameRes = RenderFrame();
            if (frameRes == FrameResult::Presented) {
                const Uint64 presentCounter = SDL_GetPerformanceCounter();
                const double presentDt = presentCounter > lastPresentCounter
                    ? static_cast<double>(presentCounter - lastPresentCounter) * invFreq
                    : 0.0;
                lastPresentCounter = presentCounter;

                if (presentDt > 0.001 && presentDt < 0.5) {
                    const float instFps = std::clamp(
                        static_cast<float>(1.0 / presentDt), 1.0f, 240.0f);
                    const float prevFps = g_fps.load(std::memory_order_relaxed);
                    g_fps.store(prevFps * 0.9f + instFps * 0.1f, std::memory_order_relaxed);
                }

                if (!g_vsync_enabled) {
                    const float hz = std::clamp(
                        g_refresh_rate.load(std::memory_order_relaxed), 30.0f, 240.0f);
                    const double targetSec = 1.0 / static_cast<double>(hz);
                    const double elapsedSec = presentCounter >= frameStartCounter
                        ? static_cast<double>(presentCounter - frameStartCounter) * invFreq
                        : 0.0;
                    const double remainMs = (targetSec - elapsedSec) * 1000.0;
                    if (remainMs >= 1.0) {
                        SDL_Event paceEv{};
                        if (SDL_WaitEventTimeout(&paceEv, static_cast<Sint32>(remainMs))) {
                            HandleForegroundEvent(paceEv);
                        }
                    }
                }
            } else if (frameRes == FrameResult::Fatal) {
                exitCode = 5;
                g_running.store(false, std::memory_order_release);
            } else if (g_running.load(std::memory_order_acquire) &&
                       !g_paused.load(std::memory_order_acquire)) {
                const Sint32 waitMs = g_context_lost.load(std::memory_order_acquire)
                    ? kRecoveryRetryWaitMs
                    : kRetryWaitMs;
                SDL_Event waitEv{};
                if (SDL_WaitEventTimeout(&waitEv, waitMs)) {
                    HandleForegroundEvent(waitEv);
                }
            }
        }
    }

    // Strict Safe Teardown
    g_running.store(false, std::memory_order_release);
    g_accept_tasks.store(false, std::memory_order_release);
    ClearTasks();

    if (g_terminating && !g_pause_notified) {
        g_pause_notified = true;
        NotifyPause(true);
    }

    ShutdownModules();
    ClearAllListeners();
    g_rml = nullptr;

    {
        std::lock_guard lock(ServiceMutex());
        Services().clear();
    }

    ShutdownGraphics();

    // Signal teardown completion BEFORE removing event watch (avoids UI-thread deadlock)
    {
        std::lock_guard lock(g_pause_mutex);
        g_teardown_complete.store(true, std::memory_order_release);
    }
    g_pause_cv.notify_all();

    SDL_RemoveEventWatch(AndroidLifecycleWatch, nullptr);
    if (g_window != nullptr) {
        SDL_DestroyWindow(g_window);
        g_window = nullptr;
    }

    SDL_Quit();
    return exitCode;
}
