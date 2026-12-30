#pragma once

#if !defined(__ANDROID__)
#error "This universal runtime targets Android only."
#endif

#include <SDL3/SDL.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Event.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

namespace api {

using EventFn = std::function<void(Rml::Event&)>;
using TaskFn  = std::function<void()>;
using Handle  = uint64_t;

// Insets from each screen edge in physical pixels (status bar, notch, gesture bar)
struct SafeArea {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    bool operator==(const SafeArea&) const = default;
};

// -----------------------------------------------------------------------------
// Plug-in Module Contract (Every Feature / App Implements This)
//
// Thread Contract:
// - All lifecycle callbacks execute on the runtime main thread.
// - Background threads must marshal work to the main thread via api::post().
//
// Rendering Contract:
// - onRender() executes inside the runtime-managed OpenGL ES 3.0 frame.
// - Modules must NOT call SDL_GL_SwapWindow().
// - onGraphicsLost() / onGraphicsRestored() fire only on actual GL context loss
//   (not ordinary pause/resume). Return false from onGraphicsRestored() to stop.
// - onShutdown() must be null-safe and idempotent (also called on failed onInit).
// -----------------------------------------------------------------------------

struct Module {
    virtual ~Module() = default;
    virtual const char* name() const noexcept = 0;

    virtual void onInit() {}
    virtual bool onEvent(const SDL_Event&) { return false; } // true = consume event
    virtual void onUpdate(float /*dt*/) {}
    virtual void onRender() {}
    virtual void onResize(int /*w*/, int /*h*/, float /*dpi*/) {}
    virtual void onPause(bool /*paused*/) {}
    virtual void onLowMemory() {}
    virtual void onGraphicsLost() {}
    virtual bool onGraphicsRestored() { return true; }
    virtual void onShutdown() {}
};

struct ModuleEntry {
    Module* module = nullptr;
    int initPriority = 100; // Lower initializes first (e.g. UI=0, Apps=100)
    int renderLayer  = 100; // Higher draws on top & receives touch first (e.g. UI=1000)
};

struct RegistryAccess;

// -----------------------------------------------------------------------------
// Static Startup Module Registry (Encapsulated)
//
// Registration Contract:
// - Modules must only register during single-threaded static startup (via
//   REGISTER_MODULE / REGISTER_MODULE_EX) before main() freezes the registry.
// - Duplicate Module* pointers and post-freeze registrations are rejected.
// -----------------------------------------------------------------------------

class Registry {
public:
    static bool add(Module* module, int initPriority, int renderLayer) {
        if (module == nullptr || frozenFlag().load(std::memory_order_acquire)) {
            return false;
        }
        auto& list = entries();
        for (const ModuleEntry& e : list) {
            if (e.module == module) {
                return false;
            }
        }
        list.push_back({module, initPriority, renderLayer});
        return true;
    }

    static bool isFrozen() noexcept {
        return frozenFlag().load(std::memory_order_acquire);
    }

private:
    friend struct RegistryAccess;

    static std::vector<ModuleEntry>& entries() {
        static std::vector<ModuleEntry> list;
        return list;
    }

    static std::atomic_bool& frozenFlag() noexcept {
        static std::atomic_bool flag{false};
        return flag;
    }
};

// -----------------------------------------------------------------------------
// Core Hardware & Runtime Handles
// -----------------------------------------------------------------------------

// Main thread only
SDL_Window* window();
SDL_GLContext glContext();
SafeArea safeArea();

// RmlUi module calls setRml(ctx) in onInit() and setRml(nullptr) BEFORE
// destroying its Rml::Context / documents in onShutdown(). (Main thread only)
Rml::Context* rml();
void setRml(Rml::Context* ctx);

// Thread-safe (lock-free atomic reads)
int width() noexcept;
int height() noexcept;
float dpi() noexcept;
float fps() noexcept;
float refreshRate() noexcept;
bool running() noexcept;
void quit();

// -----------------------------------------------------------------------------
// Universal RmlUi Actions & Element Access (Main Thread Only)
// Supports buttons, sliders, tap, double-tap, input, drag, or any RmlUi event.
// -----------------------------------------------------------------------------

Rml::Element* el(const char* id);
Handle on(const char* id, const char* event, EventFn fn);
Handle on(Rml::Element* element, const char* event, EventFn fn);
void off(Handle handle);

// -----------------------------------------------------------------------------
// Module-to-Module Service Sharing (Main Thread Only Recommended)
//
// Lifetime Contract:
// - Service pointers are strictly NON-OWNING; the provider owns the object.
// - nullptr values and duplicate names are rejected (unregister first to replace).
// - Providers MUST call removeService(name) before destroying the object.
// -----------------------------------------------------------------------------

bool provideRaw(const char* name, void* ptr);
void* getRaw(const char* name);
void removeService(const char* name);

template <typename T>
inline bool provide(const char* name, T* ptr) {
    return provideRaw(name, static_cast<void*>(ptr));
}

template <typename T>
inline T* get(const char* name) {
    return static_cast<T*>(getRaw(name));
}

// -----------------------------------------------------------------------------
// Thread-Safe Background -> Main Thread Dispatch (Never Throws)
// -----------------------------------------------------------------------------

bool post(TaskFn fn) noexcept;

} // namespace api

// -----------------------------------------------------------------------------
// Auto-Registration Macros (Startup-Only, Supports Namespaced Classes)
// -----------------------------------------------------------------------------

#define API_DETAIL_JOIN_IMPL(a, b) a##b
#define API_DETAIL_JOIN(a, b) API_DETAIL_JOIN_IMPL(a, b)

#define REGISTER_MODULE_EX(ClassName, InitPriority, RenderLayer)                \
    namespace {                                                                 \
        struct API_DETAIL_JOIN(UltronAutoReg_, __LINE__) {                      \
            API_DETAIL_JOIN(UltronAutoReg_, __LINE__)() {                       \
                static ClassName instance;                                      \
                api::Registry::add(&instance, (InitPriority), (RenderLayer));   \
            }                                                                   \
        };                                                                      \
        [[maybe_unused]] static API_DETAIL_JOIN(UltronAutoReg_, __LINE__)       \
            API_DETAIL_JOIN(g_ultron_auto_reg_, __LINE__);                      \
    }

#define REGISTER_MODULE(ClassName) REGISTER_MODULE_EX(ClassName, 100, 100)
