#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_filesystem.h>

#include <GLES3/gl3.h>

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/FileInterface.h>
#include <RmlUi/Core/Log.h>
#include <RmlUi/Debugger.h>

#include "RmlUi_Platform_SDL.h"
#include "RmlUi_Renderer_GL3.h"
#include "ultron_api.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

// -----------------------------------------------------------------------------
// Application state
// -----------------------------------------------------------------------------

constexpr const char* kUiDirectory = "ui";
constexpr const char* kFontsDirectory = "fonts";
constexpr const char* kPreferredStartupDocument = "home";
constexpr const char* kFallbackDocumentName = "__ultron_internal_black_fallback__";

std::atomic_bool g_running{true};
std::atomic_bool g_paused{false};
std::atomic_bool g_accept_ui_tasks{false};
std::atomic_bool g_sdl_initialized{false};
std::atomic_bool g_rml_context_ready{false};
std::atomic_bool g_low_memory_requested{false};

SDL_Window* g_window = nullptr;
Rml::Context* g_context = nullptr;
Rml::Element* g_context_root = nullptr;
Rml::ElementDocument* g_active_document = nullptr;

std::unordered_map<std::string, Rml::ElementDocument*> g_documents;
std::string g_active_document_name;
std::vector<std::string> g_document_history;
std::vector<std::string> g_overlay_stack;
std::thread::id g_ui_thread_id{};

// Serializes callback execution against unregister operations. It is recursive
// so a callback may unregister other callbacks without deadlocking itself.
// A module must not unload itself from inside one of its own callbacks.
std::recursive_mutex& GetCallbackDispatchMutex()
{
    static std::recursive_mutex mutex;
    return mutex;
}

void CancelAllActiveTouches();

// -----------------------------------------------------------------------------
// Startup diagnostics (UI thread only)
// -----------------------------------------------------------------------------

bool g_startup_health_check_active = false;
std::vector<std::string> g_startup_issues;

void RecordStartupIssue(std::string issue)
{
    if (!g_startup_health_check_active || issue.empty())
        return;

    constexpr size_t kMaxRecordedIssues = 64;
    if (g_startup_issues.size() < kMaxRecordedIssues)
        g_startup_issues.push_back(std::move(issue));
}

// -----------------------------------------------------------------------------
// Android backspace state
// -----------------------------------------------------------------------------

#if defined(__ANDROID__)
constexpr Uint64 kSmoothBackspaceBaseMs = 26;
constexpr Uint64 kSmoothBackspaceFastMs = 16;
constexpr int kMaxPendingBackspaces = 256;

int g_pending_backspaces = 0;
Uint64 g_last_backspace_ms = 0;
SDL_Event g_pending_backspace_event{};

void ResetPendingBackspaces()
{
    g_pending_backspaces = 0;
    g_last_backspace_ms = 0;
    g_pending_backspace_event = {};
}
#endif

// -----------------------------------------------------------------------------
// Android lifecycle event filter
// -----------------------------------------------------------------------------

#if defined(__ANDROID__)
bool SDLCALL AndroidLifecycleEventFilter(void*, SDL_Event* event)
{
    if (event == nullptr)
        return true;

    switch (event->type)
    {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
        case SDL_EVENT_WILL_ENTER_FOREGROUND:
            g_paused.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_DID_ENTER_FOREGROUND:
            g_paused.store(false, std::memory_order_release);
            break;

        case SDL_EVENT_LOW_MEMORY:
            g_low_memory_requested.store(true, std::memory_order_release);
            break;

        case SDL_EVENT_TERMINATING:
            g_running.store(false, std::memory_order_release);
            break;

        default:
            break;
    }

    return true;
}
#endif

// -----------------------------------------------------------------------------
// SDL3 / RmlUi IME and logging integration
// -----------------------------------------------------------------------------

#if !defined(__ANDROID__)
TextInputMethodEditor_SDL g_text_input_method_editor;
#endif

class UltronSystemInterface_SDL final : public SystemInterface_SDL
{
public:
    explicit UltronSystemInterface_SDL(SDL_Window* window)
        : SystemInterface_SDL(window), window_(window)
    {
#if defined(__ANDROID__)
        android_text_input_props_ = SDL_CreateProperties();

        if (android_text_input_props_ != 0)
        {
            constexpr Sint64 kTypeClassText = 0x00000001;
            constexpr Sint64 kTypeTextFlagMultiLine = 0x00020000;
            constexpr Sint64 kTypeTextFlagNoSuggestions = 0x00080000;

            const bool properties_ok =
                SDL_SetNumberProperty(
                    android_text_input_props_,
                    SDL_PROP_TEXTINPUT_TYPE_NUMBER,
                    SDL_TEXTINPUT_TYPE_TEXT) &&
                SDL_SetBooleanProperty(
                    android_text_input_props_,
                    SDL_PROP_TEXTINPUT_AUTOCORRECT_BOOLEAN,
                    false) &&
                SDL_SetBooleanProperty(
                    android_text_input_props_,
                    SDL_PROP_TEXTINPUT_MULTILINE_BOOLEAN,
                    true) &&
                SDL_SetNumberProperty(
                    android_text_input_props_,
                    SDL_PROP_TEXTINPUT_ANDROID_INPUTTYPE_NUMBER,
                    kTypeClassText |
                        kTypeTextFlagMultiLine |
                        kTypeTextFlagNoSuggestions);

            if (!properties_ok)
            {
                SDL_LogWarn(
                    SDL_LOG_CATEGORY_APPLICATION,
                    "Ultron: unable to configure Android text-input properties: %s",
                    SDL_GetError());
                SDL_ClearError();
            }
        }
        else
        {
            SDL_LogWarn(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: SDL_CreateProperties failed for Android text input: %s",
                SDL_GetError());
            SDL_ClearError();
        }
#endif
    }

    ~UltronSystemInterface_SDL() override
    {
#if defined(__ANDROID__)
        if (android_text_input_props_ != 0)
        {
            SDL_DestroyProperties(android_text_input_props_);
            android_text_input_props_ = 0;
        }
#endif
    }

    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override
    {
        if (g_startup_health_check_active &&
            (type == Rml::Log::LT_ERROR || type == Rml::Log::LT_ASSERT))
        {
            RecordStartupIssue(std::string(message.c_str(), message.size()));
        }

        return SystemInterface_SDL::LogMessage(type, message);
    }

    void ActivateKeyboard(Rml::Vector2f caret_position, float line_height) override
    {
#if defined(__ANDROID__)
        if (window_ != nullptr)
        {
            const SDL_Rect area{
                static_cast<int>(std::max(caret_position.x, 0.0f)),
                static_cast<int>(std::max(caret_position.y, 0.0f)),
                1,
                static_cast<int>(std::ceil(std::max(line_height, 1.0f)))
            };

            const bool area_changed =
                !has_text_input_area_ ||
                area.x != last_text_input_area_.x ||
                area.y != last_text_input_area_.y ||
                area.w != last_text_input_area_.w ||
                area.h != last_text_input_area_.h;

            if (area_changed)
            {
                if (!SDL_SetTextInputArea(window_, &area, 0))
                {
                    SDL_LogWarn(
                        SDL_LOG_CATEGORY_APPLICATION,
                        "Ultron: SDL_SetTextInputArea failed: %s",
                        SDL_GetError());
                    SDL_ClearError();
                }
                else
                {
                    last_text_input_area_ = area;
                    has_text_input_area_ = true;
                }
            }

            if (!SDL_TextInputActive(window_))
            {
                const bool started =
                    android_text_input_props_ != 0
                        ? SDL_StartTextInputWithProperties(
                              window_, android_text_input_props_)
                        : SDL_StartTextInput(window_);

                if (!started)
                {
                    SDL_LogWarn(
                        SDL_LOG_CATEGORY_APPLICATION,
                        "Ultron: unable to start Android text input: %s",
                        SDL_GetError());
                    SDL_ClearError();
                }
            }

            return;
        }
#endif
        SystemInterface_SDL::ActivateKeyboard(caret_position, line_height);
    }

    void DeactivateKeyboard() override
    {
#if defined(__ANDROID__)
        ResetPendingBackspaces();
        has_text_input_area_ = false;

        if (window_ != nullptr && SDL_TextInputActive(window_))
        {
            if (!SDL_StopTextInput(window_))
            {
                SDL_LogWarn(
                    SDL_LOG_CATEGORY_APPLICATION,
                    "Ultron: SDL_StopTextInput failed: %s",
                    SDL_GetError());
                SDL_ClearError();
            }
        }
        return;
#else
        SystemInterface_SDL::DeactivateKeyboard();
#endif
    }

private:
    SDL_Window* window_ = nullptr;

#if defined(__ANDROID__)
    SDL_PropertiesID android_text_input_props_ = 0;
    SDL_Rect last_text_input_area_{};
    bool has_text_input_area_ = false;
#endif
};

// -----------------------------------------------------------------------------
// Touch identity and state
// -----------------------------------------------------------------------------

struct SDLTouchKey
{
    SDL_TouchID touch_id{};
    SDL_FingerID finger_id{};

    bool operator==(const SDLTouchKey&) const = default;
};

struct SDLTouchKeyHash
{
    size_t operator()(const SDLTouchKey& key) const noexcept
    {
        const size_t first_hash = std::hash<SDL_TouchID>{}(key.touch_id);
        const size_t second_hash = std::hash<SDL_FingerID>{}(key.finger_id);

        return first_hash ^
            (second_hash + static_cast<size_t>(0x9e3779b9U) +
             (first_hash << 6U) + (first_hash >> 2U));
    }
};

std::unordered_map<SDLTouchKey, Rml::TouchId, SDLTouchKeyHash> g_active_touches;
Rml::TouchId g_next_rml_touch_id{1};

// -----------------------------------------------------------------------------
// Action registry
// -----------------------------------------------------------------------------

using ActionRegistry = std::unordered_map<std::string, UltronActionCallback>;

ActionRegistry& GetActionRegistry()
{
    static ActionRegistry registry;
    return registry;
}

std::mutex& GetActionRegistryMutex()
{
    static std::mutex mutex;
    return mutex;
}

void DispatchAction(const Rml::String& action_name)
{
    std::lock_guard dispatch_lock(GetCallbackDispatchMutex());
    if (action_name.empty())
        return;

    UltronActionCallback callback = nullptr;
    {
        std::lock_guard lock(GetActionRegistryMutex());
        const auto found = GetActionRegistry().find(
            std::string(action_name.c_str()));
        if (found != GetActionRegistry().end())
            callback = found->second;
    }

    if (callback == nullptr)
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: no native action registered for '%s'.",
            action_name.c_str());
        return;
    }

    try
    {
        callback();
    }
    catch (const std::exception& exception)
    {
        SDL_LogError(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: action '%s' threw an exception: %s",
            action_name.c_str(), exception.what());
    }
    catch (...)
    {
        SDL_LogError(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: action '%s' threw an unknown exception.",
            action_name.c_str());
    }
}

