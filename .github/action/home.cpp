#include "ultron_api.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/ElementUtilities.h>
#include <RmlUi/Core/Elements/ElementFormControlTextArea.h>
#include <RmlUi/Core/Log.h>

#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include <jni.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

// -----------------------------------------------------------------------------
// Cross-module bridge exported for panel.cpp & selection.cpp
// (no changes needed in ultron_api.h or main.cpp)
// -----------------------------------------------------------------------------

using UltronChatHistorySyncCallback = void (*)(const char* const* messages, size_t count);
using UltronChatNewSessionCallback = void (*)();

namespace
{

constexpr char kModuleName[] = "ObsidianWingChat";
constexpr char kBarId[] = "input-bar";
constexpr char kWingHitId[] = "wing-hit";
constexpr char kScrollId[] = "input-scroll";
constexpr char kInputId[] = "message-input";
constexpr char kSendButtonId[] = "send-button";
constexpr char kChatId[] = "chat-area";

constexpr float kControlUnits = 14.22f;
constexpr float kBarBottomUnits = 7.35f;
constexpr float kChatGapUnits = 4.17f;
constexpr float kFirstLeft = 18.63f;
constexpr float kFirstRight = 12.99f;
constexpr float kMultilineLeft = 4.17f;
constexpr float kMultilineRight = 2.45f;
constexpr float kExtraGap = 1.5f;
constexpr float kGeometryEpsilon = 0.5f;

// Breathing gap between soft keyboard and #input-bar.
constexpr float kKeyboardBreathingGapDp = 10.0f;
constexpr float kImeEaseSnappiness = 22.0f;

// Long-press to edit threshold (600–700ms range).
constexpr Uint64 kLongPressDurationMs = 650;

// Sent bubble auto-collapse (>8 lines) & double-tap toggle thresholds.
constexpr int kBubbleCollapseLineLimit = 8;
constexpr Uint64 kDoubleTapMaxIntervalMs = 340;
constexpr float kDoubleTapMaxDistanceDp = 36.0f;

// Bottom-edge overscroll navigation (pull up past bottom -> New Chat).
constexpr float kOverscrollBottomSlopDp = 6.0f;
constexpr float kOverscrollTriggerDp = 92.0f;
constexpr float kOverscrollMaxShiftDp = 52.0f;
constexpr float kOverscrollVerticalRatio = 1.25f;
constexpr float kOverscrollSpringSnappiness = 22.0f;

// Gemini-style smooth scroll physics constants.
constexpr size_t kVelocitySampleCapacity = 8;
constexpr Uint64 kVelocityWindowMs = 100;
constexpr Uint64 kFlingStationaryCutoffMs = 65;
constexpr float kMomentumFriction = 3.2f;
constexpr float kAutoScrollSnappiness = 20.0f;

UltronChatHistorySyncCallback g_history_sync_callback = nullptr;
UltronChatNewSessionCallback g_new_session_callback = nullptr;

enum class TouchTarget
{
    None,
    InputScroll,
    InputGuard,
    ChatArea,
    SendButton,
    WingHit
};

enum class ScrollAnimMode
{
    None,
    Momentum,
    EaseToTarget
};

struct TouchSample
{
    Uint64 time_ms = 0;
    float y = 0.0f;
};


/* ---------------------------------------------------------
   ANDROID LIVE SYSTEM & IME INSETS (ADJUST_NOTHING)

   Reads exact status bar / cutout top inset (ignoring immersive
   visibility so it is accurate from frame 1 on startup) and live
   soft keyboard bottom inset so #chat-area stays pinned below
   the status bar and #input-bar floats cleanly above the keyboard.
--------------------------------------------------------- */

#if defined(__ANDROID__)

struct AndroidInsets
{
    int top = 0;
    int ime_bottom = 0;
    int decor_height = 0;
    bool valid = false;
};

struct AndroidInsetsJNI
{
    bool initialized = false;
    bool available = false;
    int sdk_version = 0;

    jmethodID activity_get_window = nullptr;
    jmethodID window_get_decor_view = nullptr;
    jmethodID view_get_height = nullptr;
    jmethodID view_get_root_insets = nullptr;
    jmethodID view_get_visible_frame = nullptr;

    // API 30+ WindowInsets.Type & Insets
    bool has_api30 = false;
    jint ime_mask = 0;
    jint top_mask = 0;
    jmethodID window_insets_get_insets = nullptr;
    jmethodID window_insets_get_insets_ignoring_vis = nullptr;
    jfieldID insets_top = nullptr;
    jfieldID insets_bottom = nullptr;

    // API 26–29 fallback Rect
    jclass rect_class = nullptr;
    jmethodID rect_ctor = nullptr;
    jfieldID rect_top = nullptr;
    jfieldID rect_bottom = nullptr;
};

AndroidInsetsJNI& GetInsetsJNI()
{
    static AndroidInsetsJNI jni;
    return jni;
}

void ClearJniException(JNIEnv* env)
{
    if (env && env->ExceptionCheck())
    {
        env->ExceptionClear();
    }
}

bool InitAndroidInsetsJNI(JNIEnv* env, jobject activity)
{
    AndroidInsetsJNI& jni = GetInsetsJNI();

    if (jni.initialized)
        return jni.available;

    jni.initialized = true;
    jni.sdk_version = SDL_GetAndroidSDKVersion();

    if (!env || !activity)
        return false;

    jclass activity_cls = env->GetObjectClass(activity);
    jclass window_cls = env->FindClass("android/view/Window");
    jclass view_cls = env->FindClass("android/view/View");
    ClearJniException(env);

    if (!activity_cls || !window_cls || !view_cls)
        return false;

    jni.activity_get_window = env->GetMethodID(
        activity_cls, "getWindow", "()Landroid/view/Window;");
    jni.window_get_decor_view = env->GetMethodID(
        window_cls, "getDecorView", "()Landroid/view/View;");
    jni.view_get_height = env->GetMethodID(
        view_cls, "getHeight", "()I");
    jni.view_get_root_insets = env->GetMethodID(
        view_cls, "getRootWindowInsets", "()Landroid/view/WindowInsets;");
    jni.view_get_visible_frame = env->GetMethodID(
        view_cls, "getWindowVisibleDisplayFrame", "(Landroid/graphics/Rect;)V");
    ClearJniException(env);

    if (!jni.activity_get_window ||
        !jni.window_get_decor_view ||
        !jni.view_get_height)
    {
        return false;
    }

    if (jni.sdk_version >= 30 && jni.view_get_root_insets != nullptr)
    {
        jclass wi_cls = env->FindClass("android/view/WindowInsets");
        jclass type_cls = env->FindClass("android/view/WindowInsets$Type");
        jclass insets_cls = env->FindClass("android/graphics/Insets");
        ClearJniException(env);

        if (wi_cls && type_cls && insets_cls)
        {
            jmethodID m_ime = env->GetStaticMethodID(type_cls, "ime", "()I");
            jmethodID m_status = env->GetStaticMethodID(type_cls, "statusBars", "()I");
            jmethodID m_cutout = env->GetStaticMethodID(type_cls, "displayCutout", "()I");
            jmethodID m_get_insets = env->GetMethodID(
                wi_cls, "getInsets", "(I)Landroid/graphics/Insets;");
            jmethodID m_get_insets_ignoring_vis = env->GetMethodID(
                wi_cls, "getInsetsIgnoringVisibility", "(I)Landroid/graphics/Insets;");
            jfieldID f_top = env->GetFieldID(insets_cls, "top", "I");
            jfieldID f_bottom = env->GetFieldID(insets_cls, "bottom", "I");
            ClearJniException(env);

            if (m_ime && m_status && m_cutout && m_get_insets && f_top && f_bottom)
            {
                const jint ime_bit = env->CallStaticIntMethod(type_cls, m_ime);
                const jint status_bit = env->CallStaticIntMethod(type_cls, m_status);
                const jint cutout_bit = env->CallStaticIntMethod(type_cls, m_cutout);
                ClearJniException(env);

                jni.ime_mask = ime_bit;
                jni.top_mask = status_bit | cutout_bit;
                jni.window_insets_get_insets = m_get_insets;
                jni.window_insets_get_insets_ignoring_vis = m_get_insets_ignoring_vis;
                jni.insets_top = f_top;
                jni.insets_bottom = f_bottom;
                jni.has_api30 = true;
            }
        }
    }

    if (!jni.has_api30 && jni.view_get_visible_frame != nullptr)
    {
        jclass rect_local = env->FindClass("android/graphics/Rect");
        ClearJniException(env);

        if (rect_local)
        {
            jni.rect_ctor = env->GetMethodID(rect_local, "<init>", "()V");
            jni.rect_top = env->GetFieldID(rect_local, "top", "I");
            jni.rect_bottom = env->GetFieldID(rect_local, "bottom", "I");
            ClearJniException(env);

            if (jni.rect_ctor && jni.rect_top && jni.rect_bottom)
            {
                jni.rect_class = static_cast<jclass>(env->NewGlobalRef(rect_local));
            }
        }
    }

    jni.available = jni.has_api30 || (jni.rect_class != nullptr);
    return jni.available;
}

AndroidInsets QueryAndroidInsets()
{
    AndroidInsets result{};

    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());

    if (!env)
        return result;

    if (env->PushLocalFrame(32) < 0)
    {
        ClearJniException(env);
        return result;
    }

    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());

    if (activity && InitAndroidInsetsJNI(env, activity))
    {
        const AndroidInsetsJNI& jni = GetInsetsJNI();

        jobject window = env->CallObjectMethod(activity, jni.activity_get_window);
        ClearJniException(env);

        if (window)
        {
            jobject decor = env->CallObjectMethod(window, jni.window_get_decor_view);
            ClearJniException(env);

            if (decor)
            {
                result.decor_height = static_cast<int>(
                    env->CallIntMethod(decor, jni.view_get_height));
                ClearJniException(env);

                if (jni.has_api30)
                {
                    jobject root_insets =
                        env->CallObjectMethod(decor, jni.view_get_root_insets);
                    ClearJniException(env);

                    if (root_insets)
                    {
                        jmethodID top_method =
                            jni.window_insets_get_insets_ignoring_vis != nullptr
                            ? jni.window_insets_get_insets_ignoring_vis
                            : jni.window_insets_get_insets;

                        jobject top_insets = env->CallObjectMethod(
                            root_insets,
                            top_method,
                            jni.top_mask);
                        ClearJniException(env);

                        if (top_insets)
                        {
                            result.top = std::max(
                                0,
                                static_cast<int>(
                                    env->GetIntField(top_insets, jni.insets_top)));
                        }

                        jobject ime_insets = env->CallObjectMethod(
                            root_insets,
                            jni.window_insets_get_insets,
                            jni.ime_mask);
                        ClearJniException(env);

                        if (ime_insets)
                        {
                            result.ime_bottom = std::max(
                                0,
                                static_cast<int>(
                                    env->GetIntField(ime_insets, jni.insets_bottom)));
                        }

                        result.valid = true;
                    }
                }
                else if (jni.rect_class != nullptr)
                {
                    jobject rect = env->NewObject(jni.rect_class, jni.rect_ctor);
                    ClearJniException(env);

                    if (rect)
                    {
                        env->CallVoidMethod(decor, jni.view_get_visible_frame, rect);
                        ClearJniException(env);

                        const int r_top = static_cast<int>(
                            env->GetIntField(rect, jni.rect_top));
                        const int r_bottom = static_cast<int>(
                            env->GetIntField(rect, jni.rect_bottom));

                        result.top = std::max(0, r_top);

                        const int bottom_diff = result.decor_height - r_bottom;
                        result.ime_bottom =
                            (result.decor_height > 0 &&
                             bottom_diff > result.decor_height / 6)
                            ? bottom_diff
                            : 0;

                        result.valid = true;
                    }
                }
            }
        }
    }

    env->PopLocalFrame(nullptr);
    return result;
}

#endif


/* ---------------------------------------------------------
   INPUT & CHAT STATE
--------------------------------------------------------- */

struct InputState
{
    Rml::ElementDocument* document = nullptr;

    Rml::Element* bar = nullptr;
    Rml::Element* wing_hit = nullptr;
    Rml::Element* scroll = nullptr;
    Rml::Element* send_button = nullptr;
    Rml::Element* chat = nullptr;

    Rml::ElementFormControlTextArea* input = nullptr;

    bool word_break_configured = false;
    bool chat_area_configured = false;
    bool first_line_shifted = false;
    bool updating = false;
    bool app_in_background = false;

    int last_line_count = 0;
    int last_max_rows = 1;

    float last_control_height = 0.0f;
    float last_panel_width = 0.0f;
    float last_chat_width = 0.0f;

    float last_scroll_height = -1.0f;
    float last_textarea_height = -1.0f;
    float last_bar_height = -1.0f;

    // Viewport-anchored layout cache (keeps #chat-area top fixed).
    float last_bar_bottom = -1.0f;
    float last_chat_top = -1.0f;
    float last_chat_bottom = -1.0f;
    float last_chat_height = -1.0f;

    // Live Android inset & smooth IME glide state.
    float status_bar_top = 0.0f;
    float target_ime_bottom = 0.0f;
    float display_ime_bottom = 0.0f;
    Uint64 insets_last_ms = 0;
    bool insets_monitor_posted = false;

