// slide_panel_swipe.cpp
// Standalone C++20 module: finger-only swipe control for #slide-panel.
// Uses ultron_api.h without modifying main.cpp.

#include "ultron_api.h"

#include <SDL3/SDL.h>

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
constexpr Uint64 kClickSuppressMs = 120;         // block accidental click right after swipe

// Keep 1.0f to allow right-swipe anywhere on screen.
// Change to e.g. 0.18f if you only want left-edge swipe to open the panel.
constexpr float kOpenMaxStartX = 1.0f;

struct FingerKey
{
    SDL_TouchID touch_id{};
    SDL_FingerID finger_id{};

    bool operator==(const FingerKey&) const = default;
};

struct SwipeState
{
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

void TriggerSwipe(bool open_panel)
{
    // open_panel == true  -> remove "closed" (panel bahar)
    // open_panel == false -> add "closed"    (panel ander)
    const bool applied = Ultron_SetElementClass(
        kPanelElementId,
        kClosedClass,
        !open_panel);

    if (applied)
        g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
}

bool TryEvaluateSwipe(float current_x, float current_y, bool is_release)
{
    const float dx = current_x - g_state.start_x;
    const float dy = current_y - g_state.start_y;
    const float abs_dx = std::abs(dx);
    const float abs_dy = std::abs(dy);

    // If user clearly started a vertical scroll, drop horizontal swipe tracking.
    if (!is_release &&
        abs_dy >= kVerticalCancelY &&
        abs_dy > abs_dx * kHorizontalDominance)
    {
        g_state.ResetGesture();
        return false;
    }

    // Must be clearly horizontal, not diagonal/vertical.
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

    if (swipe_right && g_state.start_x > kOpenMaxStartX)
        return false;

    g_state.triggered = true;
    TriggerSwipe(swipe_right);
    return true;
}

bool OnFingerEvent(const SDL_Event* event, void*)
{
    if (event == nullptr)
        return false;

    switch (event->type)
    {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            g_state.ResetAll();
            return false;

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

            // Ignore multi-touch gestures (pinch, two-finger touch, etc.)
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

            // Return false so main.cpp keeps g_active_touches in sync.
            return false;
        }

        case SDL_EVENT_FINGER_MOTION:
        {
            if (!g_state.tracking || g_state.triggered || g_state.multi_touch_blocked)
                return false;

            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};
            if (key == g_state.tracked_finger)
                TryEvaluateSwipe(event->tfinger.x, event->tfinger.y, false);

            return false;
        }

        case SDL_EVENT_FINGER_UP:
        {
            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};

            if (g_state.tracking && !g_state.triggered &&
                !g_state.multi_touch_blocked && key == g_state.tracked_finger)
            {
                TryEvaluateSwipe(event->tfinger.x, event->tfinger.y, true);
            }

            std::erase(g_state.active_fingers, key);
            if (key == g_state.tracked_finger)
                g_state.ResetGesture();

            if (g_state.active_fingers.empty())
                g_state.multi_touch_blocked = false;

            return false;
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

bool OnRmlClick(Rml::Event*, void*)
{
    if (g_state.suppress_click_until_ms == 0)
        return false;

    const Uint64 now_ms = SDL_GetTicks();
    if (now_ms <= g_state.suppress_click_until_ms)
    {
        g_state.suppress_click_until_ms = 0;
        return true; // Stop stray click right after a swipe
    }

    g_state.suppress_click_until_ms = 0;
    return false;
}

struct SlidePanelSwipeRegistrar
{
    SlidePanelSwipeRegistrar()
    {
        constexpr int kPriority = 100;

        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_FINGER_DOWN, OnFingerEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_FINGER_MOTION, OnFingerEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_FINGER_UP, OnFingerEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_FINGER_CANCELED, OnFingerEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_WILL_ENTER_BACKGROUND, OnFingerEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_DID_ENTER_BACKGROUND, OnFingerEvent, nullptr, kPriority);
        Ultron_RegisterEventHandler(
            kModuleName, SDL_EVENT_WINDOW_FOCUS_LOST, OnFingerEvent, nullptr, kPriority);

        Ultron_RegisterRmlEventHandler(
            kModuleName, "click", OnRmlClick, nullptr, kPriority);
    }
};

// Auto-registers before main() starts; no hook needed in main.cpp.
const SlidePanelSwipeRegistrar g_slide_panel_swipe_registrar{};

} // namespace