// -----------------------------------------------------------------------------
// SDL event registry
// -----------------------------------------------------------------------------

struct SDLEventHandler
{
    std::string name;
    Uint32 event_type = ULTRON_EVENT_ANY;
    UltronEventCallback callback = nullptr;
    void* user_data = nullptr;
    int priority = 0;
};

using SDLEventRegistry = std::vector<SDLEventHandler>;

SDLEventRegistry& GetSDLEventRegistry()
{
    static SDLEventRegistry registry;
    return registry;
}

std::mutex& GetSDLEventRegistryMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::atomic<uint64_t> g_sdl_registry_version{1};

bool RegisterSDLEventHandlerInternal(
    const char* name,
    Uint32 event_type,
    UltronEventCallback callback,
    void* user_data,
    int priority)
{
    if (name == nullptr || name[0] == '\0' || callback == nullptr)
        return false;

    std::lock_guard lock(GetSDLEventRegistryMutex());
    SDLEventRegistry& registry = GetSDLEventRegistry();

    const auto duplicate = std::find_if(
        registry.begin(), registry.end(),
        [name, event_type](const SDLEventHandler& handler)
        {
            return handler.name == name && handler.event_type == event_type;
        });

    if (duplicate != registry.end())
        return false;

    registry.push_back({name, event_type, callback, user_data, priority});

    std::stable_sort(
        registry.begin(), registry.end(),
        [](const SDLEventHandler& left, const SDLEventHandler& right)
        {
            return left.priority > right.priority;
        });

    g_sdl_registry_version.fetch_add(1, std::memory_order_release);
    return true;
}

bool DispatchRegisteredSDLEventList(
    const SDLEventRegistry& handlers,
    const SDL_Event& event,
    uint64_t snapshot_version)
{
    for (const SDLEventHandler& handler : handlers)
    {
        if (g_sdl_registry_version.load(std::memory_order_acquire) !=
            snapshot_version)
        {
            break;
        }

        if (handler.event_type != ULTRON_EVENT_ANY &&
            handler.event_type != event.type)
        {
            continue;
        }

        try
        {
            if (handler.callback(&event, handler.user_data))
                return true;
        }
        catch (const std::exception& exception)
        {
            SDL_LogError(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: SDL event handler '%s' threw: %s",
                handler.name.c_str(), exception.what());
        }
        catch (...)
        {
            SDL_LogError(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: SDL event handler '%s' threw an unknown exception.",
                handler.name.c_str());
        }
    }

    return false;
}

bool DispatchRegisteredSDLEvent(const SDL_Event& event)
{
    std::lock_guard dispatch_lock(GetCallbackDispatchMutex());

    static SDLEventRegistry cached_handlers;
    static uint64_t cached_version = 0;
    static bool dispatching = false;

    const uint64_t current_version =
        g_sdl_registry_version.load(std::memory_order_acquire);

    if (!dispatching)
    {
        if (cached_version != current_version)
        {
            std::lock_guard lock(GetSDLEventRegistryMutex());
            cached_handlers = GetSDLEventRegistry();
            cached_version =
                g_sdl_registry_version.load(std::memory_order_relaxed);
        }

        struct DispatchGuard
        {
            bool& flag;
            explicit DispatchGuard(bool& value) : flag(value) { flag = true; }
            ~DispatchGuard() { flag = false; }
        } guard(dispatching);

        return DispatchRegisteredSDLEventList(
            cached_handlers, event, cached_version);
    }

    SDLEventRegistry local_handlers;
    uint64_t local_version = 0;
    {
        std::lock_guard lock(GetSDLEventRegistryMutex());
        local_handlers = GetSDLEventRegistry();
        local_version = g_sdl_registry_version.load(std::memory_order_relaxed);
    }
    return DispatchRegisteredSDLEventList(local_handlers, event, local_version);
}

// -----------------------------------------------------------------------------
// RmlUi event registry and listener bridge
// -----------------------------------------------------------------------------

struct RmlEventHandler
{
    std::string name;
    std::string event_name;
    UltronRmlEventCallback callback = nullptr;
    void* user_data = nullptr;
    int priority = 0;
};

using RmlEventRegistry = std::vector<RmlEventHandler>;

RmlEventRegistry& GetRmlEventRegistry()
{
    static RmlEventRegistry registry;
    return registry;
}

std::mutex& GetRmlEventRegistryMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::atomic<uint64_t> g_rml_registry_version{1};

class RmlEventBridgeListener final : public Rml::EventListener
{
public:
    RmlEventBridgeListener(Rml::Element* context_root, std::string event_name)
        : context_root_(context_root), event_name_(std::move(event_name))
    {
    }

    void ProcessEvent(Rml::Event& event) override;

    const std::string& GetEventName() const noexcept
    {
        return event_name_;
    }

private:
    Rml::Element* context_root_ = nullptr;
    std::string event_name_;
};

std::vector<std::unique_ptr<RmlEventBridgeListener>> g_rml_event_listeners;

bool IsUIThread();
bool RequireUIThread(const char* function_name);
bool AttachRmlEventListener(const std::string& event_name);
bool DispatchRegisteredRmlEvent(Rml::Event& event);

bool RegisterRmlEventHandlerInternal(
    const char* name,
    const char* event_name,
    UltronRmlEventCallback callback,
    void* user_data,
    int priority)
{
    if (name == nullptr || name[0] == '\0' ||
        event_name == nullptr || event_name[0] == '\0' ||
        callback == nullptr)
    {
        return false;
    }

    const std::string module_name(name);
    const std::string registered_event_name(event_name);

    {
        std::lock_guard lock(GetRmlEventRegistryMutex());
        RmlEventRegistry& registry = GetRmlEventRegistry();

        const auto duplicate = std::find_if(
            registry.begin(), registry.end(),
            [&module_name, &registered_event_name](const RmlEventHandler& handler)
            {
                return handler.name == module_name &&
                       handler.event_name == registered_event_name;
            });

        if (duplicate != registry.end())
            return false;

        registry.push_back({
            module_name, registered_event_name, callback, user_data, priority
        });

        std::stable_sort(
            registry.begin(), registry.end(),
            [](const RmlEventHandler& left, const RmlEventHandler& right)
            {
                return left.priority > right.priority;
            });

        g_rml_registry_version.fetch_add(1, std::memory_order_release);
    }

    if (g_rml_context_ready.load(std::memory_order_acquire))
    {
        if (!RequireUIThread("Ultron_RegisterRmlEventHandler") ||
            !AttachRmlEventListener(registered_event_name))
        {
            std::lock_guard lock(GetRmlEventRegistryMutex());
            auto& registry = GetRmlEventRegistry();
            std::erase_if(
                registry,
                [&module_name, &registered_event_name](const RmlEventHandler& handler)
                {
                    return handler.name == module_name &&
                           handler.event_name == registered_event_name;
                });
            g_rml_registry_version.fetch_add(1, std::memory_order_release);
            return false;
        }
    }

    return true;
}

bool DispatchRegisteredRmlEventList(
    const RmlEventRegistry& handlers,
    Rml::Event& event,
    uint64_t snapshot_version)
{
    const Rml::String& raw_type = event.GetType();
    const std::string_view event_name(raw_type.c_str(), raw_type.size());

    for (const RmlEventHandler& handler : handlers)
    {
        if (g_rml_registry_version.load(std::memory_order_acquire) !=
            snapshot_version)
        {
            break;
        }

        if (handler.event_name != event_name)
            continue;

        try
        {
            if (handler.callback(&event, handler.user_data))
                return true;
        }
        catch (const std::exception& exception)
        {
            SDL_LogError(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: RmlUi event handler '%s' (%s) threw: %s",
                handler.name.c_str(), handler.event_name.c_str(), exception.what());
        }
        catch (...)
        {
            SDL_LogError(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: RmlUi event handler '%s' (%s) threw an unknown exception.",
                handler.name.c_str(), handler.event_name.c_str());
        }
    }

    return false;
}

bool DispatchRegisteredRmlEvent(Rml::Event& event)
{
    std::lock_guard dispatch_lock(GetCallbackDispatchMutex());

    static RmlEventRegistry cached_handlers;
    static uint64_t cached_version = 0;
    static bool dispatching = false;

    const uint64_t current_version =
        g_rml_registry_version.load(std::memory_order_acquire);

    if (!dispatching)
    {
        if (cached_version != current_version)
        {
            std::lock_guard lock(GetRmlEventRegistryMutex());
            cached_handlers = GetRmlEventRegistry();
            cached_version =
                g_rml_registry_version.load(std::memory_order_relaxed);
        }

        struct DispatchGuard
        {
            bool& flag;
            explicit DispatchGuard(bool& value) : flag(value) { flag = true; }
            ~DispatchGuard() { flag = false; }
        } guard(dispatching);

        return DispatchRegisteredRmlEventList(
            cached_handlers, event, cached_version);
    }

    RmlEventRegistry local_handlers;
    uint64_t local_version = 0;
    {
        std::lock_guard lock(GetRmlEventRegistryMutex());
        local_handlers = GetRmlEventRegistry();
        local_version = g_rml_registry_version.load(std::memory_order_relaxed);
    }
    return DispatchRegisteredRmlEventList(local_handlers, event, local_version);
}

// -----------------------------------------------------------------------------
// Frame callback registry
// -----------------------------------------------------------------------------

struct FrameCallbackHandler
{
    std::string name;
    UltronFrameCallback callback = nullptr;
    void* user_data = nullptr;
    int priority = 0;
};

using FrameCallbackRegistry = std::vector<FrameCallbackHandler>;

FrameCallbackRegistry& GetFrameCallbackRegistry()
{
    static FrameCallbackRegistry registry;
    return registry;
}

std::mutex& GetFrameCallbackRegistryMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::atomic<uint64_t> g_frame_registry_version{1};

void DispatchFrameCallbacks(float delta_seconds, Uint64 now_ms)
{
    std::lock_guard dispatch_lock(GetCallbackDispatchMutex());

    static FrameCallbackRegistry cached_callbacks;
    static uint64_t cached_version = 0;

    const uint64_t current_version =
        g_frame_registry_version.load(std::memory_order_acquire);

    if (cached_version != current_version)
    {
        std::lock_guard lock(GetFrameCallbackRegistryMutex());
        cached_callbacks = GetFrameCallbackRegistry();
        cached_version =
            g_frame_registry_version.load(std::memory_order_relaxed);
    }

    const uint64_t snapshot_version = cached_version;
    for (const FrameCallbackHandler& entry : cached_callbacks)
    {
        if (g_frame_registry_version.load(std::memory_order_acquire) !=
            snapshot_version)
        {
            break;
        }

        if (entry.callback == nullptr)
            continue;

        try
        {
            entry.callback(delta_seconds, now_ms, entry.user_data);
        }
        catch (const std::exception& exception)
        {
            SDL_LogError(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: frame callback '%s' threw: %s",
                entry.name.c_str(), exception.what());
        }
        catch (...)
        {
            SDL_LogError(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: frame callback '%s' threw an unknown exception.",
                entry.name.c_str());
        }
    }
}