    // Isolated mobile touch state for #input-scroll, #chat-area,
    // #send-button, #wing-hit, and non-dismissing guard areas.
    TouchTarget touch_target = TouchTarget::None;
    bool touch_active = false;
    bool is_scrolling = false;
    bool touch_moved = false;
    bool caught_momentum = false;
    SDL_TouchID touch_id = 0;
    SDL_FingerID finger_id = 0;
    float touch_start_x = 0.0f;
    float touch_start_y = 0.0f;
    float touch_start_scroll_top = 0.0f;
    Uint64 last_motion_ms = 0;

    std::array<TouchSample, kVelocitySampleCapacity> velocity_samples{};
    size_t velocity_sample_count = 0;

    // Bottom-edge overscroll navigation state (pull up past bottom -> New Chat).
    bool overscroll_armed = false;
    bool overscroll_active = false;
    float overscroll_start_y = 0.0f;
    float overscroll_pull_px = 0.0f;
    float overscroll_visual_px = 0.0f;
    bool overscroll_rebounding = false;
    Uint64 overscroll_last_ms = 0;
    bool overscroll_anim_posted = false;

    // Double-tap tracker for expanding/collapsing >8-line bubbles.
    Rml::Element* last_tap_bubble = nullptr;
    Uint64 last_tap_ms = 0;
    float last_tap_x = 0.0f;
    float last_tap_y = 0.0f;

    // Long-press detection state for chat bubbles (active only when expanded).
    bool long_press_pending = false;
    bool long_press_triggered = false;
    bool long_press_posted = false;
    Uint64 long_press_start_ms = 0;
    Rml::Element* long_press_bubble = nullptr;

    // Active edit session backup (restored if user clears input bar).
    bool edit_active = false;
    bool entering_edit = false;
    float edit_saved_scroll_top = 0.0f;
    std::vector<Rml::String> edit_backup_texts;

    // VSync-locked smooth momentum & ease-to-bottom animation state.
    ScrollAnimMode anim_mode = ScrollAnimMode::None;
    TouchTarget anim_target = TouchTarget::None;
    bool anim_goal_is_bottom = false;
    float anim_scroll_pos = 0.0f;
    float anim_velocity = 0.0f;
    float anim_goal_scroll = 0.0f;
    Uint64 anim_last_ms = 0;
    bool anim_posted = false;

    Rml::String last_value;
};


InputState& State()
{
    static InputState state;
    return state;
}


bool IsBarExpanded(const InputState& state)
{
    return state.bar != nullptr &&
           state.bar->IsClassSet("expanded");
}


void StopScrollAnimation(InputState& state)
{
    state.anim_mode = ScrollAnimMode::None;
    state.anim_target = TouchTarget::None;
    state.anim_goal_is_bottom = false;
    state.anim_velocity = 0.0f;
}


void CancelPendingLongPress(InputState& state)
{
    state.long_press_pending = false;
    state.long_press_start_ms = 0;
    state.long_press_bubble = nullptr;
}


void ResetLastBubbleTap(InputState& state)
{
    state.last_tap_bubble = nullptr;
    state.last_tap_ms = 0;
    state.last_tap_x = 0.0f;
    state.last_tap_y = 0.0f;
}


void ResetTouchScroll(InputState& state)
{
    CancelPendingLongPress(state);
    state.long_press_triggered = false;

    state.touch_target = TouchTarget::None;
    state.touch_active = false;
    state.is_scrolling = false;
    state.touch_moved = false;
    state.caught_momentum = false;
    state.touch_id = 0;
    state.finger_id = 0;
    state.touch_start_x = 0.0f;
    state.touch_start_y = 0.0f;
    state.touch_start_scroll_top = 0.0f;
    state.last_motion_ms = 0;
    state.velocity_sample_count = 0;

    state.overscroll_armed = false;
    state.overscroll_active = false;
    state.overscroll_start_y = 0.0f;
    state.overscroll_pull_px = 0.0f;
}


void PushVelocitySample(
    InputState& state,
    Uint64 time_ms,
    float y)
{
    if (state.velocity_sample_count < kVelocitySampleCapacity)
    {
        state.velocity_samples[state.velocity_sample_count++] =
            TouchSample{time_ms, y};
        return;
    }

    for (size_t i = 1; i < kVelocitySampleCapacity; ++i)
    {
        state.velocity_samples[i - 1] = state.velocity_samples[i];
    }

    state.velocity_samples[kVelocitySampleCapacity - 1] =
        TouchSample{time_ms, y};
}


bool IsInsideElement(
    Rml::Element* element,
    const char* target_id)
{
    while (element != nullptr)
    {
        if (element->GetId() == target_id)
            return true;

        element = element->GetParentNode();
    }

    return false;
}


bool IsInsideInput(Rml::Element* element)
{
    return IsInsideElement(element, kInputId) ||
           IsInsideElement(element, kScrollId);
}


bool HasDataActionAtPoint(
    Rml::Element* root,
    float x,
    float y,
    bool ancestor_has_action = false)
{
    if (!root || !root->IsVisible())
        return false;

    const bool has_action =
        ancestor_has_action || root->HasAttribute("data-action");

    const Rml::Vector2f point{x, y};

    if (has_action && root->IsPointWithinElement(point))
        return true;

    const int child_count = root->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        if (HasDataActionAtPoint(root->GetChild(i), x, y, has_action))
            return true;
    }

    return false;
}


void ClearTextSelection(InputState& state)
{
    if (!state.input)
        return;

    int sel_start = 0;
    int sel_end = 0;
    state.input->GetSelection(&sel_start, &sel_end, nullptr);

    if (sel_start != sel_end)
    {
        state.input->SetSelectionRange(sel_end, sel_end);
    }
}


void DismissKeyboard(InputState& state)
{
    if (state.input)
    {
        state.input->Blur();
    }

    if (SDL_Window* window = SDL_GetKeyboardFocus())
    {
        SDL_ClearComposition(window);

        if (SDL_TextInputActive(window))
        {
            SDL_StopTextInput(window);
        }
    }
}


/* ---------------------------------------------------------
   FORWARD DECLARATIONS
--------------------------------------------------------- */

void ConfigureChatArea(InputState& state);
void SyncViewportAndChatLayout(InputState& state, bool from_ime_step = false);
void EnsureInsetsMonitor(InputState& state);
void StartSmoothScrollToBottom(InputState& state);
void StartSmoothScrollToPosition(InputState& state, float goal_scroll);
int CountWrappedLines(Rml::ElementText* text_element, float available_width, float cursor_width);
void UpdateInput(InputState& state);
void SendCurrentMessage(InputState& state);
void ToggleBarExpanded(InputState& state);
void ResetOverscrollImmediate(InputState& state);
void RelayoutAllChatBubbles(InputState& state);
void HideNativeScrollbars(Rml::Element* container);
Rml::Element* AppendChatBubble(InputState& state, const Rml::String& message);


void SyncInitialAndroidTopInset(InputState& state)
{
#if defined(__ANDROID__)
    if (state.status_bar_top > kGeometryEpsilon || !state.document)
        return;

    Rml::Context* context = state.document->GetContext();
    if (!context)
        return;

    const float viewport_height =
        static_cast<float>(context->GetDimensions().y);
    if (viewport_height <= kGeometryEpsilon)
        return;

    const AndroidInsets insets = QueryAndroidInsets();
    if (insets.valid && insets.top > 0)
    {
        const float scale_y =
            insets.decor_height > 0
            ? (viewport_height / static_cast<float>(insets.decor_height))
            : 1.0f;

        const float scaled_top =
            static_cast<float>(insets.top) * scale_y;
        if (scaled_top > kGeometryEpsilon)
        {
            state.status_bar_top = scaled_top;
        }
    }
#else
    (void)state;
#endif
}


/* ---------------------------------------------------------
   ELEMENT BINDING (guards against non-home documents)
--------------------------------------------------------- */

bool BindElements(Rml::Element* source)
{
    if (!source)
        return false;

    Rml::ElementDocument* document =
        source->GetOwnerDocument();

    if (!document)
        return false;

    Rml::Element* bar = document->GetElementById(kBarId);
    Rml::Element* wing_hit = document->GetElementById(kWingHitId);
    Rml::Element* scroll = document->GetElementById(kScrollId);
    Rml::Element* send_button = document->GetElementById(kSendButtonId);
    Rml::Element* chat = document->GetElementById(kChatId);
    Rml::Element* input = document->GetElementById(kInputId);

    if (!bar || !wing_hit || !scroll || !send_button || !chat ||
        !input || input->GetTagName() != "textarea")
    {
        return false;
    }

    InputState& state = State();

    if (state.document != document)
    {
        state = InputState{};
        state.document = document;
    }

    state.bar = bar;
    state.wing_hit = wing_hit;
    state.scroll = scroll;
    state.send_button = send_button;
    state.chat = chat;
    state.input = static_cast<Rml::ElementFormControlTextArea*>(input);

    SyncInitialAndroidTopInset(state);
    ConfigureChatArea(state);
    SyncViewportAndChatLayout(state, false);
    EnsureInsetsMonitor(state);
    return true;
}


/* ---------------------------------------------------------
   INTERNAL TEXT ELEMENT & BUBBLE CONTENT HELPERS
--------------------------------------------------------- */

Rml::ElementText* GetTextElement(
    Rml::Element* element)
{
    if (!element || element->GetNumChildren(true) < 1)
        return nullptr;

    Rml::Element* child = element->GetChild(0);

    if (!child || child->GetTagName() != "#text")
        return nullptr;

    return static_cast<Rml::ElementText*>(child);
}


Rml::Element* GetBubbleContentElement(Rml::Element* bubble)
{
    if (!bubble)
        return nullptr;

    const int child_count = bubble->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = bubble->GetChild(i);

        if (child && child->IsClassSet("chat-message-content"))
            return child;
    }

    return bubble;
}


Rml::String GetBubbleText(Rml::Element* bubble)
{
    Rml::Element* content = GetBubbleContentElement(bubble);

    if (!content)
        return {};

    Rml::String result;
    const int child_count = content->GetNumChildren(true);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = content->GetChild(i);

        if (child && child->GetTagName() == "#text")
        {
            result += static_cast<Rml::ElementText*>(child)->GetText();
        }
    }

    return result;
}


Rml::Element* FindChatBubbleAncestor(Rml::Element* element)
{
    while (element != nullptr)
    {
        if (element->IsClassSet("chat-message"))
            return element;

        element = element->GetParentNode();
    }

    return nullptr;
}


bool HasChatMessages(const InputState& state)
{
    if (!state.chat)
        return false;

    const int child_count = state.chat->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (child &&
            (child->IsClassSet("chat-message") ||
             child->IsClassSet("ai-message")))
        {
            return true;
        }
    }

    return false;
}


void ClearAllChatBubbles(InputState& state)
{
    if (!state.chat)
        return;

    std::vector<Rml::Element*> to_remove;
    const int child_count = state.chat->GetNumChildren(false);
    to_remove.reserve(static_cast<size_t>(std::max(child_count, 0)));

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (child &&
            (child->IsClassSet("chat-message") ||
             child->IsClassSet("ai-message")))
        {
            to_remove.push_back(child);
        }
    }

    for (Rml::Element* child : to_remove)
    {
        state.chat->RemoveChild(child);
    }
}


void NotifyHistoryChanged(const InputState& state)
{
    if (!g_history_sync_callback || !state.chat)
        return;

    std::vector<Rml::String> messages;
    const int child_count = state.chat->GetNumChildren(false);
    messages.reserve(static_cast<size_t>(std::max(child_count, 0)));

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (child && child->IsClassSet("chat-message"))
        {
            messages.push_back(GetBubbleText(child));
        }
    }

    std::vector<const char*> ptrs;
    ptrs.reserve(messages.size());

    for (const Rml::String& msg : messages)
    {
        ptrs.push_back(msg.c_str());
    }

    g_history_sync_callback(
        ptrs.empty() ? nullptr : ptrs.data(),
        ptrs.size());
}


/* ---------------------------------------------------------
   CHAT AREA CONFIGURATION

   Locks #chat-area width to 88% (matching left: 6%; right: 6%)
   and hides RmlUi's default desktop scrollbars so bubbles
   always have full horizontal width.
--------------------------------------------------------- */

void HideNativeScrollbars(Rml::Element* container)
{
    if (!container)
        return;

    const int total_children = container->GetNumChildren(true);

    for (int i = 0; i < total_children; ++i)
    {
        Rml::Element* child = container->GetChild(i);

        if (!child)
            continue;

        const Rml::String& tag = child->GetTagName();

        if (tag == "scrollbarvertical")
        {
            child->SetProperty("width", "0px");
            child->SetProperty("visibility", "hidden");
        }
        else if (tag == "scrollbarhorizontal")
        {
            child->SetProperty("height", "0px");
            child->SetProperty("visibility", "hidden");
        }
    }
}


void ConfigureChatArea(InputState& state)
{
    if (!state.chat)
        return;

    if (!state.chat_area_configured)
    {
        state.chat->SetProperty("width", "88%");
        state.chat->SetProperty("overflow-x", "hidden");
        state.chat_area_configured = true;
    }

    HideNativeScrollbars(state.chat);
}


/* ---------------------------------------------------------
   MULTILINE WORD BREAK
--------------------------------------------------------- */

void ConfigureMultilineWordBreak(InputState& state)
{
    if (state.word_break_configured || !state.input)
        return;

    if (!state.input->SetProperty(
            "word-break",
            "break-word"))
    {
        Rml::Log::Message(
            Rml::Log::LT_WARNING,
            "ObsidianWingChat: Failed to configure "
            "word-break: break-word.");
        return;
    }

    state.word_break_configured = true;
}


