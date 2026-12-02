// panel.cpp
// Standalone C++20 overlay module: finger swipe, backdrop tap, and Back-button
// control for #slide-panel in any auto-loaded .rml file.

#include "ultron_api.h"

#include <SDL3/SDL.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/Event.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace
{

constexpr const char* kModuleName = "slide_panel_swipe";
constexpr const char* kPanelElementId = "slide-panel";
constexpr const char* kClosedClass = "closed";

// Normalized screen coordinates (0.0f .. 1.0f)
constexpr float kSwipeDistanceX = 0.09f;         // 9% screen width -> instant slide
constexpr float kQuickFlickDistanceX = 0.05f;    // 5% screen width for fast flick
constexpr Uint64 kQuickFlickMaxMs = 260;         // fast flick time window
constexpr float kHorizontalDominance = 1.4f;     // |dx| must be >= 1.4 * |dy|
constexpr float kVerticalCancelY = 0.06f;        // cancel if user is scrolling vertically
constexpr float kBackdropTapMaxMove = 0.03f;     // max finger drift for backdrop tap-to-close
constexpr float kPanelRightEdgeNorm = 0.785f;    // left(3.9%) + width(74.6%)
constexpr Uint64 kClickSuppressMs = 120;         // block accidental click right after swipe
constexpr Uint64 kCloseFallbackMs = 780;         // matches 0.72s CSS transition + safety margin

// Keep 1.0f to allow right-swipe anywhere on screen.
// Change to e.g. 0.18f if you only want left-edge swipe to open the panel.
constexpr float kOpenMaxStartX = 1.0f;

enum class PanelPhase
{
    Hidden,
    OpeningWaitFrame,
    Open,
    Closing
};

struct FingerKey
{
    SDL_TouchID touch_id{};
    SDL_FingerID finger_id{};

    bool operator==(const FingerKey&) const = default;
};

struct SwipeState
{
    PanelPhase phase = PanelPhase::Hidden;
    bool using_overlay = false;
    int open_wait_frames = 0;
    Uint64 close_start_ms = 0;

    std::vector<FingerKey> active_fingers;
    FingerKey tracked_finger{};
    bool tracking = false;
    bool triggered = false;
    bool multi_touch_blocked = false;

    float start_x = 0.0f;
    float start_y = 0.0f;
    Uint64 start_ms = 0;

    Uint64 suppress_click_until_ms = 0;

    void ResetGesture() noexcept
    {
        tracking = false;
        triggered = false;
    }

    void ResetAll() noexcept
    {
        active_fingers.clear();
        ResetGesture();
        multi_touch_blocked = false;
    }
};

SwipeState g_state;

void SyncExternalHide()
{
    if (g_state.using_overlay &&
        g_state.phase != PanelPhase::Hidden &&
        !Ultron_IsOverlayElementActive(kPanelElementId))
    {
        g_state.phase = PanelPhase::Hidden;
        g_state.using_overlay = false;
        g_state.open_wait_frames = 0;
        g_state.close_start_ms = 0;
    }
}

void FinishClose()
{
    const bool was_overlay = g_state.using_overlay;
    g_state.phase = PanelPhase::Hidden;
    g_state.using_overlay = false;
    g_state.open_wait_frames = 0;
    g_state.close_start_ms = 0;

    if (was_overlay)
        Ultron_HideOverlayByElement(kPanelElementId);
}

bool RequestOpen()
{
    SyncExternalHide();

    // Re-open smoothly if user swiped right while the panel was still closing.
    if (g_state.phase == PanelPhase::Closing)
    {
        if (Ultron_SetElementClass(kPanelElementId, kClosedClass, false))
        {
            g_state.phase = PanelPhase::Open;
            g_state.close_start_ms = 0;
            g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
            return true;
        }
        return false;
    }

    if (g_state.phase != PanelPhase::Hidden)
        return false;

    // Do not open if another overlay is already active.
    if (Ultron_IsOverlayActive(nullptr))
        return false;

    // Primary mode: #slide-panel lives in its own .rml file (opened as overlay).
    if (Ultron_ShowOverlayByElement(kPanelElementId))
    {
        Ultron_SetElementClass(kPanelElementId, kClosedClass, true);
        g_state.using_overlay = true;
        g_state.phase = PanelPhase::OpeningWaitFrame;
        g_state.open_wait_frames = 1;
        g_state.close_start_ms = 0;
        g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
        return true;
    }

    // Fallback mode: #slide-panel is already inside the active base document.
    if (Ultron_SetElementClass(kPanelElementId, kClosedClass, false))
    {
        g_state.using_overlay = false;
        g_state.phase = PanelPhase::Open;
        g_state.close_start_ms = 0;
        g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
        return true;
    }

    return false;
}

bool RequestClose()
{
    SyncExternalHide();

    if (g_state.using_overlay && !Ultron_IsTopOverlayElement(kPanelElementId))
        return false;

    if (g_state.phase == PanelPhase::OpeningWaitFrame)
    {
        FinishClose();
        return true;
    }

    if (g_state.phase != PanelPhase::Open)
    {
        if (!g_state.using_overlay &&
            Ultron_SetElementClass(kPanelElementId, kClosedClass, true))
        {
            g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
            return true;
        }
        return false;
    }

    Ultron_SetElementClass(kPanelElementId, kClosedClass, true);
    g_state.phase = PanelPhase::Closing;
    g_state.close_start_ms = SDL_GetTicks();
    g_state.suppress_click_until_ms = g_state.close_start_ms + kClickSuppressMs;
    return true;
}

bool TryEvaluateSwipe(float current_x, float current_y, bool is_release)
{
    const float dx = current_x - g_state.start_x;
    const float dy = current_y - g_state.start_y;
    const float abs_dx = std::abs(dx);
    const float abs_dy = std::abs(dy);

    if (!is_release &&
        abs_dy >= kVerticalCancelY &&
        abs_dy > abs_dx * kHorizontalDominance)
    {
        g_state.ResetGesture();
        return false;
    }

    if (abs_dx < abs_dy * kHorizontalDominance)
        return false;

    bool valid_swipe = (abs_dx >= kSwipeDistanceX);

    if (!valid_swipe && is_release)
    {
        const Uint64 now_ms = SDL_GetTicks();
        const Uint64 elapsed_ms =
            now_ms >= g_state.start_ms ? (now_ms - g_state.start_ms) : 0;

        if (elapsed_ms <= kQuickFlickMaxMs && abs_dx >= kQuickFlickDistanceX)
            valid_swipe = true;
    }

    if (!valid_swipe)
        return false;

    const bool swipe_right = (dx > 0.0f);

    if (swipe_right)
    {
        if (g_state.start_x > kOpenMaxStartX)
            return false;

        if (RequestOpen())
        {
            g_state.triggered = true;
            return true;
        }
        return false;
    }

    if (RequestClose())
    {
        g_state.triggered = true;
        return true;
    }

    return false;
}

bool OnSDLEvent(const SDL_Event* event, void*)
{
    if (event == nullptr)
        return false;

    SyncExternalHide();

    switch (event->type)
    {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            g_state.ResetAll();
            return false;

        case SDL_EVENT_KEY_DOWN:
        {
            if (event->key.key == SDLK_AC_BACK &&
                !event->key.repeat &&
                g_state.phase != PanelPhase::Hidden &&
                (!g_state.using_overlay || Ultron_IsTopOverlayElement(kPanelElementId)))
            {
                if (g_state.phase == PanelPhase::Open ||
                    g_state.phase == PanelPhase::OpeningWaitFrame)
                {
                    RequestClose();
                }
                return true;
            }
            return false;
        }

        case SDL_EVENT_FINGER_DOWN:
        {
            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};
            if (std::find(
                    g_state.active_fingers.begin(),
                    g_state.active_fingers.end(),
                    key) == g_state.active_fingers.end())
            {
                g_state.active_fingers.push_back(key);
            }

            if (g_state.active_fingers.size() > 1)
            {
                g_state.multi_touch_blocked = true;
                g_state.ResetGesture();
                return false;
            }

            if (!g_state.multi_touch_blocked)
            {
                g_state.tracked_finger = key;
                g_state.tracking = true;
                g_state.triggered = false;
                g_state.start_x = event->tfinger.x;
                g_state.start_y = event->tfinger.y;
                g_state.start_ms = SDL_GetTicks();
            }

            return false;
        }

        case SDL_EVENT_FINGER_MOTION:
        {
            if (!g_state.tracking || g_state.triggered || g_state.multi_touch_blocked)
                return false;

            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};
            if (key == g_state.tracked_finger &&
                TryEvaluateSwipe(event->tfinger.x, event->tfinger.y, false))
            {
                return true;
            }

            return false;
        }

        case SDL_EVENT_FINGER_UP:
        {
            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};
            bool handled = false;

            if (g_state.tracking && !g_state.triggered &&
                !g_state.multi_touch_blocked && key == g_state.tracked_finger)
            {
                handled = TryEvaluateSwipe(event->tfinger.x, event->tfinger.y, true);

                if (!handled &&
                    g_state.phase == PanelPhase::Open &&
                    (!g_state.using_overlay || Ultron_IsTopOverlayElement(kPanelElementId)))
                {
                    const float dx = std::abs(event->tfinger.x - g_state.start_x);
                    const float dy = std::abs(event->tfinger.y - g_state.start_y);
                    if (dx <= kBackdropTapMaxMove &&
                        dy <= kBackdropTapMaxMove &&
                        g_state.start_x > kPanelRightEdgeNorm &&
                        event->tfinger.x > kPanelRightEdgeNorm)
                    {
                        handled = RequestClose();
                    }
                }
            }

            std::erase(g_state.active_fingers, key);
            if (key == g_state.tracked_finger)
                g_state.ResetGesture();

            if (g_state.active_fingers.empty())
                g_state.multi_touch_blocked = false;

            return handled;
        }

        case SDL_EVENT_FINGER_CANCELED:
        {
            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};
            std::erase(g_state.active_fingers, key);

            if (key == g_state.tracked_finger)
                g_state.ResetGesture();

            if (g_state.active_fingers.empty())
                g_state.multi_touch_blocked = false;

            return false;
        }

        default:
            return false;
    }
}