// -----------------------------------------------------------------------------
// UI task queue
// -----------------------------------------------------------------------------

struct PendingUITask
{
    UltronUITaskCallback callback = nullptr;
    void* user_data = nullptr;
    UltronUITaskCleanupCallback cleanup = nullptr;
};

struct UITaskQueue
{
    std::mutex mutex;
    std::queue<PendingUITask> tasks;
};

UITaskQueue& GetUITaskQueue()
{
    static UITaskQueue queue;
    return queue;
}

bool IsUIThread()
{
    return g_ui_thread_id != std::thread::id{} &&
           std::this_thread::get_id() == g_ui_thread_id;
}

bool RequireUIThread(const char* function_name)
{
    if (IsUIThread())
        return true;

    SDL_LogWarn(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: %s must run on the UI thread. Use Ultron_PostToUI from background threads.",
        function_name != nullptr ? function_name : "GUI API");
    return false;
}

bool AttachRmlEventListener(const std::string& event_name)
{
    if (!RequireUIThread("RmlUi event listener attachment") ||
        g_context_root == nullptr || event_name.empty())
    {
        return false;
    }

    const auto existing = std::find_if(
        g_rml_event_listeners.begin(), g_rml_event_listeners.end(),
        [&event_name](const auto& listener)
        {
            return listener != nullptr && listener->GetEventName() == event_name;
        });

    if (existing != g_rml_event_listeners.end())
        return true;

    auto listener = std::make_unique<RmlEventBridgeListener>(
        g_context_root, event_name);

    g_context_root->AddEventListener(event_name.c_str(), listener.get(), true);
    g_rml_event_listeners.push_back(std::move(listener));
    return true;
}

void AttachRegisteredRmlEventListeners()
{
    if (!RequireUIThread("AttachRegisteredRmlEventListeners") ||
        g_context_root == nullptr)
    {
        return;
    }

    std::vector<std::string> event_names;
    event_names.emplace_back("click");

    {
        std::lock_guard lock(GetRmlEventRegistryMutex());
        const RmlEventRegistry& registry = GetRmlEventRegistry();
        event_names.reserve(registry.size() + 1);

        for (const RmlEventHandler& handler : registry)
            event_names.push_back(handler.event_name);
    }

    std::sort(event_names.begin(), event_names.end());
    event_names.erase(
        std::unique(event_names.begin(), event_names.end()),
        event_names.end());

    for (const std::string& event_name : event_names)
        AttachRmlEventListener(event_name);
}