/* ---------------------------------------------------------
   TEXT STATE
--------------------------------------------------------- */

bool HasVisibleText(const Rml::String& value)
{
    return std::any_of(
        value.begin(),
        value.end(),
        [](unsigned char ch)
        {
            return std::isspace(ch) == 0;
        });
}


Rml::String TrimMessage(const Rml::String& value)
{
    size_t start = 0;

    while (start < value.size() &&
           std::isspace(static_cast<unsigned char>(value[start])) != 0)
    {
        ++start;
    }

    size_t end = value.size();

    while (end > start &&
           std::isspace(static_cast<unsigned char>(value[end - 1])) != 0)
    {
        --end;
    }

    return value.substr(start, end - start);
}


bool IsAppendOnly(
    const Rml::String& previous,
    const Rml::String& current)
{
    return current.size() >= previous.size() &&
           std::equal(
               previous.begin(),
               previous.end(),
               current.begin());
}


void SetClass(
    Rml::Element* element,
    const char* id,
    const char* class_name,
    bool enabled)
{
    if (element &&
        element->IsClassSet(class_name) != enabled)
    {
        Ultron_SetElementClass(
            id,
            class_name,
            enabled);
    }
}


Rml::String Pixels(float value)
{
    return std::to_string(
        std::max(value, 0.0f)) + "px";
}


float GetDpRatio(const InputState& state)
{
    if (state.document)
    {
        if (Rml::Context* context = state.document->GetContext())
        {
            return std::max(
                context->GetDensityIndependentPixelRatio(),
                1.0f);
        }
    }

    return 1.0f;
}


/* ---------------------------------------------------------
   BOTTOM-EDGE OVERSCROLL NAVIGATION (NEW CHAT)

   Pulling upward past the bottom of #chat-area lifts #chat-area
   with smooth rubber-band resistance and subtle fade once past
   the trigger threshold. Releasing past the threshold starts a
   fresh chat while keeping the previous chat saved in panel.cpp.
--------------------------------------------------------- */

void ApplyOverscrollVisual(
    InputState& state,
    float visual_px,
    bool ready_to_trigger)
{
    if (!state.chat)
        return;

    if (visual_px <= kGeometryEpsilon)
    {
        state.chat->RemoveProperty("transform");
        state.chat->RemoveProperty("opacity");
        state.overscroll_visual_px = 0.0f;
        return;
    }

    const float max_shift = std::max(
        1.0f,
        kOverscrollMaxShiftDp * GetDpRatio(state));

    const float progress = std::clamp(visual_px / max_shift, 0.0f, 1.0f);
    const float opacity =
        ready_to_trigger
        ? 0.62f
        : std::clamp(1.0f - progress * 0.24f, 0.76f, 1.0f);

    state.chat->SetProperty(
        "transform",
        "translateY(-" + Pixels(visual_px) + ")");
    state.chat->SetProperty(
        "opacity",
        std::to_string(opacity));

    state.overscroll_visual_px = visual_px;
}


void ResetOverscrollImmediate(InputState& state)
{
    state.overscroll_armed = false;
    state.overscroll_active = false;
    state.overscroll_start_y = 0.0f;
    state.overscroll_pull_px = 0.0f;
    state.overscroll_rebounding = false;
    state.overscroll_last_ms = 0;

    if (state.chat && state.overscroll_visual_px > 0.0f)
    {
        state.chat->RemoveProperty("transform");
        state.chat->RemoveProperty("opacity");
    }

    state.overscroll_visual_px = 0.0f;
}


void StepOverscrollReboundTask(void*);

void ScheduleOverscrollRebound(InputState& state)
{
    if (state.overscroll_anim_posted || !state.overscroll_rebounding)
        return;

    if (Ultron_PostToUI(&StepOverscrollReboundTask, nullptr))
    {
        state.overscroll_anim_posted = true;
    }
}


void StartOverscrollRebound(InputState& state)
{
    if (state.overscroll_visual_px <= kGeometryEpsilon)
    {
        ResetOverscrollImmediate(state);
        return;
    }

    state.overscroll_rebounding = true;
    state.overscroll_last_ms = SDL_GetTicks();
    ScheduleOverscrollRebound(state);
}


void StepOverscrollRebound(InputState& state)
{
    state.overscroll_anim_posted = false;

    if (!state.overscroll_rebounding ||
        !state.chat ||
        !state.document ||
        !state.document->IsVisible())
    {
        ResetOverscrollImmediate(state);
        return;
    }

    const Uint64 now = SDL_GetTicks();
    const Uint64 elapsed_ms =
        now >= state.overscroll_last_ms ? (now - state.overscroll_last_ms) : 0;

    if (elapsed_ms == 0)
    {
        ScheduleOverscrollRebound(state);
        return;
    }

    state.overscroll_last_ms = now;
    const float dt = std::min(
        static_cast<float>(elapsed_ms) * 0.001f,
        0.05f);

    const float decay = std::exp(-kOverscrollSpringSnappiness * dt);
    const float next_visual = state.overscroll_visual_px * decay;

    if (next_visual <= kGeometryEpsilon)
    {
        ResetOverscrollImmediate(state);
        return;
    }

    ApplyOverscrollVisual(state, next_visual, false);
    ScheduleOverscrollRebound(state);
}


void StepOverscrollReboundTask(void*)
{
    StepOverscrollRebound(State());
}


void StartNewChatSession(InputState& state)
{
    if (!state.document || !state.chat)
        return;

    ResetOverscrollImmediate(state);
    StopScrollAnimation(state);
    ResetLastBubbleTap(state);
    CancelPendingLongPress(state);

    if (state.edit_active)
    {
        state.edit_active = false;
        state.edit_backup_texts.clear();
    }

    ClearAllChatBubbles(state);
    state.chat->SetScrollTop(0.0f);

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    if (g_new_session_callback != nullptr)
    {
        g_new_session_callback();
    }
}


/* ---------------------------------------------------------
   VIEWPORT-ANCHORED LAYOUT (#chat-area + #input-bar)

   ChatGPT-style anchored chat behavior:
   - #chat-area's top stays locked below the status bar so
     messages that haven't reached #input-bar NEVER shift up.
   - As soon as messages reach #input-bar (from keyboard open
     or 1->4 line typing expansion), #chat-area auto-scrolls
     so the latest message never hides beneath #input-bar.
   - When the keyboard dismisses and #input-bar glides down,
     the bottom messages glide down smoothly WITH #input-bar.
--------------------------------------------------------- */

float GetMaxChatScroll(const InputState& state);