void OnFrame(float, Uint64 now_ms, void*)
{
    SyncExternalHide();

    if (g_state.phase == PanelPhase::OpeningWaitFrame)
    {
        if (g_state.open_wait_frames > 0)
        {
            --g_state.open_wait_frames;
            return;
        }

        Ultron_SetElementClass(kPanelElementId, kClosedClass, false);
        g_state.phase = PanelPhase::Open;
        return;
    }

    if (g_state.phase == PanelPhase::Closing &&
        now_ms >= g_state.close_start_ms &&
        (now_ms - g_state.close_start_ms) >= kCloseFallbackMs)
    {
        FinishClose();
    }
}

bool OnRmlClick(Rml::Event*, void*)
{
    if (g_state.suppress_click_until_ms == 0)
        return false;

    const Uint64 now_ms = SDL_GetTicks();
    if (now_ms <= g_state.suppress_click_until_ms)
    {
        g_state.suppress_click_until_ms = 0;
        return true;
    }

    g_state.suppress_click_until_ms = 0;
    return false;
}

bool OnRmlTransitionEnd(Rml::Event* event, void*)
{
    if (event == nullptr || g_state.phase != PanelPhase::Closing)
        return false;

    Rml::Element* target = event->GetTargetElement();
    if (target != nullptr && target->GetId() == kPanelElementId)
        FinishClose();

    return false;
}

struct SlidePanelSwipeRegistrar
{
    SlidePanelSwipeRegistrar()
    {
        constexpr int kPriority = 100;

        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_FINGER_DOWN, OnSDLEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_FINGER_MOTION, OnSDLEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_FINGER_UP, OnSDLEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_FINGER_CANCELED, OnSDLEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_KEY_DOWN, OnSDLEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_WILL_ENTER_BACKGROUND, OnSDLEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_DID_ENTER_BACKGROUND, OnSDLEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_WINDOW_FOCUS_LOST, OnSDLEvent, nullptr, kPriority);

        Ultron_RegisterRmlEventHandler(
            kModuleName, "click", OnRmlClick, nullptr, kPriority);
        Ultron_RegisterRmlEventHandler(
            kModuleName, "transitionend", OnRmlTransitionEnd, nullptr, kPriority);

        Ultron_RegisterFrameCallback(
            kModuleName, OnFrame, nullptr, kPriority);
    }
};

const SlidePanelSwipeRegistrar g_slide_panel_swipe_registrar{};

} // namespace