void RunUITaskCleanup(const PendingUITask& task)
{
    if (task.cleanup == nullptr)
        return;

    try
    {
        task.cleanup(task.user_data);
    }
    catch (const std::exception& exception)
    {
        SDL_LogError(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: UI task cleanup threw an exception: %s",
            exception.what());
    }
    catch (...)
    {
        SDL_LogError(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: UI task cleanup threw an unknown exception.");
    }
}

void ProcessPendingUITasks()
{
    UITaskQueue& queue = GetUITaskQueue();
    std::queue<PendingUITask> pending;

    {
        std::lock_guard lock(queue.mutex);
        pending.swap(queue.tasks);
    }

    while (!pending.empty())
    {
        const PendingUITask task = pending.front();
        pending.pop();

        if (task.callback != nullptr)
        {
            try
            {
                task.callback(task.user_data);
            }
            catch (const std::exception& exception)
            {
                SDL_LogError(
                    SDL_LOG_CATEGORY_APPLICATION,
                    "Ultron: UI task threw an exception: %s",
                    exception.what());
            }
            catch (...)
            {
                SDL_LogError(
                    SDL_LOG_CATEGORY_APPLICATION,
                    "Ultron: UI task threw an unknown exception.");
            }
        }

        RunUITaskCleanup(task);
    }
}

void StopAcceptingUITasks()
{
    g_accept_ui_tasks.store(false, std::memory_order_release);

    std::queue<PendingUITask> discarded;
    {
        UITaskQueue& queue = GetUITaskQueue();
        std::lock_guard lock(queue.mutex);
        discarded.swap(queue.tasks);
    }

    while (!discarded.empty())
    {
        const PendingUITask task = discarded.front();
        discarded.pop();
        RunUITaskCleanup(task);
    }
}

// -----------------------------------------------------------------------------
// SDL-backed RmlUi file interface
// -----------------------------------------------------------------------------

class SDLFileInterface final : public Rml::FileInterface
{
private:
    static SDL_IOStream* ToStream(Rml::FileHandle file)
    {
        return reinterpret_cast<SDL_IOStream*>(file);
    }

public:
    Rml::FileHandle Open(const Rml::String& path) override
    {
        SDL_IOStream* stream = SDL_IOFromFile(path.c_str(), "rb");
        if (stream == nullptr)
        {
            SDL_LogWarn(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: unable to open UI resource '%s': %s",
                path.c_str(), SDL_GetError());
            SDL_ClearError();
            return 0;
        }

        return reinterpret_cast<Rml::FileHandle>(stream);
    }

    void Close(Rml::FileHandle file) override
    {
        if (file != 0)
            SDL_CloseIO(ToStream(file));
    }

    size_t Read(void* buffer, size_t size, Rml::FileHandle file) override
    {
        if (file == 0 || buffer == nullptr || size == 0)
            return 0;
        return SDL_ReadIO(ToStream(file), buffer, size);
    }

    bool Seek(Rml::FileHandle file, long offset, int origin) override
    {
        if (file == 0)
            return false;

        SDL_IOWhence whence;
        switch (origin)
        {
            case SEEK_SET: whence = SDL_IO_SEEK_SET; break;
            case SEEK_CUR: whence = SDL_IO_SEEK_CUR; break;
            case SEEK_END: whence = SDL_IO_SEEK_END; break;
            default: return false;
        }

        return SDL_SeekIO(
            ToStream(file), static_cast<Sint64>(offset), whence) >= 0;
    }

    size_t Tell(Rml::FileHandle file) override
    {
        if (file == 0)
            return 0;

        const Sint64 position = SDL_TellIO(ToStream(file));
        return position >= 0 ? static_cast<size_t>(position) : 0;
    }
};

// -----------------------------------------------------------------------------
// RmlUi event bridge: generic events plus data-action clicks
// -----------------------------------------------------------------------------

void DispatchActionFromRmlEvent(Rml::Event& event, Rml::Element* context_root)
{
    if (context_root == nullptr)
        return;

    Rml::Element* element = event.GetTargetElement();
    while (element != nullptr && element != context_root)
    {
        if (element->HasAttribute("data-action"))
        {
            const Rml::String action_name = element->GetAttribute<Rml::String>(
                "data-action", Rml::String{});

            if (!action_name.empty())
            {
                DispatchAction(action_name);
                return;
            }
        }
        element = element->GetParentNode();
    }
}

void RmlEventBridgeListener::ProcessEvent(Rml::Event& event)
{
    if (DispatchRegisteredRmlEvent(event))
    {
        event.StopPropagation();
        return;
    }

    if (event.GetType() == "click")
        DispatchActionFromRmlEvent(event, context_root_);
}

// -----------------------------------------------------------------------------
// Path and string helpers
// -----------------------------------------------------------------------------

std::string NormalizeDocumentKey(std::string_view value)
{
    std::string out;
    out.reserve(value.size());

    for (const char ch : value)
    {
        out.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool StartsWith(const std::string& value, const std::string& prefix)
{
    return value.size() >= prefix.size() &&
           value.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWithRml(const std::string& path)
{
    if (path.size() < 4)
        return false;

    const size_t offset = path.size() - 4;
    return std::tolower(static_cast<unsigned char>(path[offset])) == '.' &&
           std::tolower(static_cast<unsigned char>(path[offset + 1])) == 'r' &&
           std::tolower(static_cast<unsigned char>(path[offset + 2])) == 'm' &&
           std::tolower(static_cast<unsigned char>(path[offset + 3])) == 'l';
}

std::string NormalizeSlashes(std::string path)
{
    for (char& character : path)
    {
        if (character == '\\')
            character = '/';
    }
    return path;
}

std::string GetRmlLoadPath(const char* discovered_path)
{
    if (discovered_path == nullptr || discovered_path[0] == '\0')
        return {};

    std::string path = NormalizeSlashes(discovered_path);
    while (StartsWith(path, "./"))
        path.erase(0, 2);

    if (StartsWith(path, "assets://") || (!path.empty() && path[0] == '/'))
        return path;
    if (StartsWith(path, "ui/"))
        return path;
    return std::string(kUiDirectory) + "/" + path;
}

bool EndsWithFontExtension(const std::string& path)
{
    const auto ends_with = [&path](const char* extension)
    {
        const size_t extension_length = std::char_traits<char>::length(extension);
        if (path.size() < extension_length)
            return false;

        const size_t offset = path.size() - extension_length;
        for (size_t i = 0; i < extension_length; ++i)
        {
            if (std::tolower(static_cast<unsigned char>(path[offset + i])) !=
                std::tolower(static_cast<unsigned char>(extension[i])))
            {
                return false;
            }
        }
        return true;
    };

    return ends_with(".ttf") || ends_with(".otf");
}

std::string GetFontLoadPath(const char* discovered_path)
{
    if (discovered_path == nullptr || discovered_path[0] == '\0')
        return {};

    std::string path = NormalizeSlashes(discovered_path);
    while (StartsWith(path, "./"))
        path.erase(0, 2);

    if (StartsWith(path, "assets://") || (!path.empty() && path[0] == '/'))
        return path;
    if (StartsWith(path, "fonts/"))
        return path;
    return std::string(kFontsDirectory) + "/" + path;
}

// -----------------------------------------------------------------------------
// Automatic font loading (top-level files in fonts/)
// -----------------------------------------------------------------------------

void CollectFontFiles(const char* pattern, std::vector<std::string>& font_files)
{
    int file_count = 0;
    char** discovered_files = SDL_GlobDirectory(
        kFontsDirectory, pattern, SDL_GLOB_CASEINSENSITIVE, &file_count);

    if (discovered_files == nullptr)
    {
        SDL_ClearError();
        return;
    }

    for (int index = 0; index < file_count; ++index)
    {
        if (discovered_files[index] == nullptr)
            continue;

        std::string path = GetFontLoadPath(discovered_files[index]);
        if (!path.empty() && EndsWithFontExtension(path))
            font_files.push_back(std::move(path));
    }

    SDL_free(discovered_files);
}

size_t AutoLoadFontsFromFonts()
{
    std::vector<std::string> font_files;
    CollectFontFiles("*.ttf", font_files);
    CollectFontFiles("*.otf", font_files);

    std::sort(font_files.begin(), font_files.end());
    font_files.erase(
        std::unique(font_files.begin(), font_files.end()), font_files.end());

    if (font_files.empty())
    {
        SDL_LogInfo(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: no TTF/OTF fonts found in '%s'; continuing.",
            kFontsDirectory);
        return 0;
    }

    size_t registered_count = 0;
    for (const std::string& font_path : font_files)
    {
        if (Rml::LoadFontFace(font_path.c_str()))
        {
            ++registered_count;
            SDL_LogInfo(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: registered font '%s'.", font_path.c_str());
        }
        else
        {
            RecordStartupIssue("Failed to register font: " + font_path);
            SDL_LogWarn(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: unable to register font '%s'; skipping.",
                font_path.c_str());
        }
    }

    SDL_LogInfo(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: automatically registered %zu of %zu font(s).",
        registered_count, font_files.size());
    return registered_count;
}

// -----------------------------------------------------------------------------
// Document layer setup & automatic RML loader (top-level *.rml files in ui/)
// -----------------------------------------------------------------------------

void ConfigureDocumentBaseLayer(Rml::ElementDocument* document)
{
    if (document == nullptr)
        return;

    // Anchor every loaded document at (0, 0) outside normal vertical flow so
    // multiple loaded/hidden/overlay documents never push each other off-screen
    // and explicit z-index stacking always works reliably.
    document->SetProperty("position", "absolute");
    document->SetProperty("left", "0px");
    document->SetProperty("top", "0px");
    document->SetProperty("z-index", "0");
}

std::string GetDocumentNameFromPath(const std::string& load_path)
{
    std::string path = NormalizeSlashes(load_path);

    if (StartsWith(path, "assets://"))
        path.erase(0, 9);

    while (StartsWith(path, "./"))
        path.erase(0, 2);

    if (StartsWith(path, "ui/"))
        path.erase(0, 3);
    else
    {
        const size_t marker = path.find("/ui/");
        if (marker != std::string::npos)
            path.erase(0, marker + 4);
    }

    if (EndsWithRml(path))
        path.resize(path.size() - 4);

    return NormalizeDocumentKey(path);
}

struct DiscoveredDocument
{
    std::string name;
    std::string path;
};

size_t AutoLoadDocumentsFromUI(std::string& startup_document_name)
{
    startup_document_name.clear();

    int file_count = 0;
    char** discovered_files = SDL_GlobDirectory(
        kUiDirectory, "*.rml", SDL_GLOB_CASEINSENSITIVE, &file_count);

    if (discovered_files == nullptr)
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: unable to scan '%s' for RML files: %s",
            kUiDirectory, SDL_GetError());
        SDL_ClearError();
        return 0;
    }

    std::vector<DiscoveredDocument> candidates;
    candidates.reserve(file_count > 0 ? static_cast<size_t>(file_count) : 0);

    for (int index = 0; index < file_count; ++index)
    {
        if (discovered_files[index] == nullptr)
            continue;

        std::string path = GetRmlLoadPath(discovered_files[index]);
        if (path.empty() || !EndsWithRml(path))
            continue;

        std::string name = GetDocumentNameFromPath(path);
        if (name.empty())
        {
            SDL_LogWarn(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: skipped RML file with an empty document name.");
            continue;
        }

        if (name == kFallbackDocumentName)
        {
            SDL_LogWarn(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: skipped reserved document name '%s'.", name.c_str());
            continue;
        }

        candidates.push_back({std::move(name), std::move(path)});
    }

    SDL_free(discovered_files);

    std::sort(
        candidates.begin(), candidates.end(),
        [](const DiscoveredDocument& left, const DiscoveredDocument& right)
        {
            return left.path < right.path;
        });

    size_t loaded_count = 0;
    for (const DiscoveredDocument& candidate : candidates)
    {
        if (g_documents.find(candidate.name) != g_documents.end())
        {
            SDL_LogWarn(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: duplicate screen name '%s'; skipped '%s'.",
                candidate.name.c_str(), candidate.path.c_str());
            continue;
        }

        Rml::ElementDocument* document =
            g_context->LoadDocument(candidate.path.c_str());

        if (document == nullptr)
        {
            RecordStartupIssue(
                "Failed to load RML screen '" + candidate.name +
                "' from '" + candidate.path + "'.");
            SDL_LogWarn(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: failed to load screen '%s' from '%s'.",
                candidate.name.c_str(), candidate.path.c_str());
            continue;
        }

        ConfigureDocumentBaseLayer(document);
        document->Hide();
        g_documents.emplace(candidate.name, document);

        if (startup_document_name.empty())
            startup_document_name = candidate.name;

        ++loaded_count;
        SDL_LogInfo(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: registered screen '%s' from '%s'.",
            candidate.name.c_str(), candidate.path.c_str());
    }

    // Prefer "home" as the startup base screen whenever ui/home.rml exists.
    if (g_documents.find(kPreferredStartupDocument) != g_documents.end())
        startup_document_name = kPreferredStartupDocument;

    SDL_LogInfo(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: automatic loader registered %zu screen(s).", loaded_count);
    return loaded_count;
}

// -----------------------------------------------------------------------------
// Multiple-screen and overlay navigation
// -----------------------------------------------------------------------------

Rml::ElementDocument* FindDocument(const char* document_name)
{
    if (document_name == nullptr || document_name[0] == '\0')
        return nullptr;

    const auto found = g_documents.find(NormalizeDocumentKey(document_name));
    return found != g_documents.end() ? found->second : nullptr;
}

std::string FindDocumentNameContainingElement(
    const char* element_id,
    bool skip_active_document)
{
    if (element_id == nullptr || element_id[0] == '\0')
        return {};

    for (auto it = g_overlay_stack.rbegin(); it != g_overlay_stack.rend(); ++it)
    {
        if (Rml::ElementDocument* doc = FindDocument(it->c_str()))
        {
            if (doc->GetElementById(element_id) != nullptr)
                return *it;
        }
    }

    for (const auto& entry : g_documents)
    {
        if (entry.second == nullptr)
            continue;
        if (skip_active_document && entry.second == g_active_document)
            continue;
        if (entry.second->GetElementById(element_id) != nullptr)
            return entry.first;
    }

    return {};
}

void DismissActiveFocusAndKeyboard()
{
    CancelAllActiveTouches();
#if defined(__ANDROID__)
    ResetPendingBackspaces();
#endif
    if (g_context != nullptr)
    {
        if (Rml::Element* focused = g_context->GetFocusElement())
            focused->Blur();
        g_context->ProcessMouseLeave();
    }
#if defined(__ANDROID__)
    if (g_window != nullptr)
    {
        SDL_ClearComposition(g_window);
        if (SDL_TextInputActive(g_window))
        {
            if (!SDL_StopTextInput(g_window))
            {
                SDL_LogWarn(
                    SDL_LOG_CATEGORY_APPLICATION,
                    "Ultron: SDL_StopTextInput failed during layer transition: %s",
                    SDL_GetError());
                SDL_ClearError();
            }
        }
    }
#endif
}

Rml::ElementDocument* EnsureDocumentLoaded(
    const char* document_name,
    const char* rml_path)
{
    if (g_context == nullptr ||
        document_name == nullptr || document_name[0] == '\0')
    {
        return nullptr;
    }

    const std::string key = NormalizeDocumentKey(document_name);
    const auto found = g_documents.find(key);
    if (found != g_documents.end())
        return found->second;

    if (rml_path == nullptr || rml_path[0] == '\0')
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: document '%s' is not loaded and no RML path was supplied.",
            document_name);
        return nullptr;
    }

    Rml::ElementDocument* document = g_context->LoadDocument(rml_path);
    if (document == nullptr)
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: failed to load document '%s' from '%s'.",
            document_name, rml_path);
        return nullptr;
    }

    ConfigureDocumentBaseLayer(document);
    document->Hide();
    g_documents.emplace(key, document);
    return document;
}

void RefreshOverlayZOrder()
{
    // Pin overlays at (0, 0) filling the viewport and stack them above the
    // base screen's z-index: 0 stacking context.
    int z_index = 10000;
    for (const std::string& overlay_name : g_overlay_stack)
    {
        if (Rml::ElementDocument* doc = FindDocument(overlay_name.c_str()))
        {
            doc->SetProperty("position", "absolute");
            doc->SetProperty("left", "0px");
            doc->SetProperty("top", "0px");
            doc->SetProperty("width", "100%");
            doc->SetProperty("height", "100%");
            doc->SetProperty("z-index", std::to_string(z_index++));
            doc->PullToFront();
        }
    }
}

void HideAllOverlaysInternal()
{
    if (g_overlay_stack.empty())
        return;

    DismissActiveFocusAndKeyboard();

    for (auto it = g_overlay_stack.rbegin(); it != g_overlay_stack.rend(); ++it)
    {
        if (Rml::ElementDocument* doc = FindDocument(it->c_str()))
        {
            doc->RemoveProperty("width");
            doc->RemoveProperty("height");
            ConfigureDocumentBaseLayer(doc);
            doc->Hide();
        }
    }

    g_overlay_stack.clear();
}

bool ShowOverlayInternal(const char* document_name, const char* rml_path)
{
    if (!RequireUIThread("Ultron_ShowOverlay") || g_context == nullptr)
        return false;
    if (document_name == nullptr || document_name[0] == '\0')
        return false;

    Rml::ElementDocument* overlay = EnsureDocumentLoaded(document_name, rml_path);
    if (overlay == nullptr)
        return false;

    if (overlay == g_active_document)
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: '%s' is already the active base screen; cannot open as overlay.",
            document_name);
        return false;
    }

    const std::string key = NormalizeDocumentKey(document_name);
    const bool already_top =
        !g_overlay_stack.empty() && g_overlay_stack.back() == key;

    if (!already_top)
    {
        DismissActiveFocusAndKeyboard();
        std::erase(g_overlay_stack, key);
        g_overlay_stack.push_back(key);
    }

    overlay->Show();
    RefreshOverlayZOrder();

    SDL_LogInfo(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: overlay '%s' shown (active overlays: %zu).",
        key.c_str(), g_overlay_stack.size());
    return true;
}

bool HideOverlayInternal(const char* document_name)
{
    if (!RequireUIThread("Ultron_HideOverlay") || g_overlay_stack.empty())
        return false;

    std::string target_key;
    if (document_name == nullptr || document_name[0] == '\0')
    {
        target_key = g_overlay_stack.back();
    }
    else
    {
        target_key = NormalizeDocumentKey(document_name);
        if (std::find(g_overlay_stack.begin(), g_overlay_stack.end(), target_key) ==
            g_overlay_stack.end())
        {
            return false;
        }
    }

    Rml::ElementDocument* overlay = FindDocument(target_key.c_str());
    std::erase(g_overlay_stack, target_key);

    CancelAllActiveTouches();
#if defined(__ANDROID__)
    ResetPendingBackspaces();
#endif

    if (g_context != nullptr && overlay != nullptr)
    {
        if (Rml::Element* focused = g_context->GetFocusElement();
            focused != nullptr && focused->GetOwnerDocument() == overlay)
        {
            focused->Blur();
#if defined(__ANDROID__)
            if (g_window != nullptr)
            {
                SDL_ClearComposition(g_window);
                if (SDL_TextInputActive(g_window))
                    SDL_StopTextInput(g_window);
            }
#endif
        }
        g_context->ProcessMouseLeave();
    }

    if (overlay != nullptr)
    {
        overlay->RemoveProperty("width");
        overlay->RemoveProperty("height");
        ConfigureDocumentBaseLayer(overlay);
        overlay->Hide();
    }

    RefreshOverlayZOrder();

    SDL_LogInfo(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: overlay '%s' hidden (remaining overlays: %zu).",
        target_key.c_str(), g_overlay_stack.size());
    return true;
}