void SyncViewportAndChatLayout(
    InputState& state,
    bool from_ime_step)
{
    if (!state.document ||
        !state.bar ||
        !state.wing_hit ||
        !state.chat)
    {
        return;
    }

    Rml::Context* context = state.document->GetContext();

    if (!context)
        return;

    const float viewport_height =
        static_cast<float>(context->GetDimensions().y);

    if (viewport_height <= kGeometryEpsilon)
        return;

    const float control_height =
        state.wing_hit->GetOffsetHeight();

    if (control_height <= kGeometryEpsilon)
        return;

    const float dp_ratio = GetDpRatio(state);
    const float resting_bar_bottom =
        control_height * (kBarBottomUnits / kControlUnits);
    const float bar_to_chat_gap =
        control_height * (kChatGapUnits / kControlUnits);

    const bool ime_active = state.display_ime_bottom > kGeometryEpsilon;
    const float bar_bottom =
        ime_active
        ? std::max(
              resting_bar_bottom,
              state.display_ime_bottom + kKeyboardBreathingGapDp * dp_ratio)
        : resting_bar_bottom;

    const float bar_height =
        (state.first_line_shifted && state.last_bar_height > kGeometryEpsilon)
        ? state.last_bar_height
        : control_height;

    const float top_margin = control_height * (2.0f / kControlUnits);
    const float chat_top =
        state.status_bar_top > kGeometryEpsilon
        ? state.status_bar_top + top_margin
        : control_height * (11.0f / kControlUnits);

    const float chat_bottom =
        bar_bottom + bar_height + bar_to_chat_gap;

    const float chat_height = std::max(
        1.0f,
        viewport_height - chat_top - chat_bottom);

    if (std::fabs(bar_bottom - state.last_bar_bottom) > kGeometryEpsilon)
    {
        if (ime_active)
        {
            state.bar->SetProperty("bottom", Pixels(bar_bottom));
        }
        else
        {
            state.bar->RemoveProperty("bottom");
        }

        state.last_bar_bottom = bar_bottom;
    }

    const bool top_changed =
        std::fabs(chat_top - state.last_chat_top) > kGeometryEpsilon;
    const bool bottom_changed =
        std::fabs(chat_bottom - state.last_chat_bottom) > kGeometryEpsilon;
    const bool height_changed =
        std::fabs(chat_height - state.last_chat_height) > kGeometryEpsilon;

    if (!top_changed && !bottom_changed && !height_changed)
        return;

    // Measure scroll pinning BEFORE resizing #chat-area.
    const float prev_max_scroll = GetMaxChatScroll(state);
    const float prev_scroll_top = state.chat->GetScrollTop();
    const float bottom_pin_slop = 28.0f * dp_ratio;

    const bool user_touching_chat =
        state.touch_active &&
        state.touch_target == TouchTarget::ChatArea;

    const bool ease_to_bottom =
        state.anim_mode == ScrollAnimMode::EaseToTarget &&
        state.anim_target == TouchTarget::ChatArea &&
        state.anim_goal_is_bottom;

    const bool was_at_bottom =
        !user_touching_chat &&
        (ease_to_bottom ||
         prev_max_scroll <= kGeometryEpsilon ||
         (prev_max_scroll - prev_scroll_top) <= bottom_pin_slop);

    if (top_changed)
    {
        state.chat->SetProperty("top", Pixels(chat_top));
        state.last_chat_top = chat_top;
    }

    if (bottom_changed)
    {
        state.chat->SetProperty("bottom", Pixels(chat_bottom));
        state.last_chat_bottom = chat_bottom;
    }

    if (height_changed)
    {
        state.chat->SetProperty("height", Pixels(chat_height));
        state.last_chat_height = chat_height;
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    const float new_max_scroll = GetMaxChatScroll(state);

    if (was_at_bottom)
    {
        if (ease_to_bottom)
        {
            state.anim_goal_scroll = new_max_scroll;

            if (state.chat->GetScrollTop() > new_max_scroll + kGeometryEpsilon)
            {
                state.chat->SetScrollTop(new_max_scroll);
                state.anim_scroll_pos = new_max_scroll;
            }
        }
        else if (new_max_scroll > prev_max_scroll + kGeometryEpsilon)
        {
            // Input bar rose or expanded into the latest sent message.
            if (from_ime_step)
            {
                state.chat->SetScrollTop(new_max_scroll);

                if (state.anim_target == TouchTarget::ChatArea)
                {
                    state.anim_scroll_pos = new_max_scroll;
                }
            }
            else
            {
                StartSmoothScrollToBottom(state);
            }
        }
        else
        {
            // Input bar is gliding back down: bring bottom messages smoothly
            // down in exact lockstep with #input-bar.
            state.chat->SetScrollTop(new_max_scroll);

            if (state.anim_target == TouchTarget::ChatArea)
            {
                state.anim_scroll_pos = new_max_scroll;
            }
        }
    }
    else if (state.chat->GetScrollTop() > new_max_scroll + kGeometryEpsilon)
    {
        state.chat->SetScrollTop(new_max_scroll);

        if (state.anim_target == TouchTarget::ChatArea)
        {
            state.anim_scroll_pos = new_max_scroll;
        }
    }
}


void StepInsetsMonitorTask(void*);

void EnsureInsetsMonitor(InputState& state)
{
#if defined(__ANDROID__)
    if (state.insets_monitor_posted ||
        state.app_in_background ||
        !state.document)
    {
        return;
    }

    if (Ultron_PostToUI(&StepInsetsMonitorTask, nullptr))
    {
        state.insets_monitor_posted = true;
    }
#else
    (void)state;
#endif
}


#if defined(__ANDROID__)
void StepInsetsMonitor(InputState& state)
{
    state.insets_monitor_posted = false;

    if (state.app_in_background ||
        !state.document ||
        !state.document->IsVisible())
    {
        return;
    }

    Rml::Context* context = state.document->GetContext();

    if (!context)
        return;

    const float viewport_height =
        static_cast<float>(context->GetDimensions().y);

    const AndroidInsets insets = QueryAndroidInsets();

    if (insets.valid && viewport_height > kGeometryEpsilon)
    {
        const float scale_y =
            insets.decor_height > 0
            ? (viewport_height / static_cast<float>(insets.decor_height))
            : 1.0f;

        const float scaled_top =
            static_cast<float>(insets.top) * scale_y;
        const float scaled_ime =
            static_cast<float>(insets.ime_bottom) * scale_y;

        if (scaled_top > kGeometryEpsilon)
        {
            state.status_bar_top = scaled_top;
        }

        // Ignore IME height while an overlay (e.g. panel rename) owns the keyboard.
        state.target_ime_bottom =
            Ultron_IsOverlayActive(nullptr)
            ? 0.0f
            : std::max(0.0f, scaled_ime);
    }

    const Uint64 now = SDL_GetTicks();
    const Uint64 elapsed_ms =
        state.insets_last_ms != 0 && now >= state.insets_last_ms
        ? (now - state.insets_last_ms)
        : 16;
    state.insets_last_ms = now;

    const float diff = state.target_ime_bottom - state.display_ime_bottom;
    bool ime_moved = false;

    if (std::fabs(diff) <= kGeometryEpsilon)
    {
        if (state.display_ime_bottom != state.target_ime_bottom)
        {
            state.display_ime_bottom = state.target_ime_bottom;
            ime_moved = true;
        }
    }
    else
    {
        const float dt = std::min(
            static_cast<float>(elapsed_ms) * 0.001f,
            0.05f);
        const float alpha = 1.0f - std::exp(-kImeEaseSnappiness * dt);
        state.display_ime_bottom += diff * alpha;
        ime_moved = true;

        if (std::fabs(state.target_ime_bottom - state.display_ime_bottom) <= kGeometryEpsilon)
        {
            state.display_ime_bottom = state.target_ime_bottom;
        }
    }

    SyncViewportAndChatLayout(state, ime_moved);
    EnsureInsetsMonitor(state);
}
#endif


void StepInsetsMonitorTask(void*)
{
#if defined(__ANDROID__)
    StepInsetsMonitor(State());
#endif
}


/* ---------------------------------------------------------
   HORIZONTAL CHAT BUBBLE SIZING & 8-LINE COLLAPSE

   - Measures the message's natural horizontal width AND accounts
     for both padding + border frame so bubbles fit cleanly inside
     #chat-area right up to the right edge with zero clipping.
   - Any sent bubble exceeding 8 lines clips cleanly at 8 lines
     inside its inner .chat-message-content box (zero padding bleed)
     with no arrow; double-tap toggles full expand / 8-line collapse.
--------------------------------------------------------- */

float GetChatContentWidth(const InputState& state)
{
    if (!state.chat)
        return 0.0f;

    const float content_width =
        state.chat->GetBox().GetSize(Rml::BoxArea::Content).x;

    const float client_width =
        state.chat->GetClientWidth();

    float width = 0.0f;

    if (content_width > kGeometryEpsilon && client_width > kGeometryEpsilon)
    {
        width = std::min(content_width, client_width);
    }
    else if (content_width > kGeometryEpsilon)
    {
        width = content_width;
    }
    else if (client_width > kGeometryEpsilon)
    {
        width = client_width;
    }
    else if (state.document)
    {
        if (Rml::Context* context = state.document->GetContext())
        {
            width = static_cast<float>(context->GetDimensions().x) * 0.88f;
        }
    }

    return std::max(width, 0.0f);
}


void LayoutChatBubble(
    Rml::Element* bubble,
    float chat_content_width)
{
    if (!bubble || chat_content_width <= kGeometryEpsilon)
        return;

    Rml::Element* content_el = GetBubbleContentElement(bubble);
    Rml::ElementText* text_el = GetTextElement(content_el);

    if (!content_el || !text_el)
        return;

    const Rml::String& text = text_el->GetText();
    float widest_line = 0.0f;
    size_t line_start = 0;

    while (line_start <= text.size())
    {
        const size_t newline_pos = text.find('\n', line_start);
        const size_t line_end =
            newline_pos == Rml::String::npos
            ? text.size()
            : newline_pos;

        if (line_end > line_start)
        {
            const Rml::StringView segment(
                text,
                line_start,
                line_end - line_start);

            const float seg_width = static_cast<float>(
                Rml::ElementUtilities::GetStringWidth(
                    text_el,
                    segment));

            if (seg_width > widest_line)
                widest_line = seg_width;
        }

        if (newline_pos == Rml::String::npos)
            break;

        line_start = newline_pos + 1;
    }

    const float dp_ratio = std::max(
        Rml::ElementUtilities::GetDensityIndependentPixelRatio(text_el),
        1.0f);

    // Include BOTH horizontal padding and horizontal border thickness.
    const Rml::Box& box = bubble->GetBox();
    const float horizontal_frame =
        box.GetFrameSize(Rml::BoxArea::Padding).x +
        box.GetFrameSize(Rml::BoxArea::Border).x;

    const float max_outer_width = chat_content_width * 0.88f;
    const float max_content_width =
        std::max(1.0f, max_outer_width - horizontal_frame);

    const float line_height = std::max(
        content_el->GetLineHeight(),
        std::max(bubble->GetLineHeight(), 1.0f));
    const float min_content_width =
        std::min(max_content_width, line_height * 0.7f);

    const float safety_px = std::ceil(dp_ratio * 3.0f);
    const float target_content_width = std::ceil(std::clamp(
        widest_line + safety_px,
        min_content_width,
        max_content_width));

    const float bubble_outer_width =
        target_content_width + horizontal_frame;

    const float left_margin = std::floor(
        std::max(0.0f, chat_content_width - bubble_outer_width));

    bubble->SetProperty("box-sizing", "content-box");
    bubble->SetProperty("width", Pixels(target_content_width));
    bubble->SetProperty("max-width", Pixels(max_content_width));
    bubble->SetProperty("margin-left", Pixels(left_margin));
    bubble->SetProperty("margin-right", "0px");

    // Temporarily clear clip height so the following UpdateDocument()
    // resolves exact wrapped natural height for 8-line collapse checks.
    content_el->RemoveProperty("height");
    content_el->SetProperty("overflow", "visible");
}


bool ApplyBubbleCollapseVisual(Rml::Element* bubble)
{
    if (!bubble)
        return false;

    Rml::Element* content_el = GetBubbleContentElement(bubble);

    if (!content_el)
        return false;

    const bool collapsible = bubble->IsClassSet("collapsible");
    const bool expanded = bubble->IsClassSet("expanded-bubble");

    if (collapsible && !expanded)
    {
        const float line_height = std::max(
            content_el->GetLineHeight(),
            bubble->GetLineHeight());

        if (line_height > kGeometryEpsilon)
        {
            const float collapsed_height = std::ceil(
                static_cast<float>(kBubbleCollapseLineLimit) * line_height);

            content_el->SetProperty("overflow", "hidden");
            content_el->SetProperty("height", Pixels(collapsed_height));
            return true;
        }
    }

    content_el->RemoveProperty("height");
    content_el->SetProperty("overflow", "visible");
    return false;
}


bool SyncBubbleCollapse(Rml::Element* bubble)
{
    if (!bubble)
        return false;

    Rml::Element* content_el = GetBubbleContentElement(bubble);
    Rml::ElementText* text_el = GetTextElement(content_el);

    if (!content_el || !text_el)
        return false;

    const float line_height = std::max(
        content_el->GetLineHeight(),
        bubble->GetLineHeight());

    if (line_height <= kGeometryEpsilon)
        return false;

    const float natural_height = std::max(
        content_el->GetBox().GetSize(Rml::BoxArea::Content).y,
        content_el->GetScrollHeight());

    const float content_width =
        content_el->GetBox().GetSize(Rml::BoxArea::Content).x;

    const int counted_lines =
        content_width > kGeometryEpsilon
        ? CountWrappedLines(text_el, content_width, 0.0f)
        : 1;

    const bool exceeds_limit =
        (natural_height >
         (static_cast<float>(kBubbleCollapseLineLimit) + 0.35f) * line_height) ||
        (counted_lines > kBubbleCollapseLineLimit);

    bubble->SetClass("collapsible", exceeds_limit);

    if (!exceeds_limit)
    {
        bubble->SetClass("expanded-bubble", false);
    }

    return ApplyBubbleCollapseVisual(bubble);
}


void ToggleBubbleExpanded(
    InputState& state,
    Rml::Element* bubble)
{
    if (!state.document ||
        !state.chat ||
        !bubble ||
        !bubble->IsClassSet("collapsible"))
    {
        return;
    }

    const bool expand = !bubble->IsClassSet("expanded-bubble");
    bubble->SetClass("expanded-bubble", expand);
    ApplyBubbleCollapseVisual(bubble);

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    const float max_scroll = GetMaxChatScroll(state);
    const float current_scroll = state.chat->GetScrollTop();

    if (current_scroll > max_scroll + kGeometryEpsilon)
    {
        StopScrollAnimation(state);
        state.chat->SetScrollTop(max_scroll);
        return;
    }

    if (expand && max_scroll > kGeometryEpsilon)
    {
        const float chat_top =
            state.chat->GetAbsoluteOffset(Rml::BoxArea::Content).y;
        const float chat_vis_height = state.chat->GetClientHeight();
        const float chat_bottom = chat_top + chat_vis_height;

        const float bubble_top =
            bubble->GetAbsoluteOffset(Rml::BoxArea::Border).y;
        const float bubble_height =
            bubble->GetBox().GetSize(Rml::BoxArea::Border).y;
        const float bubble_bottom = bubble_top + bubble_height;

        if (bubble_bottom > chat_bottom + kGeometryEpsilon)
        {
            const float overflow_below = bubble_bottom - chat_bottom;
            const float room_above = std::max(0.0f, bubble_top - chat_top);
            const float scroll_delta = std::min(overflow_below, room_above);

            if (scroll_delta > kGeometryEpsilon)
            {
                StartSmoothScrollToPosition(
                    state,
                    current_scroll + scroll_delta);
            }
        }
    }
}


void RelayoutAllChatBubbles(InputState& state)
{
    if (!state.chat || !state.document)
        return;

    ConfigureChatArea(state);

    const float chat_width = GetChatContentWidth(state);

    if (chat_width <= kGeometryEpsilon)
        return;

    const int child_count = state.chat->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (child && child->IsClassSet("chat-message"))
        {
            LayoutChatBubble(child, chat_width);
        }
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    bool any_collapsed = false;

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (child && child->IsClassSet("chat-message"))
        {
            if (SyncBubbleCollapse(child))
            {
                any_collapsed = true;
            }
        }
    }

    if (any_collapsed)
    {
        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);
    }

    state.last_chat_width = chat_width;
}


Rml::Element* AppendChatBubble(
    InputState& state,
    const Rml::String& message)
{
    if (!state.document || !state.chat)
        return nullptr;

    Rml::ElementPtr bubble =
        state.document->CreateElement("div");

    if (!bubble)
        return nullptr;

    bubble->SetClass("chat-message", true);
    bubble->SetProperty("word-break", "break-word");

    Rml::ElementPtr content =
        state.document->CreateElement("div");

    if (content)
    {
        content->SetClass("chat-message-content", true);
        content->SetProperty("display", "block");
        content->SetProperty("width", "100%");
        content->SetProperty("margin", "0px");
        content->SetProperty("padding", "0px");
        content->SetProperty("word-break", "break-word");

        if (Rml::ElementPtr text_node =
                state.document->CreateTextNode(message))
        {
            content->AppendChild(std::move(text_node));
        }

        bubble->AppendChild(std::move(content));
    }
    else if (Rml::ElementPtr text_node =
                 state.document->CreateTextNode(message))
    {
        bubble->AppendChild(std::move(text_node));
    }

    return state.chat->AppendChild(std::move(bubble));
}


Rml::Element* AppendAiResponseBlock(
    InputState& state,
    const Rml::String& message)
{
    if (!state.document || !state.chat)
        return nullptr;

    // ChatGPT-style clean full-width text block (no bubble or border).
    Rml::ElementPtr block =
        state.document->CreateElement("div");

    if (!block)
        return nullptr;

    block->SetClass("ai-message", true);
    block->SetProperty("word-break", "break-word");

    if (Rml::ElementPtr text_node =
            state.document->CreateTextNode(message))
    {
        block->AppendChild(std::move(text_node));
    }

    return state.chat->AppendChild(std::move(block));
}


Rml::Element* FindChatBubbleAtPoint(
    const InputState& state,
    float x,
    float y)
{
    if (!state.chat)
        return nullptr;

    const Rml::Vector2f point{x, y};
    const int child_count = state.chat->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (child &&
            child->IsClassSet("chat-message") &&
            child->IsPointWithinElement(point))
        {
            return child;
        }
    }

    return nullptr;
}


/* ---------------------------------------------------------
   FIRST-LINE SHIFT DETECTION
--------------------------------------------------------- */

bool IsFirstLineReadyToShift(
    Rml::ElementText* text_element,
    float available_width,
    float cursor_width)
{
    if (!text_element || available_width <= 0.0f)
        return false;

    const Rml::String& text =
        text_element->GetText();

    if (text.empty())
        return false;

    if (text.find('\n') != Rml::String::npos)
        return true;

    const Rml::StringView first_line(
        text,
        0,
        text.size());

    const float occupied_width =
        static_cast<float>(
            Rml::ElementUtilities::GetStringWidth(
                text_element,
                first_line));

    return occupied_width + cursor_width >= available_width;
}


/* ---------------------------------------------------------
   NATIVE WRAP DETECTION (single-line layout)
--------------------------------------------------------- */

bool HasNativeWrapped(InputState& state)
{
    const float line_height =
        state.input->GetLineHeight();

    if (line_height <= 0.0f)
        return false;

    const float client_height =
        state.input->GetClientHeight();

    if (client_height < line_height * 0.9f)
        return false;

    return state.input->GetScrollHeight() -
               client_height >=
           line_height * 0.75f;
}


/* ---------------------------------------------------------
   RMLUI-NATIVE LINE COUNT
--------------------------------------------------------- */

int CountWrappedLines(
    Rml::ElementText* text_element,
    float available_width,
    float cursor_width)
{
    if (!text_element)
        return 1;

    const Rml::String& text =
        text_element->GetText();

    if (text.empty())
        return 1;

    const float maximum_line_width =
        available_width - cursor_width;

    if (maximum_line_width <= 0.0f)
        return 1;

    int line_begin = 0;
    int line_count = 0;

    bool last_line = false;
    bool counted_trailing_empty = false;

    do
    {
        Rml::String line_content;

        int line_size = 0;
        float line_width = 0.0f;

        last_line = text_element->GenerateLine(
            line_content,
            line_size,
            line_width,
            line_begin,
            maximum_line_width,
            0.0f,
            false,
            false,
            false);

        int editable_length =
            static_cast<int>(line_content.size());

        if (!line_content.empty() &&
            line_content.back() == '\n')
        {
            --editable_length;
        }

        const size_t space_begin = std::min(
            text.size(),
            static_cast<size_t>(
                line_begin + std::max(editable_length, 0)));

        const size_t found =
            text.find_first_not_of(' ', space_begin);

        const size_t space_end =
            found == Rml::String::npos
            ? text.size()
            : found;

        const size_t trailing_spaces =
            space_end - space_begin;

        if (trailing_spaces > 0)
        {
            line_size +=
                static_cast<int>(trailing_spaces);

            if (space_end < text.size() &&
                text[space_end] == '\n')
            {
                ++line_size;
            }

            if (space_end == text.size())
                last_line = true;
        }

        if (line_size <= 0)
        {
            ++line_count;
            counted_trailing_empty = true;
            break;
        }

        line_begin += line_size;
        ++line_count;

    }
    while (!last_line);

    if (!counted_trailing_empty &&
        !text.empty() &&
        text.back() == '\n' &&
        line_begin >= static_cast<int>(text.size()))
    {
        ++line_count;
    }

    return std::max(line_count, 1);
}


/* ---------------------------------------------------------
   RESPONSIVE TEXT WIDTH
--------------------------------------------------------- */

float GetBarTargetClientWidth(const InputState& state)
{
    float width = state.bar ? state.bar->GetClientWidth() : 0.0f;

    // Measure against full expanded width (88%) even mid-transition.
    if (IsBarExpanded(state) && state.document)
    {
        if (Rml::Context* context = state.document->GetContext())
        {
            const float viewport_width =
                static_cast<float>(context->GetDimensions().x);

            if (viewport_width > 0.0f)
            {
                width = std::max(width, viewport_width * 0.88f);
            }
        }
    }

    return width;
}


float GetTextWidth(
    InputState& state,
    float control_height,
    float left_units,
    float right_units)
{
    const float scale =
        control_height / kControlUnits;

    const float horizontal_frame =
        state.input->GetBox()
            .GetFrameSize(Rml::BoxArea::Padding).x;

    return std::max(
        1.0f,
        GetBarTargetClientWidth(state) -
        (left_units + right_units) * scale -
        horizontal_frame);
}


/* ---------------------------------------------------------
   MANUAL SCROLL RANGES
--------------------------------------------------------- */

float GetMaxInputScroll(const InputState& state)
{
    if (!state.input || !state.scroll || !state.first_line_shifted)
        return 0.0f;

    const float line_height =
        state.input->GetLineHeight();

    if (line_height <= 0.0f)
        return 0.0f;

    const int hidden_rows = std::max(
        0,
        state.last_line_count - state.last_max_rows);

    if (hidden_rows <= 0)
        return 0.0f;

    const float logical_max =
        static_cast<float>(hidden_rows) * line_height;

    const float native_max = std::max(
        0.0f,
        state.scroll->GetScrollHeight() -
        state.scroll->GetClientHeight());

    return std::min(logical_max, native_max);
}


float GetMaxChatScroll(const InputState& state)
{
    if (!state.chat)
        return 0.0f;

    return std::max(
        0.0f,
        state.chat->GetScrollHeight() -
        state.chat->GetClientHeight());
}


/* ---------------------------------------------------------
   VSYNC-LOCKED SMOOTH SCROLL ENGINE (MOMENTUM + AUTO-GLIDE)
--------------------------------------------------------- */

void StepScrollAnimationTask(void*);

void ScheduleScrollAnimation(InputState& state)
{
    if (state.anim_posted ||
        state.anim_mode == ScrollAnimMode::None)
    {
        return;
    }

    if (Ultron_PostToUI(&StepScrollAnimationTask, nullptr))
    {
        state.anim_posted = true;
    }
}


void StartMomentumScroll(
    InputState& state,
    TouchTarget target,
    float velocity_px_per_sec)
{
    if (target != TouchTarget::InputScroll &&
        target != TouchTarget::ChatArea)
    {
        return;
    }

    const float dp_ratio = GetDpRatio(state);
    const float min_fling_velocity = 110.0f * dp_ratio;

    if (std::fabs(velocity_px_per_sec) < min_fling_velocity)
    {
        StopScrollAnimation(state);
        return;
    }

    const float max_fling_velocity = 3600.0f * dp_ratio;
    const float clamped_velocity = std::clamp(
        velocity_px_per_sec,
        -max_fling_velocity,
        max_fling_velocity);

    const float current_scroll =
        target == TouchTarget::InputScroll
        ? (state.scroll ? state.scroll->GetScrollTop() : 0.0f)
        : (state.chat ? state.chat->GetScrollTop() : 0.0f);

    state.anim_mode = ScrollAnimMode::Momentum;
    state.anim_target = target;
    state.anim_goal_is_bottom = false;
    state.anim_scroll_pos = current_scroll;
    state.anim_velocity = clamped_velocity;
    state.anim_last_ms = SDL_GetTicks();

    ScheduleScrollAnimation(state);
}


void StartSmoothScrollToBottom(InputState& state)
{
    if (!state.chat)
        return;

    const float goal_scroll = GetMaxChatScroll(state);
    const float current_scroll = state.chat->GetScrollTop();

    if (std::fabs(goal_scroll - current_scroll) <= kGeometryEpsilon)
    {
        StopScrollAnimation(state);
        state.chat->SetScrollTop(goal_scroll);
        return;
    }

    state.anim_mode = ScrollAnimMode::EaseToTarget;
    state.anim_target = TouchTarget::ChatArea;
    state.anim_goal_is_bottom = true;
    state.anim_scroll_pos = current_scroll;
    state.anim_goal_scroll = goal_scroll;
    state.anim_velocity = 0.0f;
    state.anim_last_ms = SDL_GetTicks();

    ScheduleScrollAnimation(state);
}


void StartSmoothScrollToPosition(
    InputState& state,
    float goal_scroll)
{
    if (!state.chat)
        return;

    const float max_scroll = GetMaxChatScroll(state);
    const float clamped_goal = std::clamp(goal_scroll, 0.0f, max_scroll);
    const float current_scroll = state.chat->GetScrollTop();

    if (std::fabs(clamped_goal - current_scroll) <= kGeometryEpsilon)
    {
        StopScrollAnimation(state);
        state.chat->SetScrollTop(clamped_goal);
        return;
    }

    state.anim_mode = ScrollAnimMode::EaseToTarget;
    state.anim_target = TouchTarget::ChatArea;
    state.anim_goal_is_bottom = false;
    state.anim_scroll_pos = current_scroll;
    state.anim_goal_scroll = clamped_goal;
    state.anim_velocity = 0.0f;
    state.anim_last_ms = SDL_GetTicks();

    ScheduleScrollAnimation(state);
}


void StepScrollAnimation(InputState& state)
{
    state.anim_posted = false;

    if (state.anim_mode == ScrollAnimMode::None ||
        !state.document ||
        !state.document->IsVisible())
    {
        StopScrollAnimation(state);
        return;
    }

    Rml::Element* container =
        state.anim_target == TouchTarget::InputScroll
        ? state.scroll
        : state.chat;

    if (!container)
    {
        StopScrollAnimation(state);
        return;
    }

    const float max_scroll =
        state.anim_target == TouchTarget::InputScroll
        ? GetMaxInputScroll(state)
        : GetMaxChatScroll(state);

    if (max_scroll <= kGeometryEpsilon)
    {
        container->SetScrollTop(0.0f);
        StopScrollAnimation(state);
        return;
    }

    const Uint64 now = SDL_GetTicks();
    const Uint64 elapsed_ms =
        now >= state.anim_last_ms ? (now - state.anim_last_ms) : 0;

    if (elapsed_ms > 180)
    {
        StopScrollAnimation(state);
        return;
    }

    if (elapsed_ms == 0)
    {
        ScheduleScrollAnimation(state);
        return;
    }

    state.anim_last_ms = now;
    const float dt = std::min(
        static_cast<float>(elapsed_ms) * 0.001f,
        0.05f);

    if (state.anim_mode == ScrollAnimMode::Momentum)
    {
        // Frame-rate independent exponential deceleration.
        const float decay = std::exp(-kMomentumFriction * dt);
        const float delta =
            state.anim_velocity * (1.0f - decay) / kMomentumFriction;

        state.anim_scroll_pos += delta;
        state.anim_velocity *= decay;

        bool hit_edge = false;

        if (state.anim_scroll_pos <= 0.0f)
        {
            state.anim_scroll_pos = 0.0f;
            hit_edge = true;
        }
        else if (state.anim_scroll_pos >= max_scroll)
        {
            state.anim_scroll_pos = max_scroll;
            hit_edge = true;
        }

        container->SetScrollTop(state.anim_scroll_pos);

        if (state.anim_target == TouchTarget::InputScroll && state.input)
        {
            state.input->SetScrollTop(0.0f);
        }

        const float stop_threshold = 18.0f * GetDpRatio(state);

        if (hit_edge || std::fabs(state.anim_velocity) < stop_threshold)
        {
            StopScrollAnimation(state);
            return;
        }

        ScheduleScrollAnimation(state);
        return;
    }

    if (state.anim_mode == ScrollAnimMode::EaseToTarget)
    {
        const float goal =
            state.anim_goal_is_bottom
            ? max_scroll
            : std::clamp(state.anim_goal_scroll, 0.0f, max_scroll);

        const float alpha =
            1.0f - std::exp(-kAutoScrollSnappiness * dt);

        state.anim_scroll_pos +=
            (goal - state.anim_scroll_pos) * alpha;

        if (std::fabs(goal - state.anim_scroll_pos) <= kGeometryEpsilon)
        {
            container->SetScrollTop(goal);
            StopScrollAnimation(state);
            return;
        }

        container->SetScrollTop(state.anim_scroll_pos);
        ScheduleScrollAnimation(state);
    }
}


void StepScrollAnimationTask(void*)
{
    StepScrollAnimation(State());
}


/* ---------------------------------------------------------
   SCROLL SYNC (#input-scroll)

   Textarea itself stays pinned at (0, 0).
   Only the outer #input-scroll container scrolls 1 row at a time:
       4 lines -> 0 hidden rows
       5 lines -> 1 hidden row
       6 lines -> 2 hidden rows
--------------------------------------------------------- */

void SyncScroll(
    InputState& state,
    bool force_top,
    bool follow_end)
{
    if (!state.scroll || !state.input)
        return;

    if (state.anim_target == TouchTarget::InputScroll)
    {
        StopScrollAnimation(state);
    }

    // Keep textarea internal scroll pinned at top-left.
    state.input->SetScrollTop(0.0f);
    state.input->SetScrollLeft(0.0f);

    if (force_top)
    {
        state.scroll->SetScrollTop(0.0f);
        return;
    }

    const float line_height =
        state.input->GetLineHeight();

    if (line_height <= 0.0f)
        return;

    const int hidden_rows = std::max(
        0,
        state.last_line_count - state.last_max_rows);

    const float current_top =
        state.scroll->GetScrollTop();

    if (hidden_rows == 0)
    {
        if (current_top > kGeometryEpsilon)
            state.scroll->SetScrollTop(0.0f);

        return;
    }

    const float target =
        static_cast<float>(hidden_rows) * line_height;

    if (follow_end)
    {
        const float max_scroll = std::max(
            0.0f,
            state.scroll->GetScrollHeight() -
            state.scroll->GetClientHeight());

        if (max_scroll + kGeometryEpsilon < target &&
            state.document)
        {
            state.document->UpdateDocument();
        }

        if (std::fabs(current_top - target) > kGeometryEpsilon)
        {
            state.scroll->SetScrollTop(target);
        }
    }
    else if (current_top > target + kGeometryEpsilon)
    {
        state.scroll->SetScrollTop(target);
    }
}


/* ---------------------------------------------------------
   RESET MULTILINE
--------------------------------------------------------- */

void ResetMultiline(InputState& state)
{
    if (state.touch_target == TouchTarget::InputScroll)
    {
        ResetTouchScroll(state);
    }

    if (state.anim_target == TouchTarget::InputScroll)
    {
        StopScrollAnimation(state);
    }

    state.first_line_shifted = false;

    state.last_line_count = 0;
    state.last_max_rows = 1;

    state.last_control_height = 0.0f;
    state.last_panel_width = 0.0f;

    state.last_scroll_height = -1.0f;
    state.last_textarea_height = -1.0f;
    state.last_bar_height = -1.0f;

    state.last_value.clear();

    if (state.word_break_configured)
    {
        state.input->SetProperty(
            "word-break",
            "break-word");
    }

    state.word_break_configured = false;

    SetClass(
        state.bar,
        kBarId,
        "multiline",
        false);

    state.scroll->RemoveProperty("width");
    state.scroll->RemoveProperty("height");

    state.input->RemoveProperty("width");
    state.input->RemoveProperty("height");

    state.bar->RemoveProperty("height");

    state.scroll->SetScrollTop(0.0f);
    state.scroll->SetScrollLeft(0.0f);

    state.input->SetScrollTop(0.0f);
    state.input->SetScrollLeft(0.0f);

    SyncViewportAndChatLayout(state, false);
}


/* ---------------------------------------------------------
   WING EXPAND / COLLAPSE TOGGLE
--------------------------------------------------------- */