bool SwitchToLoadedDocument(const std::string& document_name, bool remember_current)
{
    const std::string key = NormalizeDocumentKey(document_name);
    const auto found = g_documents.find(key);
    if (found == g_documents.end() || found->second == nullptr)
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: document '%s' is not loaded.", document_name.c_str());
        return false;
    }

    HideAllOverlaysInternal();

    Rml::ElementDocument* next_document = found->second;
    if (next_document == g_active_document)
    {
        ConfigureDocumentBaseLayer(next_document);
        next_document->Show();
        g_active_document_name = key;
        return true;
    }

    if (remember_current && g_active_document != nullptr &&
        !g_active_document_name.empty())
    {
        g_document_history.push_back(g_active_document_name);
    }

    if (g_active_document != nullptr)
    {
        DismissActiveFocusAndKeyboard();
        g_active_document->Hide();
    }

    ConfigureDocumentBaseLayer(next_document);
    next_document->Show();
    g_active_document = next_document;
    g_active_document_name = key;

    SDL_LogInfo(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: active document is now '%s'.",
        g_active_document_name.c_str());
    return true;
}

bool ShowDocumentInternal(
    const char* document_name,
    const char* rml_path,
    bool remember_current)
{
    if (!RequireUIThread("Ultron_ShowDocument") || g_context == nullptr)
        return false;
    if (document_name == nullptr || document_name[0] == '\0')
        return false;

    if (EnsureDocumentLoaded(document_name, rml_path) == nullptr)
        return false;

    return SwitchToLoadedDocument(std::string(document_name), remember_current);
}

Rml::Element* FindActiveElement(const char* element_id)
{
    if (element_id == nullptr || element_id[0] == '\0')
        return nullptr;

    for (auto it = g_overlay_stack.rbegin(); it != g_overlay_stack.rend(); ++it)
    {
        if (Rml::ElementDocument* overlay = FindDocument(it->c_str()))
        {
            if (Rml::Element* found = overlay->GetElementById(element_id))
                return found;
        }
    }

    if (g_active_document != nullptr)
        return g_active_document->GetElementById(element_id);

    return nullptr;
}

Rml::String EscapeRmlText(std::string_view text)
{
    Rml::String escaped;
    escaped.reserve(text.size());

    for (const char character : text)
    {
        switch (character)
        {
            case '&': escaped += "&amp;"; break;
            case '<': escaped += "&lt;"; break;
            case '>': escaped += "&gt;"; break;
            default: escaped += character; break;
        }
    }
    return escaped;
}

// -----------------------------------------------------------------------------
// Embedded black fallback document
// -----------------------------------------------------------------------------

bool ShowBlackFallback()
{
    if (g_context == nullptr)
        return false;

    RecordStartupIssue(
        "No valid UI screen could be loaded; showing embedded black fallback.");

    const Rml::String fallback_ui = R"rml(
<rml>
  <head>
    <style>
      body {
        margin: 0px;
        width: 100%;
        height: 100%;
        background-color: #000000;
        color: #ffffff;
      }
    </style>
  </head>
  <body></body>
</rml>
)rml";

    Rml::ElementDocument* fallback_document =
        g_context->LoadDocumentFromMemory(
            fallback_ui, "[embedded-ultron-black-fallback.rml]");

    if (fallback_document == nullptr)
    {
        SDL_LogError(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: unable to create embedded black fallback.");
        return false;
    }

    ConfigureDocumentBaseLayer(fallback_document);
    fallback_document->Hide();
    g_documents.emplace(kFallbackDocumentName, fallback_document);

    SDL_LogWarn(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: no valid UI screen found; showing embedded black fallback.");

    return SwitchToLoadedDocument(kFallbackDocumentName, false);
}

// -----------------------------------------------------------------------------
// Touch helpers
// -----------------------------------------------------------------------------

Rml::TouchId AllocateRmlTouchId()
{
    for (;;)
    {
        const Rml::TouchId candidate = g_next_rml_touch_id++;
        if (candidate == 0)
            continue;

        bool already_used = false;
        for (const auto& entry : g_active_touches)
        {
            if (entry.second == candidate)
            {
                already_used = true;
                break;
            }
        }

        if (!already_used)
            return candidate;
    }
}

Rml::Touch MakeRmlTouch(const SDL_Event& event, Rml::TouchId identifier)
{
    const Rml::Vector2i dimensions = g_context->GetDimensions();
    const Rml::Vector2f position{
        event.tfinger.x * static_cast<float>(dimensions.x),
        event.tfinger.y * static_cast<float>(dimensions.y)
    };
    return Rml::Touch{identifier, position};
}

void CancelRmlTouchStates(const Rml::TouchList& touches)
{
    if (g_context == nullptr || touches.empty())
        return;

    g_context->ProcessMouseMove(-1, -1, RmlSDL::GetKeyModifierState());
    g_context->ProcessTouchCancel(touches);
}

void CancelTouchForKey(const SDLTouchKey& key)
{
    const auto found = g_active_touches.find(key);
    if (found == g_active_touches.end())
        return;

    if (g_context != nullptr)
    {
        Rml::TouchList touches;
        touches.push_back(Rml::Touch{
            found->second, Rml::Vector2f{0.0f, 0.0f}
        });
        CancelRmlTouchStates(touches);
    }

    g_active_touches.erase(found);
}

void CancelAllActiveTouches()
{
    if (g_active_touches.empty())
        return;

    if (g_context != nullptr)
    {
        Rml::TouchList touches;
        touches.reserve(g_active_touches.size());

        for (const auto& entry : g_active_touches)
        {
            touches.push_back(Rml::Touch{
                entry.second, Rml::Vector2f{0.0f, 0.0f}
            });
        }
        CancelRmlTouchStates(touches);
    }

    g_active_touches.clear();
}

void HandleTouchEvent(const SDL_Event& event)
{
    if (g_context == nullptr)
        return;

    const SDLTouchKey key{event.tfinger.touchID, event.tfinger.fingerID};

    if (g_paused.load(std::memory_order_acquire))
    {
        CancelTouchForKey(key);
        return;
    }

    switch (event.type)
    {
        case SDL_EVENT_FINGER_DOWN:
        {
            const auto existing = g_active_touches.find(key);
            if (existing != g_active_touches.end())
            {
                SDL_LogWarn(
                    SDL_LOG_CATEGORY_APPLICATION,
                    "Ultron: duplicate finger-down; cancelling stale touch.");
                CancelTouchForKey(key);
            }

            const Rml::TouchId identifier = AllocateRmlTouchId();
            g_active_touches.emplace(key, identifier);

            const Rml::Touch touch = MakeRmlTouch(event, identifier);
            g_context->ProcessTouchStart(
                Rml::TouchList{touch}, RmlSDL::GetKeyModifierState());
            return;
        }

        case SDL_EVENT_FINGER_MOTION:
        {
            const auto found = g_active_touches.find(key);
            if (found == g_active_touches.end())
                return;

            const Rml::Touch touch = MakeRmlTouch(event, found->second);
            g_context->ProcessTouchMove(
                Rml::TouchList{touch}, RmlSDL::GetKeyModifierState());
            return;
        }

        case SDL_EVENT_FINGER_UP:
        {
            const auto found = g_active_touches.find(key);
            if (found == g_active_touches.end())
                return;

            const Rml::Touch touch = MakeRmlTouch(event, found->second);
            g_context->ProcessTouchEnd(
                Rml::TouchList{touch}, RmlSDL::GetKeyModifierState());
            g_active_touches.erase(found);
            return;
        }

        case SDL_EVENT_FINGER_CANCELED:
            CancelTouchForKey(key);
            return;

        default:
            return;
    }
}

// -----------------------------------------------------------------------------
// Android smooth backspace
// -----------------------------------------------------------------------------

#if defined(__ANDROID__)
Rml::ElementFormControl* GetFocusedTextControl()
{
    if (g_context == nullptr)
        return nullptr;

    Rml::Element* focused = g_context->GetFocusElement();
    if (focused == nullptr)
        return nullptr;

    const Rml::String& tag = focused->GetTagName();
    if (tag != "textarea" && tag != "input")
        return nullptr;

    return static_cast<Rml::ElementFormControl*>(focused);
}

void ApplyOneBackspace(SDL_Window* window, SDL_Event& event)
{
    Rml::ElementFormControl* control = GetFocusedTextControl();
    if (control == nullptr || control->GetValue().empty())
    {
        g_pending_backspaces = 0;
        return;
    }

    RmlSDL::InputEventHandler(g_context, window, event);

    if (control->GetValue().empty())
    {
        g_pending_backspaces = 0;
        SDL_ClearComposition(window);
    }
}

void FlushPendingBackspaces(SDL_Window* window)
{
    while (g_pending_backspaces > 0 && g_context != nullptr)
    {
        --g_pending_backspaces;
        ApplyOneBackspace(window, g_pending_backspace_event);
    }
}

void StepSmoothBackspace(SDL_Window* window)
{
    if (g_pending_backspaces <= 0 || g_context == nullptr)
        return;

    const Uint64 now = SDL_GetTicks();
    Uint64 interval_ms = kSmoothBackspaceBaseMs;
    int chars_per_step = 1;

    if (g_pending_backspaces > 18)
    {
        interval_ms = kSmoothBackspaceFastMs;
        chars_per_step = 2;
    }
    else if (g_pending_backspaces > 6)
    {
        interval_ms = kSmoothBackspaceFastMs;
    }

    if (now - g_last_backspace_ms < interval_ms)
        return;

    g_last_backspace_ms = now;
    for (int i = 0; i < chars_per_step && g_pending_backspaces > 0; ++i)
    {
        --g_pending_backspaces;
        ApplyOneBackspace(window, g_pending_backspace_event);
    }
}
#endif

void HandleInputEvent(SDL_Window* window, SDL_Event& event)
{
    if (g_context == nullptr)
        return;

    switch (event.type)
    {
        case SDL_EVENT_FINGER_DOWN:
#if defined(__ANDROID__)
            FlushPendingBackspaces(window);
#endif
            HandleTouchEvent(event);
            return;

        case SDL_EVENT_FINGER_MOTION:
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
            HandleTouchEvent(event);
            return;

        case SDL_EVENT_TEXT_EDITING:
#if !defined(__ANDROID__)
            g_text_input_method_editor.HandleEdit(event.edit);
#endif
            return;

        default:
        {
#if defined(__ANDROID__)
            if (event.type == SDL_EVENT_KEY_DOWN &&
                event.key.key == SDLK_BACKSPACE)
            {
                Rml::ElementFormControl* control = GetFocusedTextControl();
                if (control != nullptr)
                {
                    if (control->GetValue().empty())
                    {
                        g_pending_backspaces = 0;
                        return;
                    }

                    const Uint64 now = SDL_GetTicks();
                    if (g_pending_backspaces == 0 &&
                        (g_last_backspace_ms == 0 ||
                         now - g_last_backspace_ms >= kSmoothBackspaceBaseMs))
                    {
                        g_last_backspace_ms = now;
                        ApplyOneBackspace(window, event);
                    }
                    else if (g_pending_backspaces < kMaxPendingBackspaces)
                    {
                        g_pending_backspace_event = event;
                        ++g_pending_backspaces;
                    }
                    return;
                }
            }

            if (event.type == SDL_EVENT_TEXT_INPUT ||
                (event.type == SDL_EVENT_KEY_DOWN &&
                 event.key.key != SDLK_BACKSPACE))
            {
                FlushPendingBackspaces(window);
            }
#endif
            RmlSDL::InputEventHandler(g_context, window, event);
            return;
        }
    }
}

// -----------------------------------------------------------------------------
// Lifecycle handling on the UI thread
// -----------------------------------------------------------------------------

void HandleApplicationEvent(const SDL_Event& event)
{
    switch (event.type)
    {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
        case SDL_EVENT_WILL_ENTER_FOREGROUND:
        {
            g_paused.store(true, std::memory_order_release);
            CancelAllActiveTouches();
#if defined(__ANDROID__)
            ResetPendingBackspaces();
#endif
            if (g_context != nullptr)
            {
                if (Rml::Element* focused = g_context->GetFocusElement())
                    focused->Blur();
                g_context->ProcessMouseLeave();
            }
            break;
        }

        case SDL_EVENT_DID_ENTER_FOREGROUND:
            g_paused.store(false, std::memory_order_release);
            break;

        case SDL_EVENT_WINDOW_FOCUS_LOST:
            CancelAllActiveTouches();
#if defined(__ANDROID__)
            ResetPendingBackspaces();
#endif
            if (g_context != nullptr)
            {
                if (Rml::Element* focused = g_context->GetFocusElement())
                    focused->Blur();
                g_context->ProcessMouseLeave();
            }
            break;

        case SDL_EVENT_LOW_MEMORY:
            g_low_memory_requested.store(false, std::memory_order_release);
            SDL_Log("Ultron: low-memory notification received.");
            break;

        case SDL_EVENT_TERMINATING:
            CancelAllActiveTouches();
#if defined(__ANDROID__)
            ResetPendingBackspaces();
#endif
            g_running.store(false, std::memory_order_release);
            break;

        case SDL_EVENT_RENDER_DEVICE_RESET:
        case SDL_EVENT_RENDER_DEVICE_LOST:
            SDL_LogError(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron: graphics device reset/lost; stopping to avoid rendering with invalid resources.");
            g_running.store(false, std::memory_order_release);
            break;

        default:
            break;
    }
}

int Fail(
    SDL_Window* window,
    SDL_GLContext gl_context,
    int code,
    const char* message)
{
    SDL_LogError(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron startup failure: %s",
        message != nullptr ? message : "unknown error");

    const char* error = SDL_GetError();
    if (error != nullptr && error[0] != '\0')
    {
        SDL_LogError(
            SDL_LOG_CATEGORY_APPLICATION,
            "SDL error: %s", error);
    }

#if defined(__ANDROID__)
    SDL_SetEventFilter(nullptr, nullptr);
#endif

    g_window = nullptr;

    if (gl_context != nullptr)
        SDL_GL_DestroyContext(gl_context);
    if (window != nullptr)
        SDL_DestroyWindow(window);

    SDL_Quit();
    return code;
}

// -----------------------------------------------------------------------------
// Window and OpenGL context creation with MSAA fallback
// -----------------------------------------------------------------------------

bool CreateWindowAndContext(
    SDL_PropertiesID properties,
    int requested_samples,
    SDL_Window*& window,
    SDL_GLContext& gl_context)
{
    const int buffer_count = requested_samples > 0 ? 1 : 0;

    if (!SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, buffer_count) ||
        !SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, requested_samples))
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: unable to set MSAA attributes (%d samples): %s",
            requested_samples, SDL_GetError());
        SDL_ClearError();
    }

    window = SDL_CreateWindowWithProperties(properties);
    if (window == nullptr)
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: window creation failed with %d MSAA samples: %s",
            requested_samples, SDL_GetError());
        return false;
    }

    gl_context = SDL_GL_CreateContext(window);
    if (gl_context == nullptr)
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: GL context creation failed with %d MSAA samples: %s",
            requested_samples, SDL_GetError());
        SDL_DestroyWindow(window);
        window = nullptr;
        return false;
    }

    if (!SDL_GL_MakeCurrent(window, gl_context))
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: unable to make GL context current with %d MSAA samples: %s",
            requested_samples, SDL_GetError());
        SDL_GL_DestroyContext(gl_context);
        SDL_DestroyWindow(window);
        gl_context = nullptr;
        window = nullptr;
        return false;
    }

    SDL_LogInfo(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: created GL window with requested MSAA samples=%d.",
        requested_samples);
    return true;
}

} // namespace