void ToggleBarExpanded(InputState& state)
{
    if (!state.bar || !state.input)
        return;

    const bool expand = !IsBarExpanded(state);

    Ultron_SetElementClass(
        kBarId,
        "expanded",
        expand);

    if (expand)
    {
        state.input->Focus();
    }
    else
    {
        CancelPendingLongPress(state);
        DismissKeyboard(state);

        if (state.touch_target == TouchTarget::InputScroll)
            ResetTouchScroll(state);

        if (state.anim_target == TouchTarget::InputScroll)
            StopScrollAnimation(state);
    }
}


/* ---------------------------------------------------------
   LONG-PRESS EDIT LIFECYCLE (EXPANDED PANEL ONLY)

   - BeginEditMessage: only active while #input-bar is expanded.
     Backs up the selected bubble and all bubbles below it,
     removes them from #chat-area, and loads the selected text
     into #message-input.
   - CancelEdit: restores the selected bubble and all bubbles
     below it in exact original order if input is cleared.
--------------------------------------------------------- */

void CancelEdit(
    InputState& state,
    bool restore_scroll)
{
    if (!state.edit_active)
        return;

    ResetLastBubbleTap(state);
    state.edit_active = false;

    std::vector<Rml::String> backup =
        std::move(state.edit_backup_texts);
    state.edit_backup_texts.clear();

    if (backup.empty() || !state.document || !state.chat)
        return;

    ConfigureChatArea(state);

    for (const Rml::String& text : backup)
    {
        AppendChatBubble(state, text);
    }

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    RelayoutAllChatBubbles(state);

    if (restore_scroll)
    {
        StopScrollAnimation(state);
        const float clamped_scroll = std::clamp(
            state.edit_saved_scroll_top,
            0.0f,
            GetMaxChatScroll(state));
        state.chat->SetScrollTop(clamped_scroll);
    }
}


void BeginEditMessage(
    InputState& state,
    Rml::Element* target_bubble)
{
    if (!state.document ||
        !IsBarExpanded(state) ||
        !state.chat ||
        !state.input ||
        !target_bubble)
    {
        return;
    }

    ResetLastBubbleTap(state);
    ResetOverscrollImmediate(state);

    // Restore any active edit session first so nothing is lost before
    // switching to a newly selected message.
    if (state.edit_active)
    {
        CancelEdit(state, false);
    }

    std::vector<Rml::Element*> to_remove;
    std::vector<Rml::String> backup_texts;

    bool found_target = false;
    const int child_count = state.chat->GetNumChildren(false);

    for (int i = 0; i < child_count; ++i)
    {
        Rml::Element* child = state.chat->GetChild(i);

        if (!child || !child->IsClassSet("chat-message"))
            continue;

        if (child == target_bubble)
        {
            found_target = true;
        }

        if (found_target)
        {
            to_remove.push_back(child);
            backup_texts.push_back(GetBubbleText(child));
        }
    }

    if (!found_target || backup_texts.empty())
        return;

    StopScrollAnimation(state);
    state.edit_saved_scroll_top = state.chat->GetScrollTop();

    const Rml::String selected_text = backup_texts.front();

    for (Rml::Element* element : to_remove)
    {
        state.chat->RemoveChild(element);
    }

    state.edit_backup_texts = std::move(backup_texts);
    state.edit_active = true;

    struct EditEntryGuard
    {
        bool& flag;

        explicit EditEntryGuard(bool& value)
            : flag(value)
        {
            flag = true;
        }

        ~EditEntryGuard()
        {
            flag = false;
        }
    };

    EditEntryGuard entry_guard(state.entering_edit);

    ResetMultiline(state);

    SDL_Window* window = SDL_GetKeyboardFocus();

    if (window != nullptr)
    {
        SDL_ClearComposition(window);
    }

    state.input->SetValue(selected_text);
    state.document->UpdateDocument();

    UpdateInput(state);
    state.document->UpdateDocument();

    // If the soft keyboard was dismissed while #input-bar stayed expanded,
    // cycle focus so Android brings it up cleanly without flickering if open.
    if (window != nullptr && !SDL_ScreenKeyboardShown(window))
    {
        if (Rml::Context* context = state.document->GetContext();
            context != nullptr && context->GetFocusElement() == state.input)
        {
            state.input->Blur();
        }
    }

    state.input->Focus();

    const int end_pos = static_cast<int>(selected_text.size());
    state.input->SetSelectionRange(end_pos, end_pos);

    SyncScroll(state, false, true);

    const float max_chat_scroll = GetMaxChatScroll(state);

    if (state.chat->GetScrollTop() > max_chat_scroll)
    {
        state.chat->SetScrollTop(max_chat_scroll);
    }
}


void StepLongPressTask(void*);

void ScheduleLongPressCheck(InputState& state)
{
    if (state.long_press_posted || !state.long_press_pending)
        return;

    if (Ultron_PostToUI(&StepLongPressTask, nullptr))
    {
        state.long_press_posted = true;
    }
}


void StepLongPress(InputState& state)
{
    state.long_press_posted = false;

    if (!state.long_press_pending ||
        Ultron_IsOverlayActive(nullptr) ||
        !state.touch_active ||
        state.touch_target != TouchTarget::ChatArea ||
        state.is_scrolling ||
        state.overscroll_active ||
        state.touch_moved ||
        !state.long_press_bubble ||
        !IsBarExpanded(state) ||
        !state.document ||
        !state.document->IsVisible())
    {
        CancelPendingLongPress(state);
        return;
    }

    const Uint64 now = SDL_GetTicks();

    if (now >= state.long_press_start_ms &&
        now - state.long_press_start_ms >= kLongPressDurationMs)
    {
        Rml::Element* target_bubble = state.long_press_bubble;
        CancelPendingLongPress(state);
        state.long_press_triggered = true;
        BeginEditMessage(state, target_bubble);
        return;
    }

    ScheduleLongPressCheck(state);
}


void StepLongPressTask(void*)
{
    StepLongPress(State());
}


/* ---------------------------------------------------------
   SEND CURRENT MESSAGE (#send-button arrow)

   Sends the message FIRST on single tap, auto-scrolls chat
   to keep the new bubble visible, notifies panel history,
   and THEN dismisses the soft keyboard so #input-bar (and
   bottom messages) glide smoothly back down together.
--------------------------------------------------------- */

void SendCurrentMessage(InputState& state)
{
    if (!state.document ||
        !IsBarExpanded(state) ||
        !state.chat ||
        !state.input)
    {
        return;
    }

    const Rml::String message =
        TrimMessage(state.input->GetValue());

    if (message.empty())
        return;

    ResetLastBubbleTap(state);
    ResetOverscrollImmediate(state);

    // Commit edit permanently before clearing input so SetValue("")
    // does not trigger CancelEdit.
    if (state.edit_active)
    {
        state.edit_active = false;
        state.edit_backup_texts.clear();
    }

    ConfigureChatArea(state);

    Rml::Element* appended_bubble =
        AppendChatBubble(state, message);

    state.input->SetValue("");
    ResetMultiline(state);
    SetClass(state.bar, kBarId, "has-text", false);

    // First layout pass resolves font size, padding, and chat-area width.
    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);

    const float chat_width = GetChatContentWidth(state);

    if (std::fabs(chat_width - state.last_chat_width) > kGeometryEpsilon)
    {
        RelayoutAllChatBubbles(state);
    }
    else if (appended_bubble != nullptr)
    {
        LayoutChatBubble(appended_bubble, chat_width);

        // Second pass locks in exact wrapped text height at target width.
        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);

        // Clamp >8-line bubbles cleanly and re-sync scrollHeight if clamped.
        if (SyncBubbleCollapse(appended_bubble))
        {
            state.document->UpdateDocument();
            HideNativeScrollbars(state.chat);
        }
    }

    // Sync updated message list to history module (panel.cpp).
    NotifyHistoryChanged(state);

    // Smoothly bring the newly sent message into view, then dismiss keyboard
    // so #input-bar and latest messages glide back down smoothly together.
    StartSmoothScrollToBottom(state);
    DismissKeyboard(state);
}


/* ---------------------------------------------------------
   APPLY MULTILINE GEOMETRY

   #input-scroll caps at maximum_rows (4).
   #message-input always grows to (line_count + 1) rows once
   at/above maximum_rows so it NEVER overflows internally.
   #chat-area adjusts strictly from the bottom via
   SyncViewportAndChatLayout so top messages stay anchored
   and bottom messages never hide under #input-bar.
--------------------------------------------------------- */

void ApplyMultilineLayout(
    InputState& state,
    int line_count,
    float control_height,
    float full_text_width)
{
    const float padding_height =
        control_height * (1.23f / kControlUnits);

    const float maximum_text_height =
        control_height * (30.15f / kControlUnits);

    const float extra_gap =
        control_height * (kExtraGap / kControlUnits);

    const float line_height =
        state.input->GetLineHeight();

    if (line_height <= 0.0f)
        return;

    const int maximum_rows = std::max(
        1,
        static_cast<int>(
            std::floor(
                (maximum_text_height - padding_height) /
                    line_height +
                0.05f)));

    const int clamped_lines = std::max(line_count, 1);

    const int visible_rows = std::min(
        clamped_lines,
        maximum_rows);

    const int textarea_rows =
        clamped_lines >= maximum_rows
        ? clamped_lines + 1
        : visible_rows;

    const float scroll_box_height =
        static_cast<float>(visible_rows) * line_height;

    const float textarea_height =
        static_cast<float>(textarea_rows) * line_height;

    const float text_height =
        scroll_box_height + padding_height;

    const float bar_height =
        text_height +
        control_height +
        extra_gap;

    const bool width_changed =
        std::fabs(
            full_text_width -
            state.last_panel_width) > kGeometryEpsilon;

    const bool scroll_height_changed =
        std::fabs(
            scroll_box_height -
            state.last_scroll_height) > kGeometryEpsilon;

    const bool textarea_height_changed =
        std::fabs(
            textarea_height -
            state.last_textarea_height) > kGeometryEpsilon;

    const bool bar_height_changed =
        std::fabs(
            bar_height -
            state.last_bar_height) > kGeometryEpsilon;

    if (width_changed)
    {
        state.scroll->SetProperty(
            "width",
            Pixels(full_text_width));

        state.input->SetProperty(
            "width",
            Pixels(full_text_width));

        state.last_panel_width = full_text_width;
    }

    if (scroll_height_changed)
    {
        state.scroll->SetProperty(
            "height",
            Pixels(scroll_box_height));

        state.last_scroll_height = scroll_box_height;
    }

    if (textarea_height_changed)
    {
        state.input->SetProperty(
            "height",
            Pixels(textarea_height));

        state.last_textarea_height = textarea_height;
    }

    if (bar_height_changed)
    {
        state.bar->SetProperty(
            "height",
            Pixels(bar_height));

        state.last_bar_height = bar_height;
    }

    state.last_line_count = clamped_lines;
    state.last_max_rows = maximum_rows;
    state.last_control_height = control_height;

    SyncViewportAndChatLayout(state, false);
}


/* ---------------------------------------------------------
   INPUT UPDATE
--------------------------------------------------------- */

void UpdateInput(InputState& state)
{
    if (state.updating ||
        !state.input ||
        !state.scroll ||
        !state.bar ||
        !state.wing_hit ||
        !state.chat)
    {
        return;
    }

    struct UpdateGuard
    {
        bool& flag;

        explicit UpdateGuard(bool& value)
            : flag(value)
        {
            flag = true;
        }

        ~UpdateGuard()
        {
            flag = false;
        }
    };

    UpdateGuard guard(state.updating);

    const Rml::String value =
        state.input->GetValue();

    SetClass(
        state.bar,
        kBarId,
        "has-text",
        HasVisibleText(value));

    if (value.empty())
    {
        ResetMultiline(state);

        // Completely clearing the input bar cancels active editing
        // and restores the original message plus all messages below it.
        if (state.edit_active && !state.entering_edit)
        {
            CancelEdit(state, true);
        }

        return;
    }

    Rml::ElementText* text_element =
        GetTextElement(state.input);

    if (!text_element)
        return;

    const float control_height =
        state.wing_hit->GetOffsetHeight();

    if (control_height <= 0.0f)
        return;

    const float cursor_width =
        std::round(
            Rml::ElementUtilities::
                GetDensityIndependentPixelRatio(text_element));

    bool just_shifted = false;

    /* FIRST LINE */

    if (!state.first_line_shifted)
    {
        const float first_line_width =
            GetTextWidth(
                state,
                control_height,
                kFirstLeft,
                kFirstRight);

        const bool reached_width =
            IsFirstLineReadyToShift(
                text_element,
                first_line_width,
                cursor_width);

        const bool already_wrapped =
            !reached_width && HasNativeWrapped(state);

        if (!reached_width && !already_wrapped)
        {
            state.last_value = value;
            return;
        }

        state.first_line_shifted = true;
        just_shifted = true;

        SetClass(
            state.bar,
            kBarId,
            "multiline",
            true);

        ConfigureMultilineWordBreak(state);
    }

    /* FULL-WIDTH MULTILINE */

    const float full_width =
        GetTextWidth(
            state,
            control_height,
            kMultilineLeft,
            kMultilineRight);

    const bool responsive_size_changed =
        std::fabs(
            control_height -
            state.last_control_height) > kGeometryEpsilon ||

        std::fabs(
            full_width -
            state.last_panel_width) > kGeometryEpsilon;

    const int corrected_line_count =
        CountWrappedLines(
            text_element,
            full_width,
            cursor_width);

    const bool append_only =
        IsAppendOnly(state.last_value, value);

    int final_line_count = corrected_line_count;

    if (append_only && !responsive_size_changed)
    {
        final_line_count = std::max(
            final_line_count,
            state.last_line_count);
    }

    const bool line_count_changed =
        final_line_count != state.last_line_count;

    if (just_shifted ||
        line_count_changed ||
        responsive_size_changed)
    {
        ApplyMultilineLayout(
            state,
            final_line_count,
            control_height,
            full_width);
    }

    SyncScroll(
        state,
        just_shifted && final_line_count == 1,
        append_only);

    state.last_value = value;
}