// -----------------------------------------------------------------------------
// Public action / event / frame registration APIs
// -----------------------------------------------------------------------------

extern "C" bool Ultron_RegisterAction(
    const char* name,
    UltronActionCallback callback)
{
    if (name == nullptr || name[0] == '\0' || callback == nullptr)
        return false;

    std::lock_guard lock(GetActionRegistryMutex());
    return GetActionRegistry().emplace(name, callback).second;
}

extern "C" bool Ultron_UnregisterAction(const char* name)
{
    std::lock_guard dispatch_lock(GetCallbackDispatchMutex());
    if (name == nullptr || name[0] == '\0')
        return false;

    std::lock_guard lock(GetActionRegistryMutex());
    return GetActionRegistry().erase(name) != 0;
}

extern "C" bool Ultron_RegisterEventHandler(
    const char* name,
    Uint32 event_type,
    UltronEventCallback callback,
    void* user_data,
    int priority)
{
    return RegisterSDLEventHandlerInternal(
        name, event_type, callback, user_data, priority);
}

extern "C" bool Ultron_RegisterRmlEventHandler(
    const char* name,
    const char* event_name,
    UltronRmlEventCallback callback,
    void* user_data,
    int priority)
{
    return RegisterRmlEventHandlerInternal(
        name, event_name, callback, user_data, priority);
}

extern "C" bool Ultron_UnregisterEventHandlers(const char* name)
{
    std::lock_guard dispatch_lock(GetCallbackDispatchMutex());
    if (name == nullptr || name[0] == '\0')
        return false;

    const std::string module_name(name);
    size_t removed_count = 0;

    {
        std::lock_guard lock(GetSDLEventRegistryMutex());
        auto& registry = GetSDLEventRegistry();
        const size_t old_size = registry.size();

        std::erase_if(
            registry,
            [&module_name](const SDLEventHandler& handler)
            {
                return handler.name == module_name;
            });

        if (registry.size() != old_size)
        {
            removed_count += old_size - registry.size();
            g_sdl_registry_version.fetch_add(1, std::memory_order_release);
        }
    }

    {
        std::lock_guard lock(GetRmlEventRegistryMutex());
        auto& registry = GetRmlEventRegistry();
        const size_t old_size = registry.size();

        std::erase_if(
            registry,
            [&module_name](const RmlEventHandler& handler)
            {
                return handler.name == module_name;
            });

        if (registry.size() != old_size)
        {
            removed_count += old_size - registry.size();
            g_rml_registry_version.fetch_add(1, std::memory_order_release);
        }
    }

    return removed_count != 0;
}

extern "C" bool Ultron_RegisterFrameCallback(
    const char* name,
    UltronFrameCallback callback,
    void* user_data,
    int priority)
{
    if (name == nullptr || name[0] == '\0' || callback == nullptr)
        return false;

    std::lock_guard lock(GetFrameCallbackRegistryMutex());
    FrameCallbackRegistry& registry = GetFrameCallbackRegistry();

    const auto duplicate = std::find_if(
        registry.begin(), registry.end(),
        [name](const FrameCallbackHandler& entry)
        {
            return entry.name == name;
        });

    if (duplicate != registry.end())
        return false;

    registry.push_back({name, callback, user_data, priority});
    std::stable_sort(
        registry.begin(), registry.end(),
        [](const FrameCallbackHandler& left, const FrameCallbackHandler& right)
        {
            return left.priority > right.priority;
        });

    g_frame_registry_version.fetch_add(1, std::memory_order_release);
    return true;
}

extern "C" bool Ultron_UnregisterFrameCallback(const char* name)
{
    std::lock_guard dispatch_lock(GetCallbackDispatchMutex());
    if (name == nullptr || name[0] == '\0')
        return false;

    const std::string module_name(name);
    std::lock_guard lock(GetFrameCallbackRegistryMutex());
    auto& registry = GetFrameCallbackRegistry();
    const size_t old_size = registry.size();

    std::erase_if(
        registry,
        [&module_name](const FrameCallbackHandler& entry)
        {
            return entry.name == module_name;
        });

    if (registry.size() != old_size)
    {
        g_frame_registry_version.fetch_add(1, std::memory_order_release);
        return true;
    }
    return false;
}

extern "C" bool Ultron_IsRunning()
{
    return g_running.load(std::memory_order_acquire) &&
           g_accept_ui_tasks.load(std::memory_order_acquire);
}

extern "C" Uint32 Ultron_RegisterCustomEventType()
{
    if (!g_sdl_initialized.load(std::memory_order_acquire))
        return 0;

    const Uint32 event_type = SDL_RegisterEvents(1);
    if (event_type == 0)
    {
        SDL_LogError(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: SDL_RegisterEvents failed: %s", SDL_GetError());
    }
    return event_type;
}

// -----------------------------------------------------------------------------
// Multiple-screen and overlay API
// -----------------------------------------------------------------------------

extern "C" bool Ultron_ShowDocument(
    const char* document_name,
    const char* rml_path)
{
    return ShowDocumentInternal(document_name, rml_path, true);
}

extern "C" bool Ultron_GoBack()
{
    if (!RequireUIThread("Ultron_GoBack") || g_context == nullptr)
        return false;

    while (!g_document_history.empty())
    {
        std::string previous_name = std::move(g_document_history.back());
        g_document_history.pop_back();

        if (previous_name != g_active_document_name &&
            SwitchToLoadedDocument(previous_name, false))
        {
            return true;
        }
    }
    return false;
}

extern "C" bool Ultron_IsDocumentLoaded(const char* document_name)
{
    if (!RequireUIThread("Ultron_IsDocumentLoaded"))
        return false;
    return FindDocument(document_name) != nullptr;
}

extern "C" bool Ultron_IsActiveDocument(const char* document_name)
{
    if (!RequireUIThread("Ultron_IsActiveDocument") ||
        document_name == nullptr || document_name[0] == '\0')
    {
        return false;
    }
    return g_active_document != nullptr &&
           g_active_document_name == NormalizeDocumentKey(document_name);
}

extern "C" bool Ultron_ShowOverlay(
    const char* document_name,
    const char* rml_path)
{
    return ShowOverlayInternal(document_name, rml_path);
}

extern "C" bool Ultron_HideOverlay(const char* document_name)
{
    return HideOverlayInternal(document_name);
}

extern "C" void Ultron_HideAllOverlays()
{
    if (!RequireUIThread("Ultron_HideAllOverlays"))
        return;
    HideAllOverlaysInternal();
}

extern "C" bool Ultron_IsOverlayActive(const char* document_name)
{
    if (!RequireUIThread("Ultron_IsOverlayActive"))
        return false;

    if (document_name == nullptr || document_name[0] == '\0')
        return !g_overlay_stack.empty();

    const std::string key = NormalizeDocumentKey(document_name);
    return std::find(
               g_overlay_stack.begin(),
               g_overlay_stack.end(),
               key) != g_overlay_stack.end();
}

extern "C" bool Ultron_IsTopOverlay(const char* document_name)
{
    if (!RequireUIThread("Ultron_IsTopOverlay") ||
        document_name == nullptr || document_name[0] == '\0')
    {
        return false;
    }
    return !g_overlay_stack.empty() &&
           g_overlay_stack.back() == NormalizeDocumentKey(document_name);
}

extern "C" bool Ultron_ShowOverlayByElement(const char* element_id)
{
    if (!RequireUIThread("Ultron_ShowOverlayByElement") ||
        element_id == nullptr || element_id[0] == '\0')
    {
        return false;
    }

    const std::string doc_name =
        FindDocumentNameContainingElement(element_id, true);

    if (doc_name.empty())
        return false;

    return ShowOverlayInternal(doc_name.c_str(), nullptr);
}

extern "C" bool Ultron_HideOverlayByElement(const char* element_id)
{
    if (!RequireUIThread("Ultron_HideOverlayByElement") ||
        element_id == nullptr || element_id[0] == '\0')
    {
        return false;
    }

    for (auto it = g_overlay_stack.rbegin(); it != g_overlay_stack.rend(); ++it)
    {
        if (Rml::ElementDocument* doc = FindDocument(it->c_str()))
        {
            if (doc->GetElementById(element_id) != nullptr)
            {
                const std::string target = *it;
                return HideOverlayInternal(target.c_str());
            }
        }
    }

    return false;
}

extern "C" bool Ultron_IsOverlayElementActive(const char* element_id)
{
    if (!RequireUIThread("Ultron_IsOverlayElementActive") ||
        element_id == nullptr || element_id[0] == '\0')
    {
        return false;
    }

    for (auto it = g_overlay_stack.rbegin(); it != g_overlay_stack.rend(); ++it)
    {
        if (Rml::ElementDocument* doc = FindDocument(it->c_str()))
        {
            if (doc->GetElementById(element_id) != nullptr)
                return true;
        }
    }

    return false;
}

extern "C" bool Ultron_IsTopOverlayElement(const char* element_id)
{
    if (!RequireUIThread("Ultron_IsTopOverlayElement") ||
        g_overlay_stack.empty() ||
        element_id == nullptr || element_id[0] == '\0')
    {
        return false;
    }

    Rml::ElementDocument* top = FindDocument(g_overlay_stack.back().c_str());
    return top != nullptr && top->GetElementById(element_id) != nullptr;
}

// -----------------------------------------------------------------------------
// GUI manipulation API
// -----------------------------------------------------------------------------

extern "C" bool Ultron_SetElementClass(
    const char* element_id,
    const char* class_name,
    bool enabled)
{
    if (!RequireUIThread("Ultron_SetElementClass") ||
        class_name == nullptr || class_name[0] == '\0')
    {
        return false;
    }

    Rml::Element* element = FindActiveElement(element_id);
    if (element == nullptr)
        return false;

    element->SetClass(class_name, enabled);
    return true;
}

extern "C" bool Ultron_SetElementText(
    const char* element_id,
    const char* text)
{
    if (!RequireUIThread("Ultron_SetElementText") || text == nullptr)
        return false;

    Rml::Element* element = FindActiveElement(element_id);
    if (element == nullptr)
        return false;

    element->SetInnerRML(EscapeRmlText(text));
    return true;
}

extern "C" bool Ultron_SetElementProperty(
    const char* element_id,
    const char* property_name,
    const char* value)
{
    if (!RequireUIThread("Ultron_SetElementProperty") ||
        property_name == nullptr || property_name[0] == '\0' ||
        value == nullptr)
    {
        return false;
    }

    Rml::Element* element = FindActiveElement(element_id);
    return element != nullptr && element->SetProperty(property_name, value);
}

extern "C" bool Ultron_SetElementAttribute(
    const char* element_id,
    const char* attribute_name,
    const char* value)
{
    if (!RequireUIThread("Ultron_SetElementAttribute") ||
        attribute_name == nullptr || attribute_name[0] == '\0' ||
        value == nullptr)
    {
        return false;
    }

    Rml::Element* element = FindActiveElement(element_id);
    if (element == nullptr)
        return false;

    element->SetAttribute(attribute_name, Rml::String(value));
    return true;
}

extern "C" bool Ultron_RemoveElementAttribute(
    const char* element_id,
    const char* attribute_name)
{
    if (!RequireUIThread("Ultron_RemoveElementAttribute") ||
        attribute_name == nullptr || attribute_name[0] == '\0')
    {
        return false;
    }

    Rml::Element* element = FindActiveElement(element_id);
    if (element == nullptr)
        return false;

    element->RemoveAttribute(attribute_name);
    return true;
}

// -----------------------------------------------------------------------------
// Post native work to the UI thread
// -----------------------------------------------------------------------------

extern "C" bool Ultron_PostToUI(
    UltronUITaskCallback callback,
    void* user_data,
    UltronUITaskCleanupCallback cleanup)
{
    if (callback == nullptr ||
        !g_accept_ui_tasks.load(std::memory_order_acquire))
    {
        return false;
    }

    UITaskQueue& queue = GetUITaskQueue();
    std::lock_guard lock(queue.mutex);

    if (!g_accept_ui_tasks.load(std::memory_order_relaxed))
        return false;

    queue.tasks.push({callback, user_data, cleanup});
    return true;
}

// -----------------------------------------------------------------------------
// Main application
// -----------------------------------------------------------------------------

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    constexpr int initial_width = 1280;
    constexpr int initial_height = 720;

    g_ui_thread_id = std::this_thread::get_id();
    g_running.store(true, std::memory_order_relaxed);
    g_paused.store(false, std::memory_order_relaxed);
    g_accept_ui_tasks.store(false, std::memory_order_relaxed);
    g_sdl_initialized.store(false, std::memory_order_relaxed);
    g_rml_context_ready.store(false, std::memory_order_relaxed);
    g_low_memory_requested.store(false, std::memory_order_relaxed);

    g_window = nullptr;
    g_overlay_stack.clear();
    g_active_touches.clear();
    g_next_rml_touch_id = 1;
    g_startup_issues.clear();
    g_startup_health_check_active = false;
#if defined(__ANDROID__)
    ResetPendingBackspaces();
#endif

    SDL_SetLogPriority(
        SDL_LOG_CATEGORY_APPLICATION, SDL_LOG_PRIORITY_INFO);
    SDL_Log("Ultron starting...");

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS))
        return Fail(nullptr, nullptr, 1, "SDL_Init failed");

    g_sdl_initialized.store(true, std::memory_order_release);

#if defined(__ANDROID__)
    SDL_SetEventFilter(AndroidLifecycleEventFilter, nullptr);
#else
    SDL_SetHint(SDL_HINT_IME_IMPLEMENTED_UI, "composition");