/* ---------------------------------------------------------
   FLING VELOCITY COMPUTATION
--------------------------------------------------------- */

float ComputeFlingVelocity(
    const InputState& state,
    Uint64 release_ms)
{
    if (state.velocity_sample_count < 2)
        return 0.0f;

    // If finger paused before lifting, stop cleanly without drifting.
    if (release_ms > state.last_motion_ms &&
        release_ms - state.last_motion_ms > kFlingStationaryCutoffMs)
    {
        return 0.0f;
    }

    const TouchSample& newest =
        state.velocity_samples[state.velocity_sample_count - 1];

    const TouchSample* oldest = &newest;

    for (size_t i = state.velocity_sample_count; i-- > 0;)
    {
        const TouchSample& sample = state.velocity_samples[i];

        if (newest.time_ms >= sample.time_ms &&
            newest.time_ms - sample.time_ms <= kVelocityWindowMs)
        {
            oldest = &sample;
        }
        else
        {
            break;
        }
    }

    if (newest.time_ms <= oldest->time_ms)
        return 0.0f;

    const float dt_sec =
        static_cast<float>(newest.time_ms - oldest->time_ms) * 0.001f;

    if (dt_sec < 0.004f)
        return 0.0f;

    const float dy = newest.y - oldest->y;
    return -dy / dt_sec;
}


/* ---------------------------------------------------------
   MOBILE TOUCH HANDLER

   - Yields cleanly whenever any overlay (e.g. panel.rml) is active.
   - Captures #send-button and #wing-hit BEFORE RmlUi blurs
     #message-input so single-tap send ALWAYS fires immediately
     even while the Android soft keyboard is open.
   - Absorbs stray taps on #input-bar's borders/dead space and
     blank background while expanded so the keyboard/panel only
     drops when sending via #send-button (or collapsing wing).
   - Drives 1:1 finger scrolling + VSync momentum, bottom-edge
     overscroll new-chat gesture, double-tap on >8-line bubbles,
     and 650ms long-press edit when expanded.
--------------------------------------------------------- */

bool HandleTouchScrollEvent(
    const SDL_Event* event,
    void*)
{
    if (!event)
        return false;

    InputState& state = State();

    if (event->type == SDL_EVENT_WILL_ENTER_BACKGROUND)
    {
        state.app_in_background = true;
        StopScrollAnimation(state);
        ResetOverscrollImmediate(state);
        ResetLastBubbleTap(state);
        ResetTouchScroll(state);
        return false;
    }

    if (event->type == SDL_EVENT_DID_ENTER_FOREGROUND)
    {
        state.app_in_background = false;
        state.insets_last_ms = 0;
        EnsureInsetsMonitor(state);
        return false;
    }

    if (event->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED)
    {
        if (state.document && state.document->IsVisible() && state.chat)
        {
            state.document->UpdateDocument();
            SyncViewportAndChatLayout(state, false);
            RelayoutAllChatBubbles(state);
        }

        return false;
    }

    if (event->type == SDL_EVENT_FINGER_CANCELED)
    {
        if (state.touch_active &&
            event->tfinger.touchID == state.touch_id &&
            event->tfinger.fingerID == state.finger_id)
        {
            ResetOverscrollImmediate(state);
            ResetLastBubbleTap(state);
            ResetTouchScroll(state);
            return true;
        }

        return false;
    }

    if (Ultron_IsOverlayActive(nullptr))
    {
        if (state.touch_active || state.overscroll_visual_px > 0.0f)
        {
            ResetOverscrollImmediate(state);
            ResetLastBubbleTap(state);
            ResetTouchScroll(state);
        }

        return false;
    }

    if (!state.document ||
        !state.document->IsVisible() ||
        !state.bar ||
        !state.wing_hit ||
        !state.scroll ||
        !state.send_button ||
        !state.chat ||
        !state.input)
    {
        return false;
    }

    Rml::Context* context = state.document->GetContext();

    if (!context)
        return false;

    const Rml::Vector2i dims = context->GetDimensions();

    if (dims.x <= 0 || dims.y <= 0)
        return false;

    const float x =
        event->tfinger.x * static_cast<float>(dims.x);

    const float y =
        event->tfinger.y * static_cast<float>(dims.y);

    const auto is_point_inside =
        [x, y](Rml::Element* element, float pad)
    {
        if (!element)
            return false;

        const Rml::Vector2f box_pos =
            element->GetAbsoluteOffset(Rml::BoxArea::Border);

        const Rml::Vector2f box_size =
            element->GetBox().GetSize(Rml::BoxArea::Border);

        if (box_size.x <= 0.0f || box_size.y <= 0.0f)
            return false;

        return x >= box_pos.x - pad &&
               x <= box_pos.x + box_size.x + pad &&
               y >= box_pos.y - pad &&
               y <= box_pos.y + box_size.y + pad;
    };

    const float control_height =
        state.wing_hit->GetOffsetHeight();

    if (event->type == SDL_EVENT_FINGER_DOWN)
    {
        if (state.touch_active)
            return false;

        TouchTarget target = TouchTarget::None;
        float start_scroll_top = 0.0f;

        const bool expanded = IsBarExpanded(state);
        const float send_pad = std::max(8.0f, control_height * 0.18f);

        // Priority 1: #send-button (when text is ready to send) so RmlUi
        // never blurs #message-input and drops the bar before FINGER_UP.
        if (expanded &&
            HasVisibleText(state.input->GetValue()) &&
            is_point_inside(state.send_button, send_pad))
        {
            target = TouchTarget::SendButton;
        }
        // Priority 2: #wing-hit so tapping wing while keyboard is open
        // toggles cleanly on the very first tap.
        else if (is_point_inside(state.wing_hit, 0.0f))
        {
            target = TouchTarget::WingHit;
        }
        // Priority 3: #input-scroll handles textarea scroll & focus taps.
        else if (expanded &&
                 is_point_inside(state.scroll, 0.0f))
        {
            target = TouchTarget::InputScroll;
            start_scroll_top = state.scroll->GetScrollTop();
        }
        // Priority 4: any other touch on #input-bar (border, padding, empty
        // send area) is absorbed so it never blurs #message-input.
        else if (expanded &&
                 is_point_inside(state.bar, 0.0f))
        {
            target = TouchTarget::InputGuard;
        }
        // Priority 5: #chat-area scrolling, overscroll new-chat, long-press
        // edit, and bubble double-tap.
        else if (is_point_inside(state.chat, 0.0f))
        {
            target = TouchTarget::ChatArea;
            start_scroll_top = state.chat->GetScrollTop();
        }
        // Priority 6: dead zones around #input-bar's border (gaps/margins)
        // stay guarded while expanded unless a real data-action element is hit.
        else if (expanded &&
                 !HasDataActionAtPoint(state.document, x, y))
        {
            target = TouchTarget::InputGuard;
        }

        if (target == TouchTarget::None)
            return false;

        if (target != TouchTarget::ChatArea)
        {
            ResetLastBubbleTap(state);
        }

        const float dp_ratio = GetDpRatio(state);
        const bool was_gliding =
            (target == TouchTarget::InputScroll ||
             target == TouchTarget::ChatArea) &&
            state.anim_mode == ScrollAnimMode::Momentum &&
            state.anim_target == target &&
            std::fabs(state.anim_velocity) > 80.0f * dp_ratio;

        if (state.anim_target == target)
        {
            StopScrollAnimation(state);
        }

        if (target == TouchTarget::ChatArea && state.overscroll_rebounding)
        {
            ResetOverscrollImmediate(state);
        }

        const Uint64 now = SDL_GetTicks();

        state.touch_target = target;
        state.touch_active = true;
        state.is_scrolling = false;
        state.touch_moved = false;
        state.caught_momentum = was_gliding;
        state.long_press_triggered = false;
        state.touch_id = event->tfinger.touchID;
        state.finger_id = event->tfinger.fingerID;
        state.touch_start_x = x;
        state.touch_start_y = y;
        state.touch_start_scroll_top = start_scroll_top;
        state.last_motion_ms = now;
        state.velocity_sample_count = 0;

        state.overscroll_armed = false;
        state.overscroll_active = false;
        state.overscroll_start_y = y;
        state.overscroll_pull_px = 0.0f;

        if (target == TouchTarget::ChatArea &&
            !was_gliding &&
            !state.edit_active &&
            HasChatMessages(state))
        {
            const float max_chat_scroll = GetMaxChatScroll(state);
            const bool started_at_bottom =
                max_chat_scroll <= kGeometryEpsilon ||
                (max_chat_scroll - start_scroll_top) <= kOverscrollBottomSlopDp * dp_ratio;

            state.overscroll_armed = started_at_bottom;
        }

        if (target == TouchTarget::InputScroll ||
            target == TouchTarget::ChatArea)
        {
            PushVelocitySample(state, now, y);
        }

        // Long-press to edit is enabled only on user bubbles (.chat-message)
        // while #input-bar is expanded and not catching a momentum scroll.
        if (target == TouchTarget::ChatArea &&
            expanded &&
            !was_gliding)
        {
            if (Rml::Element* bubble = FindChatBubbleAtPoint(state, x, y))
            {
                state.long_press_pending = true;
                state.long_press_start_ms = now;
                state.long_press_bubble = bubble;
                ScheduleLongPressCheck(state);
            }
            else
            {
                CancelPendingLongPress(state);
            }
        }
        else
        {
            CancelPendingLongPress(state);
        }

        return true;
    }

    if (!state.touch_active ||
        event->tfinger.touchID != state.touch_id ||
        event->tfinger.fingerID != state.finger_id)
    {
        return false;
    }

    if (event->type == SDL_EVENT_FINGER_MOTION)
    {
        if (state.touch_target == TouchTarget::SendButton ||
            state.touch_target == TouchTarget::WingHit ||
            state.touch_target == TouchTarget::InputGuard)
        {
            return true;
        }

        if (state.long_press_triggered)
            return true;

        const Uint64 now = SDL_GetTicks();
        state.last_motion_ms = now;
        PushVelocitySample(state, now, y);

        const float drag_threshold = std::max(
            10.0f,
            control_height * 0.11f);

        const float dx = x - state.touch_start_x;
        const float dy = y - state.touch_start_y;
        const float dp_ratio = GetDpRatio(state);

        // Active bottom-edge overscroll pull (New Chat gesture).
        if (state.overscroll_active)
        {
            const float raw_pull = std::max(0.0f, state.overscroll_start_y - y);
            state.overscroll_pull_px = raw_pull;

            if (raw_pull <= kGeometryEpsilon)
            {
                ApplyOverscrollVisual(state, 0.0f, false);
            }
            else
            {
                const float max_shift = kOverscrollMaxShiftDp * dp_ratio;
                const float visual_px =
                    max_shift * (1.0f - std::exp(-raw_pull / (max_shift * 1.8f)));
                const bool ready = raw_pull >= kOverscrollTriggerDp * dp_ratio;
                ApplyOverscrollVisual(state, visual_px, ready);
            }

            return true;
        }

        const float max_scroll =
            state.touch_target == TouchTarget::InputScroll
            ? GetMaxInputScroll(state)
            : GetMaxChatScroll(state);

        if (!state.is_scrolling)
        {
            if (std::fabs(dx) >= drag_threshold ||
                std::fabs(dy) >= drag_threshold)
            {
                state.touch_moved = true;
                CancelPendingLongPress(state);
                ResetLastBubbleTap(state);
            }

            // Engage bottom-edge overscroll when pulling strictly upward from bottom.
            if (state.touch_target == TouchTarget::ChatArea &&
                state.overscroll_armed &&
                dy <= -drag_threshold &&
                std::fabs(dy) >= std::fabs(dx) * kOverscrollVerticalRatio)
            {
                state.overscroll_active = true;
                state.overscroll_start_y = y;
                state.overscroll_pull_px = 0.0f;
                CancelPendingLongPress(state);
                ResetLastBubbleTap(state);
                return true;
            }

            if (max_scroll > kGeometryEpsilon &&
                std::fabs(dy) >= drag_threshold)
            {
                state.overscroll_armed = false;
                state.is_scrolling = true;
                CancelPendingLongPress(state);
                ResetLastBubbleTap(state);
                state.touch_start_y = y;
                state.touch_start_scroll_top =
                    state.touch_target == TouchTarget::InputScroll
                    ? state.scroll->GetScrollTop()
                    : state.chat->GetScrollTop();
            }

            return true;
        }

        if (max_scroll <= kGeometryEpsilon)
            return true;

        const float delta_y = y - state.touch_start_y;
        const float target_scroll = std::clamp(
            state.touch_start_scroll_top - delta_y,
            0.0f,
            max_scroll);

        if (state.touch_target == TouchTarget::InputScroll)
        {
            state.scroll->SetScrollTop(target_scroll);
            state.input->SetScrollTop(0.0f);
        }
        else if (state.touch_target == TouchTarget::ChatArea)
        {
            state.chat->SetScrollTop(target_scroll);
        }

        return true;
    }

    if (event->type == SDL_EVENT_FINGER_UP)
    {
        const TouchTarget target = state.touch_target;

        if (target == TouchTarget::InputGuard)
        {
            ResetTouchScroll(state);
            return true;
        }

        if (target == TouchTarget::SendButton)
        {
            const float release_slop = std::max(18.0f, control_height * 0.45f);
            const bool still_on_button =
                is_point_inside(state.send_button, release_slop);

            ResetTouchScroll(state);

            if (still_on_button)
            {
                SendCurrentMessage(state);
            }

            return true;
        }

        if (target == TouchTarget::WingHit)
        {
            const float release_slop = std::max(14.0f, control_height * 0.30f);
            const bool still_on_wing =
                is_point_inside(state.wing_hit, release_slop);

            ResetTouchScroll(state);

            if (still_on_wing)
            {
                ToggleBarExpanded(state);
            }

            return true;
        }

        if (state.overscroll_active)
        {
            const float pull_px = state.overscroll_pull_px;
            const float trigger_px = kOverscrollTriggerDp * GetDpRatio(state);

            ResetLastBubbleTap(state);
            ResetTouchScroll(state);

            if (pull_px >= trigger_px)
            {
                StartNewChatSession(state);
            }
            else
            {
                StartOverscrollRebound(state);
            }

            return true;
        }

        if (state.long_press_triggered)
        {
            ResetLastBubbleTap(state);
            ResetTouchScroll(state);
            return true;
        }

        const Uint64 now = SDL_GetTicks();
        const bool was_scrolling = state.is_scrolling;
        const bool was_moved = state.touch_moved;
        const bool was_catching = state.caught_momentum;
        const float tap_x = state.touch_start_x;
        const float tap_y = state.touch_start_y;
        const float fling_velocity =
            was_scrolling ? ComputeFlingVelocity(state, now) : 0.0f;

        ResetTouchScroll(state);

        if (was_scrolling)
        {
            ResetLastBubbleTap(state);
            StartMomentumScroll(state, target, fling_velocity);
        }
        else if (!was_moved && !was_catching)
        {
            if (target == TouchTarget::ChatArea)
            {
                Rml::Element* tapped_bubble =
                    FindChatBubbleAtPoint(state, tap_x, tap_y);

                if (tapped_bubble != nullptr &&
                    tapped_bubble->IsClassSet("collapsible"))
                {
                    const float max_dist =
                        kDoubleTapMaxDistanceDp * GetDpRatio(state);
                    const float dx = tap_x - state.last_tap_x;
                    const float dy = tap_y - state.last_tap_y;
                    const bool is_double_tap =
                        state.last_tap_bubble == tapped_bubble &&
                        now >= state.last_tap_ms &&
                        (now - state.last_tap_ms) <= kDoubleTapMaxIntervalMs &&
                        (dx * dx + dy * dy) <= (max_dist * max_dist);

                    if (is_double_tap)
                    {
                        ResetLastBubbleTap(state);
                        ToggleBubbleExpanded(state, tapped_bubble);
                    }
                    else
                    {
                        state.last_tap_bubble = tapped_bubble;
                        state.last_tap_ms = now;
                        state.last_tap_x = tap_x;
                        state.last_tap_y = tap_y;
                    }

                    return true;
                }

                ResetLastBubbleTap(state);

                // Do not forward stray chat taps to RmlUi unless an interactive
                // data-action element is tapped, so keyboard/panel never drops.
                if (HasDataActionAtPoint(state.chat, tap_x, tap_y))
                {
                    const int px = static_cast<int>(std::round(tap_x));
                    const int py = static_cast<int>(std::round(tap_y));

                    context->ProcessMouseMove(px, py, 0);
                    context->ProcessMouseButtonDown(0, 0);
                    context->ProcessMouseButtonUp(0, 0);
                }

                return true;
            }

            if (target == TouchTarget::InputScroll)
            {
                // Clamp tap coordinates strictly inside the visible intersection
                // of #message-input and #input-scroll so edge taps never blur
                // the textarea and drop the keyboard.
                const Rml::Vector2f in_pos =
                    state.input->GetAbsoluteOffset(Rml::BoxArea::Content);
                const Rml::Vector2f in_size =
                    state.input->GetBox().GetSize(Rml::BoxArea::Content);
                const Rml::Vector2f sc_pos =
                    state.scroll->GetAbsoluteOffset(Rml::BoxArea::Content);
                const Rml::Vector2f sc_size =
                    state.scroll->GetBox().GetSize(Rml::BoxArea::Content);

                const float min_x = std::max(in_pos.x, sc_pos.x) + 1.0f;
                const float max_x = std::min(in_pos.x + in_size.x, sc_pos.x + sc_size.x) - 1.0f;
                const float min_y = std::max(in_pos.y, sc_pos.y) + 1.0f;
                const float max_y = std::min(in_pos.y + in_size.y, sc_pos.y + sc_size.y) - 1.0f;

                float clamped_x = tap_x;
                float clamped_y = tap_y;

                if (max_x > min_x)
                    clamped_x = std::clamp(tap_x, min_x, max_x);

                if (max_y > min_y)
                    clamped_y = std::clamp(tap_y, min_y, max_y);

                const int px = static_cast<int>(std::round(clamped_x));
                const int py = static_cast<int>(std::round(clamped_y));

                context->ProcessMouseMove(px, py, 0);
                context->ProcessMouseButtonDown(0, 0);
                context->ProcessMouseButtonUp(0, 0);

                if (SDL_Window* window = SDL_GetKeyboardFocus();
                    window != nullptr &&
                    !SDL_ScreenKeyboardShown(window) &&
                    context->GetFocusElement() == state.input)
                {
                    state.input->Blur();
                }

                if (context->GetFocusElement() != state.input)
                {
                    state.input->Focus();
                }

                ClearTextSelection(state);
            }
        }
        else
        {
            ResetLastBubbleTap(state);
        }

        return true;
    }

    return false;
}


/* ---------------------------------------------------------
   SINGLE RML EVENT HANDLER
--------------------------------------------------------- */

bool HandleRmlEvent(
    Rml::Event* event,
    void*)
{
    if (!event)
        return false;

    Rml::Element* target =
        event->GetTargetElement();

    if (!target)
        return false;

    const Rml::String& type = event->GetType();

    /* DOCUMENT LOADED: BIND & LOCK CHAT AREA TOP IMMEDIATELY */

    if (type == "load")
    {
        BindElements(target);
        return false;
    }

    if ((type == "click" || type == "dblclick") &&
        Ultron_IsOverlayActive(nullptr))
    {
        return false;
    }

    /* DOUBLE-TAP ON COLLAPSIBLE BUBBLE (desktop fallback) + BLOCK SELECTION */

    if (type == "dblclick")
    {
        if (IsInsideElement(target, kChatId))
        {
            if (Rml::Element* bubble = FindChatBubbleAncestor(target);
                bubble != nullptr && bubble->IsClassSet("collapsible"))
            {
                if (BindElements(target))
                {
                    ToggleBubbleExpanded(State(), bubble);
                }
            }

            ClearTextSelection(State());
            return true;
        }

        if (IsInsideInput(target))
        {
            ClearTextSelection(State());
            return true;
        }
    }

    /* WING CLICK (desktop mouse fallback) */

    if (type == "click" &&
        IsInsideElement(target, kWingHitId))
    {
        if (!BindElements(target))
            return false;

        ToggleBarExpanded(State());
        return false;
    }

    /* SEND BUTTON (ARROW) CLICK (desktop mouse fallback) */

    if (type == "click" &&
        IsInsideElement(target, kSendButtonId))
    {
        if (!BindElements(target))
            return false;

        SendCurrentMessage(State());
        return true;
    }

    /* TEXTAREA CHANGE */

    if (type == "change" &&
        target->GetId() == kInputId)
    {
        if (!BindElements(target))
            return false;

        UpdateInput(State());
        return false;
    }

    /* ANIMATED RESIZE FINISHED */

    if (type == "transitionend")
    {
        const Rml::String& id = target->GetId();

        if (id == kInputId ||
            id == kScrollId ||
            id == kBarId ||
            id == kChatId)
        {
            if (BindElements(target))
            {
                InputState& state = State();

                if (state.first_line_shifted &&
                    !state.updating)
                {
                    if (id == kBarId)
                    {
                        UpdateInput(state);
                    }
                    else
                    {
                        SyncScroll(state, false, false);
                    }
                }
            }
        }

        return false;
    }

    return false;
}


/* ---------------------------------------------------------
   AUTOMATIC REGISTRATION
--------------------------------------------------------- */

bool RegisterObsidianWingChat()
{
    const bool click_registered =
        Ultron_RegisterRmlEventHandler(
            kModuleName,
            "click",
            &HandleRmlEvent);

    const bool change_registered =
        Ultron_RegisterRmlEventHandler(
            kModuleName,
            "change",
            &HandleRmlEvent);

    (void)Ultron_RegisterRmlEventHandler(
        kModuleName,
        "load",
        &HandleRmlEvent);

    (void)Ultron_RegisterRmlEventHandler(
        kModuleName,
        "transitionend",
        &HandleRmlEvent);

    (void)Ultron_RegisterRmlEventHandler(
        kModuleName,
        "dblclick",
        &HandleRmlEvent);

    (void)Ultron_RegisterEventHandler(
        kModuleName,
        SDL_EVENT_FINGER_DOWN,
        &HandleTouchScrollEvent);

    (void)Ultron_RegisterEventHandler(
        kModuleName,
        SDL_EVENT_FINGER_MOTION,
        &HandleTouchScrollEvent);

    (void)Ultron_RegisterEventHandler(
        kModuleName,
        SDL_EVENT_FINGER_UP,
        &HandleTouchScrollEvent);

    (void)Ultron_RegisterEventHandler(
        kModuleName,
        SDL_EVENT_FINGER_CANCELED,
        &HandleTouchScrollEvent);

    (void)Ultron_RegisterEventHandler(
        kModuleName,
        SDL_EVENT_WILL_ENTER_BACKGROUND,
        &HandleTouchScrollEvent);

    (void)Ultron_RegisterEventHandler(
        kModuleName,
        SDL_EVENT_DID_ENTER_FOREGROUND,
        &HandleTouchScrollEvent);

    (void)Ultron_RegisterEventHandler(
        kModuleName,
        SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED,
        &HandleTouchScrollEvent);

    return click_registered && change_registered;
}


[[maybe_unused]]
const bool g_registered =
    RegisterObsidianWingChat();

} // namespace

// -----------------------------------------------------------------------------
// Exported bridge functions (called by panel.cpp & selection.cpp on UI thread)
// -----------------------------------------------------------------------------

extern "C" void UltronChat_SetHistoryCallbacks(
    UltronChatHistorySyncCallback on_messages_changed,
    UltronChatNewSessionCallback on_new_chat_requested)
{
    g_history_sync_callback = on_messages_changed;
    g_new_session_callback = on_new_chat_requested;
}

extern "C" void UltronChat_LoadMessages(
    const char* const* messages,
    size_t count)
{
    InputState& state = State();

    if (!state.document || !state.chat)
        return;

    ResetOverscrollImmediate(state);
    StopScrollAnimation(state);
    ResetLastBubbleTap(state);
    CancelPendingLongPress(state);

    if (state.edit_active)
    {
        state.edit_active = false;
        state.edit_backup_texts.clear();
    }

    SyncInitialAndroidTopInset(state);
    ConfigureChatArea(state);
    SyncViewportAndChatLayout(state, false);
    ClearAllChatBubbles(state);

    if (messages != nullptr && count > 0)
    {
        for (size_t i = 0; i < count; ++i)
        {
            if (messages[i] != nullptr && messages[i][0] != '\0')
            {
                AppendChatBubble(state, Rml::String(messages[i]));
            }
        }

        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);

        RelayoutAllChatBubbles(state);

        state.chat->SetScrollTop(GetMaxChatScroll(state));
    }
    else
    {
        state.chat->SetScrollTop(0.0f);
        state.document->UpdateDocument();
        HideNativeScrollbars(state.chat);
    }
}

extern "C" void UltronChat_CancelTouch()
{
    InputState& state = State();
    StopScrollAnimation(state);
    ResetOverscrollImmediate(state);
    ResetLastBubbleTap(state);
    ResetTouchScroll(state);
}

extern "C" bool UltronChat_IsScrolling()
{
    const InputState& state = State();
    return state.is_scrolling || state.overscroll_active;
}

extern "C" void UltronChat_SyncInputLayout()
{
    InputState& state = State();

    if (!state.document || !state.input || !state.bar || !state.scroll)
        return;

    // Force an exact line-count & geometry recomputation after external Cut/Paste.
    state.last_value = "\x01";
    state.last_line_count = 0;

    state.document->UpdateDocument();
    UpdateInput(state);
    state.document->UpdateDocument();

    if (state.first_line_shifted)
    {
        SyncScroll(state, false, false);
    }
}

extern "C" void UltronChat_AppendAiMessage(const char* text)
{
    InputState& state = State();

    if (!state.document || !state.chat || text == nullptr || text[0] == '\0')
        return;

    ConfigureChatArea(state);
    AppendAiResponseBlock(state, Rml::String(text));

    state.document->UpdateDocument();
    HideNativeScrollbars(state.chat);
    StartSmoothScrollToBottom(state);
}