#endif

    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");

    // -------------------------------------------------------------------------
    // OpenGL ES 3.2 request
    // -------------------------------------------------------------------------

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
    SDL_GL_SetAttribute(
        SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    // -------------------------------------------------------------------------
    // Window properties
    // -------------------------------------------------------------------------

    SDL_PropertiesID properties = SDL_CreateProperties();
    if (properties == 0)
    {
        g_sdl_initialized.store(false, std::memory_order_release);
        return Fail(nullptr, nullptr, 2, "SDL_CreateProperties failed");
    }

    SDL_SetStringProperty(
        properties, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Ultron");
    SDL_SetNumberProperty(
        properties, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(
        properties, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED);
    SDL_SetNumberProperty(
        properties, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, initial_width);
    SDL_SetNumberProperty(
        properties, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, initial_height);
    SDL_SetBooleanProperty(
        properties, SDL_PROP_WINDOW_CREATE_OPENGL_BOOLEAN, true);
    SDL_SetBooleanProperty(
        properties, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(
        properties, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);

    SDL_Window* window = nullptr;
    SDL_GLContext gl_context = nullptr;
    constexpr int msaa_attempts[] = {4, 2, 0};
    bool gl_ready = false;

    for (const int samples : msaa_attempts)
    {
        if (CreateWindowAndContext(
                properties, samples, window, gl_context))
        {
            gl_ready = true;
            break;
        }
        SDL_ClearError();
    }

    SDL_DestroyProperties(properties);

    if (!gl_ready)
    {
        g_sdl_initialized.store(false, std::memory_order_release);
        return Fail(
            nullptr, nullptr, 3,
            "Unable to create an SDL window and OpenGL ES context, even without MSAA");
    }

    g_window = window;

    if (!SDL_GL_SetSwapInterval(1))
    {
        SDL_LogWarn(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: VSync could not be enabled: %s", SDL_GetError());
        SDL_ClearError();
    }

    int actual_msaa_buffers = 0;
    int actual_msaa_samples = 0;
    const bool have_msaa_info =
        SDL_GL_GetAttribute(SDL_GL_MULTISAMPLEBUFFERS, &actual_msaa_buffers) &&
        SDL_GL_GetAttribute(SDL_GL_MULTISAMPLESAMPLES, &actual_msaa_samples);

    SDL_LogInfo(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: window framebuffer MSAA: %s",
        have_msaa_info
            ? (actual_msaa_samples > 0 ? "enabled" : "not available")
            : "query unavailable");

    if (have_msaa_info)
    {
        SDL_LogInfo(
            SDL_LOG_CATEGORY_APPLICATION,
            "Ultron: window framebuffer reports %d buffers / %d samples.",
            actual_msaa_buffers, actual_msaa_samples);
    }

    const GLubyte* gl_version = glGetString(GL_VERSION);
    const GLubyte* gl_renderer = glGetString(GL_RENDERER);
    SDL_LogInfo(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: OpenGL version: %s",
        gl_version != nullptr
            ? reinterpret_cast<const char*>(gl_version) : "unknown");
    SDL_LogInfo(
        SDL_LOG_CATEGORY_APPLICATION,
        "Ultron: GPU renderer: %s",
        gl_renderer != nullptr
            ? reinterpret_cast<const char*>(gl_renderer) : "unknown");

    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    SDL_GL_SwapWindow(window);
    SDL_Log("Ultron: OpenGL ES context created.");

    // -------------------------------------------------------------------------
    // RmlUi renderer initialization
    // -------------------------------------------------------------------------

    if (!RmlGL3::Initialize())
    {
        g_sdl_initialized.store(false, std::memory_order_release);
        return Fail(window, gl_context, 6, "RmlGL3::Initialize failed");
    }

    int exit_code = 0;
    {
        UltronSystemInterface_SDL system_interface(window);
        RenderInterface_GL3 render_interface;
        SDLFileInterface file_interface;

        int width = 0;
        int height = 0;
        if (!SDL_GetWindowSizeInPixels(window, &width, &height) ||
            width < 1 || height < 1)
        {
            width = initial_width;
            height = initial_height;
        }

        render_interface.SetViewport(width, height);
        Rml::SetSystemInterface(&system_interface);
        Rml::SetRenderInterface(&render_interface);
        Rml::SetFileInterface(&file_interface);

#if !defined(__ANDROID__)
        Rml::SetTextInputHandler(&g_text_input_method_editor);
#endif

        g_startup_issues.clear();
        g_startup_health_check_active = true;

        const bool rml_initialized = Rml::Initialise();
        if (!rml_initialized)
        {
            g_startup_health_check_active = false;
            SDL_LogError(
                SDL_LOG_CATEGORY_APPLICATION,
                "Ultron startup failure: Rml::Initialise failed.");
            exit_code = 7;
        }
        else
        {
            g_context = Rml::CreateContext("main", Rml::Vector2i(width, height));
            if (g_context == nullptr)
            {
                g_startup_health_check_active = false;
                SDL_LogError(
                    SDL_LOG_CATEGORY_APPLICATION,
                    "Ultron startup failure: Rml::CreateContext failed.");
                Rml::Shutdown();
                exit_code = 8;
            }
            else
            {
                g_context_root = g_context->GetRootElement();
                g_rml_context_ready.store(true, std::memory_order_release);

                float window_scale = SDL_GetWindowDisplayScale(window);
                if (window_scale > 0.0f)
                    g_context->SetDensityIndependentPixelRatio(window_scale);

                AttachRegisteredRmlEventListeners();

                std::string startup_document_name;
                AutoLoadFontsFromFonts();
                AutoLoadDocumentsFromUI(startup_document_name);

                bool startup_ready = false;
                if (!startup_document_name.empty())
                {
                    startup_ready = SwitchToLoadedDocument(
                        startup_document_name, false);
                }

                if (!startup_ready)
                    startup_ready = ShowBlackFallback();

                if (!startup_ready)
                {
                    g_startup_health_check_active = false;
                    SDL_LogError(
                        SDL_LOG_CATEGORY_APPLICATION,
                        "Ultron startup failure: unable to show any screen or the black fallback.");
                    exit_code = 9;
                }

                if (exit_code != 0)
                {
                    StopAcceptingUITasks();
                    CancelAllActiveTouches();

                    g_overlay_stack.clear();
                    g_documents.clear();
                    g_document_history.clear();
                    g_active_document = nullptr;
                    g_active_document_name.clear();

                    g_rml_context_ready.store(false, std::memory_order_release);
                    g_context_root = nullptr;
                    g_context = nullptr;

                    Rml::RemoveContext("main");
                    Rml::Shutdown();
                    g_rml_event_listeners.clear();
                }
                else
                {
                    g_context->Update();
                    g_startup_health_check_active = false;

                    bool debugger_initialized = false;
                    if (!g_startup_issues.empty())
                    {
                        debugger_initialized = Rml::Debugger::Initialise(g_context);
                        if (debugger_initialized)
                        {
                            for (const std::string& issue : g_startup_issues)
                            {
                                Rml::Log::Message(
                                    Rml::Log::LT_ERROR,
                                    "[Startup Check] %s", issue.c_str());
                            }

                            Rml::Debugger::SetVisible(true);
                            SDL_LogWarn(
                                SDL_LOG_CATEGORY_APPLICATION,
                                "Ultron: startup check found %zu issue(s); Visual Debugger auto-enabled.",
                                g_startup_issues.size());
                        }
                        else
                        {
                            SDL_LogWarn(
                                SDL_LOG_CATEGORY_APPLICATION,
                                "Ultron: startup check found %zu issue(s), but Visual Debugger failed to initialize.",
                                g_startup_issues.size());
                        }
                    }
                    else
                    {
                        SDL_LogInfo(
                            SDL_LOG_CATEGORY_APPLICATION,
                            "Ultron: startup check passed (0 issues); Visual Debugger off.");
                    }
                    g_startup_issues.clear();

                    g_accept_ui_tasks.store(true, std::memory_order_release);

                    SDL_Log("Ultron: automatic RML loader initialized.");
                    SDL_Log("Ultron: automatic TTF/OTF font loader initialized.");
                    SDL_Log("Ultron: shared RML event bridge initialized.");
                    SDL_Log("Ultron: universal SDL event dispatcher initialized.");
                    SDL_Log("Ultron: SDL3 text input initialized.");

                    Uint64 last_frame_ms = SDL_GetTicks();

                    while (g_running.load(std::memory_order_acquire))
                    {
                        if (g_paused.load(std::memory_order_acquire))
                        {
                            SDL_Event paused_event{};
                            if (SDL_WaitEvent(&paused_event))
                            {
                                HandleApplicationEvent(paused_event);
                                (void)DispatchRegisteredSDLEvent(paused_event);

                                if (paused_event.type == SDL_EVENT_QUIT)
                                {
                                    g_running.store(false, std::memory_order_release);
                                    break;
                                }

                                if (!g_running.load(std::memory_order_acquire))
                                    break;

                                if (!g_paused.load(std::memory_order_acquire))
                                    last_frame_ms = SDL_GetTicks();
                            }
                            else
                            {
                                SDL_Delay(16);
                            }
                            continue;
                        }

                        SDL_Event event{};
                        while (SDL_PollEvent(&event))
                        {
                            HandleApplicationEvent(event);
                            const bool event_consumed =
                                DispatchRegisteredSDLEvent(event);

                            if (event.type == SDL_EVENT_QUIT)
                            {
                                g_running.store(false, std::memory_order_release);
                                break;
                            }

                            if (!g_running.load(std::memory_order_acquire))
                                break;

                            if (!event_consumed &&
                                event.type == SDL_EVENT_KEY_DOWN &&
                                event.key.key == SDLK_AC_BACK &&
                                !event.key.repeat)
                            {
                                bool back_handled = false;
#if defined(__ANDROID__)
                                if (SDL_TextInputActive(window) ||
                                    SDL_ScreenKeyboardShown(window))
                                {
                                    if (Rml::Element* focused =
                                            g_context->GetFocusElement())
                                    {
                                        focused->Blur();
                                    }
                                    SDL_ClearComposition(window);
                                    SDL_StopTextInput(window);
                                    back_handled = true;
                                }
#endif
                                if (!back_handled && !g_overlay_stack.empty())
                                    back_handled = Ultron_HideOverlay(nullptr);

                                if (!back_handled && Ultron_GoBack())
                                    back_handled = true;

                                if (!back_handled && !SDL_MinimizeWindow(window))
                                    g_running.store(false, std::memory_order_release);
                                continue;
                            }

                            if (!event_consumed &&
                                event.type == SDL_EVENT_KEY_DOWN &&
                                event.key.key == SDLK_F8 &&
                                !event.key.repeat)
                            {
                                if (!debugger_initialized)
                                    debugger_initialized = Rml::Debugger::Initialise(g_context);

                                if (debugger_initialized)
                                {
                                    const bool make_visible =
                                        !Rml::Debugger::IsVisible();
                                    Rml::Debugger::SetVisible(make_visible);
                                    SDL_LogInfo(
                                        SDL_LOG_CATEGORY_APPLICATION,
                                        "Ultron: Visual Debugger %s.",
                                        make_visible ? "shown" : "hidden");
                                }
                                continue;
                            }

                            if (!event_consumed)
                                HandleInputEvent(window, event);
                        }

                        if (!g_running.load(std::memory_order_acquire))
                            break;

                        ProcessPendingUITasks();

#if defined(__ANDROID__)
                        StepSmoothBackspace(window);
#endif

                        if (g_paused.load(std::memory_order_acquire))
                            continue;

                        const Uint64 now_ms = SDL_GetTicks();
                        const Uint64 elapsed_ms =
                            now_ms >= last_frame_ms ? now_ms - last_frame_ms : 0;
                        last_frame_ms = now_ms;

                        const float delta_seconds = std::min(
                            static_cast<float>(elapsed_ms) * 0.001f, 0.05f);

                        DispatchFrameCallbacks(delta_seconds, now_ms);

                        int new_width = 0;
                        int new_height = 0;
                        if (SDL_GetWindowSizeInPixels(
                                window, &new_width, &new_height) &&
                            new_width > 0 && new_height > 0 &&
                            (new_width != width || new_height != height))
                        {
                            width = new_width;
                            height = new_height;
                            g_context->SetDimensions(Rml::Vector2i(width, height));
                            render_interface.SetViewport(width, height);
                        }

                        const float new_scale = SDL_GetWindowDisplayScale(window);
                        if (new_scale > 0.0f && new_scale != window_scale)
                        {
                            window_scale = new_scale;
                            g_context->SetDensityIndependentPixelRatio(window_scale);
                        }

                        glDisable(GL_SCISSOR_TEST);
                        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                        glClear(GL_COLOR_BUFFER_BIT);

                        g_context->Update();
                        render_interface.BeginFrame();
                        g_context->Render();
                        render_interface.EndFrame();
                        SDL_GL_SwapWindow(window);
                    }

                    g_running.store(false, std::memory_order_release);
                    StopAcceptingUITasks();
                    CancelAllActiveTouches();

                    if (g_context != nullptr)
                    {
                        if (Rml::Element* focused = g_context->GetFocusElement())
                            focused->Blur();
                        g_context->ProcessMouseLeave();
                    }

                    g_overlay_stack.clear();
                    g_documents.clear();
                    g_document_history.clear();
                    g_active_document = nullptr;
                    g_active_document_name.clear();

                    g_rml_context_ready.store(false, std::memory_order_release);
                    g_context_root = nullptr;
                    g_context = nullptr;

                    Rml::RemoveContext("main");
                    Rml::Shutdown();
                    g_rml_event_listeners.clear();
                }
            }
        }
    }

#if defined(__ANDROID__)
    SDL_SetEventFilter(nullptr, nullptr);
#endif

    g_window = nullptr;

    RmlGL3::Shutdown();
    SDL_GL_DestroyContext(gl_context);
    SDL_DestroyWindow(window);

    g_sdl_initialized.store(false, std::memory_order_release);
    SDL_Quit();
    g_ui_thread_id = std::thread::id{};

    SDL_Log("Ultron shutdown cleanly.");
    return exit_code;
}
