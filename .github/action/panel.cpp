#include "ultron_api.h"

#include <SDL3/SDL.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Property.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// -----------------------------------------------------------------------------
// Cross-module bridges exported by home.cpp & selection.cpp
// -----------------------------------------------------------------------------

using UltronChatHistorySyncCallback = void (*)(const char* const* messages, size_t count);
using UltronChatNewSessionCallback = void (*)();

extern "C" void UltronChat_SetHistoryCallbacks(
    UltronChatHistorySyncCallback on_messages_changed,
    UltronChatNewSessionCallback on_new_chat_requested);

extern "C" void UltronChat_LoadMessages(
    const char* const* messages,
    size_t count);

extern "C" bool UltronSelection_IsActive();

namespace
{

constexpr const char* kModuleName = "slide_panel_swipe";
constexpr const char* kPanelElementId = "slide-panel";
constexpr const char* kClosedClass = "closed";
constexpr const char* kHistoryScrollId = "history-scroll";
constexpr const char* kHistoryListId = "history-list";
constexpr const char* kIconVaultId = "icon-vault";
constexpr const char* kRowActionsId = "history-row-actions";
constexpr const char* kActionRenameId = "action-rename";
constexpr const char* kActionDeleteId = "action-delete";
constexpr const char* kRenameBarId = "rename-bar";
constexpr const char* kRenameInputId = "rename-input";
constexpr const char* kRenameConfirmId = "rename-confirm";
constexpr const char* kRenameCancelId = "rename-cancel";

// Inline SVG markup for perfectly circular status dots
constexpr const char* kActiveDotSvg =
    "<svg class=\"dot-svg\" width=\"24\" height=\"24\" viewBox=\"0 0 24 24\" "
    "xmlns=\"http://www.w3.org/2000/svg\">"
    "<circle cx=\"12\" cy=\"12\" r=\"10\" fill=\"#a4f3ff\" />"
    "</svg>";

constexpr const char* kInactiveDotSvg =
    "<svg class=\"dot-svg\" width=\"24\" height=\"24\" viewBox=\"0 0 24 24\" "
    "xmlns=\"http://www.w3.org/2000/svg\">"
    "<circle cx=\"12\" cy=\"12\" r=\"8.5\" fill=\"none\" "
    "stroke=\"#4e9cb3\" stroke-width=\"2.2\" />"
    "</svg>";

constexpr char kStorageMagic[4] = {'U', 'L', 'T', 'H'};
constexpr uint32_t kStorageVersion = 1;
constexpr const char* kStorageFileName = "chat_history_v1.dat";
constexpr const char* kStorageTempName = "chat_history_v1.dat.tmp";

// Normalized screen coordinates (0.0f .. 1.0f)
constexpr float kSwipeDistanceX = 0.09f;         // 9% screen width -> instant slide
constexpr float kQuickFlickDistanceX = 0.05f;    // 5% screen width for fast flick
constexpr Uint64 kQuickFlickMaxMs = 260;         // fast flick time window
constexpr float kHorizontalDominance = 1.4f;     // |dx| must be >= 1.4 * |dy|
constexpr float kVerticalCancelY = 0.06f;        // cancel if user is scrolling vertically
constexpr float kBackdropTapMaxMove = 0.03f;     // max finger drift for backdrop tap-to-close
constexpr float kPanelRightEdgeNorm = 0.785f;    // left(3.9%) + width(74.6%)
constexpr Uint64 kClickSuppressMs = 140;         // block accidental click right after swipe/touch
constexpr Uint64 kCloseFallbackMs = 780;         // matches 0.72s CSS transition + safety margin

// History interaction & Gemini-grade silky fluid scroll physics
constexpr Uint64 kHistoryLongPressMs = 600;
constexpr float kHistoryDragThresholdDp = 5.5f;
constexpr float kGeometryEpsilon = 0.5f;
constexpr size_t kVelocitySampleCapacity = 16;
constexpr double kVelocityWindowSec = 0.115;
constexpr double kFlingStationaryCutoffSec = 0.070;
constexpr float kMinFlingVelocityDp = 42.0f;
constexpr float kHistoryMaxFlingVelocityDp = 15000.0f;
constexpr float kFrictionHighSpeed = 1.15f;
constexpr float kFrictionLowSpeed = 1.85f;
constexpr float kFrictionBlendSpeedDp = 2000.0f;
constexpr float kStopVelocityDp = 5.0f;
constexpr float kChainBoostFactor = 0.85f;
constexpr Uint64 kChainWindowMs = 520;

// Keep 1.0f to allow right-swipe anywhere on screen.
constexpr float kOpenMaxStartX = 1.0f;

enum class PanelPhase
{
    Hidden,
    OpeningWaitFrame,
    Open,
    Closing
};

enum class PanelTouchMode
{
    None,
    SwipeOnly,
    HistoryList,
    ActionRename,
    ActionDelete,
    RenameInput,
    RenameConfirm,
    RenameCancel,
    RenameGuard
};

struct FingerKey
{
    SDL_TouchID touch_id{};
    SDL_FingerID finger_id{};

    bool operator==(const FingerKey&) const = default;
};

struct TouchSample
{
    Uint64 perf_ticks = 0;
    float y = 0.0f;
};

struct ChatSession
{
    uint64_t id = 0;
    std::string title;
    bool custom_title = false;
    std::vector<std::string> messages;
};

struct RowBinding
{
    uint64_t session_id = 0;
    Rml::Element* element = nullptr;
};

struct PanelState
{
    PanelPhase phase = PanelPhase::Hidden;
    bool using_overlay = false;
    int open_wait_frames = 0;
    Uint64 close_start_ms = 0;

    // Bound RmlUi elements inside panel.rml
    Rml::ElementDocument* panel_doc = nullptr;
    Rml::Element* panel_el = nullptr;
    Rml::Element* history_scroll = nullptr;
    Rml::Element* history_list = nullptr;
    Rml::Element* icon_vault = nullptr;
    Rml::Element* row_actions = nullptr;
    Rml::Element* action_rename = nullptr;
    Rml::Element* action_delete = nullptr;
    Rml::Element* rename_bar = nullptr;
    Rml::ElementFormControlInput* rename_input = nullptr;
    Rml::Element* rename_confirm = nullptr;
    Rml::Element* rename_cancel = nullptr;

    bool font_synced = false;
    bool storage_loaded = false;
    bool callbacks_bound = false;
    bool list_dirty = true;
    bool scroll_reset_pending = false;

    // Persistent chat history store
    uint64_t next_session_id = 1;
    uint64_t active_session_id = 0;
    uint64_t action_session_id = 0;
    uint64_t rename_session_id = 0;
    bool rename_active = false;
    std::vector<ChatSession> sessions;
    std::vector<RowBinding> row_bindings;

    // Touch & gesture state
    std::vector<FingerKey> active_fingers;
    FingerKey tracked_finger{};
    PanelTouchMode touch_mode = PanelTouchMode::None;
    bool tracking = false;
    bool triggered = false;
    bool multi_touch_blocked = false;
    bool is_scrolling_history = false;
    bool touch_moved = false;
    bool caught_momentum = false;

    float start_x = 0.0f;          // normalized 0..1
    float start_y = 0.0f;          // normalized 0..1
    float start_px_x = 0.0f;       // pixels
    float start_px_y = 0.0f;       // pixels
    float start_scroll_top = 0.0f;
    float smoothed_drag_y = 0.0f;
    bool have_smoothed_drag_y = false;
    Uint64 start_ms = 0;
    Uint64 last_motion_perf = 0;

    std::array<TouchSample, kVelocitySampleCapacity> velocity_samples{};
    size_t velocity_sample_count = 0;

    // Carried momentum for consecutive fast-flick chaining
    float carried_velocity = 0.0f;
    Uint64 carried_time_ms = 0;

    // Long-press state on a history row
    bool lp_pending = false;
    bool lp_triggered = false;
    uint64_t lp_session_id = 0;
    Uint64 lp_start_ms = 0;

    // High-res fluid momentum scroll for #history-scroll
    bool momentum_active = false;
    double momentum_pos = 0.0;
    float momentum_velocity = 0.0f;
    Uint64 last_frame_perf = 0;

    Uint64 suppress_click_until_ms = 0;

    void ClearCarriedMomentum() noexcept
    {
        carried_velocity = 0.0f;
        carried_time_ms = 0;
    }

    void ResetGesture() noexcept
    {
        touch_mode = PanelTouchMode::None;
        tracking = false;
        triggered = false;
        is_scrolling_history = false;
        touch_moved = false;
        caught_momentum = false;
        smoothed_drag_y = 0.0f;
        have_smoothed_drag_y = false;
        last_motion_perf = 0;
        velocity_sample_count = 0;
        lp_pending = false;
        lp_triggered = false;
        lp_session_id = 0;
        lp_start_ms = 0;
    }

    void ResetAll() noexcept
    {
        active_fingers.clear();
        ResetGesture();
        ClearCarriedMomentum();
        multi_touch_blocked = false;
        momentum_active = false;
        momentum_velocity = 0.0f;
        last_frame_perf = 0;
    }
};

PanelState g_state;

// -----------------------------------------------------------------------------
// Forward declarations
// -----------------------------------------------------------------------------

void RebuildHistoryList(bool reset_scroll_to_top = false);
void HideRowActions();
void CancelRename(bool dismiss_keyboard);
bool RequestClose();

// -----------------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------------

float GetDpRatio()
{
    if (g_state.panel_doc != nullptr)
    {
        if (Rml::Context* context = g_state.panel_doc->GetContext())
            return std::max(context->GetDensityIndependentPixelRatio(), 1.0f);
    }
    return 1.0f;
}

void HideNativeScrollbars(Rml::Element* container)
{
    if (container == nullptr)
        return;

    const int count = container->GetNumChildren(true);
    for (int i = 0; i < count; ++i)
    {
        Rml::Element* child = container->GetChild(i);
        if (child == nullptr)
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

void DismissRenameKeyboard()
{
    if (g_state.rename_input != nullptr)
        g_state.rename_input->Blur();

    if (SDL_Window* window = SDL_GetKeyboardFocus())
    {
        SDL_ClearComposition(window);
        if (SDL_TextInputActive(window))
            SDL_StopTextInput(window);
    }
}

std::string TrimWhitespace(std::string_view input)
{
    size_t start = 0;
    while (start < input.size() &&
           std::isspace(static_cast<unsigned char>(input[start])) != 0)
    {
        ++start;
    }

    size_t end = input.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(input[end - 1])) != 0)
    {
        --end;
    }

    return std::string(input.substr(start, end - start));
}

// Builds a clean single-line UTF-8 safe title from the first message.
std::string MakeAutoTitle(std::string_view message)
{
    std::string cleaned;
    cleaned.reserve(std::min<size_t>(message.size(), 96));

    bool prev_space = true;
    for (const char ch : message)
    {
        if (ch == '\r' || ch == '\n')
        {
            if (!cleaned.empty())
                break;
            continue;
        }

        if (std::isspace(static_cast<unsigned char>(ch)) != 0)
        {
            if (!prev_space)
            {
                cleaned.push_back(' ');
                prev_space = true;
            }
        }
        else
        {
            cleaned.push_back(ch);
            prev_space = false;
        }
    }

    while (!cleaned.empty() && cleaned.back() == ' ')
        cleaned.pop_back();

    if (cleaned.empty())
        return "Chat";

    constexpr size_t kMaxCodepoints = 30;
    size_t codepoints = 0;
    size_t cut_index = cleaned.size();

    for (size_t i = 0; i < cleaned.size(); ++i)
    {
        const unsigned char byte = static_cast<unsigned char>(cleaned[i]);
        if ((byte & 0xC0u) != 0x80u)
        {
            if (codepoints == kMaxCodepoints)
            {
                cut_index = i;
                break;
            }
            ++codepoints;
        }
    }

    if (cut_index < cleaned.size())
    {
        cleaned.resize(cut_index);
        while (!cleaned.empty() && cleaned.back() == ' ')
            cleaned.pop_back();
        cleaned += "...";
    }

    return cleaned;
}

bool IsPointInsideElement(Rml::Element* element, float x, float y, float pad)
{
    if (element == nullptr || !element->IsVisible())
        return false;

    const Rml::Vector2f pos = element->GetAbsoluteOffset(Rml::BoxArea::Border);
    const Rml::Vector2f size = element->GetBox().GetSize(Rml::BoxArea::Border);

    if (size.x <= 0.0f || size.y <= 0.0f)
        return false;

    return x >= pos.x - pad &&
           x <= pos.x + size.x + pad &&
           y >= pos.y - pad &&
           y <= pos.y + size.y + pad;
}

float GetMaxHistoryScroll()
{
    if (g_state.history_scroll == nullptr)
        return 0.0f;

    return std::max(
        0.0f,
        g_state.history_scroll->GetScrollHeight() -
            g_state.history_scroll->GetClientHeight());
}

void PushVelocitySample(Uint64 perf_ticks, float y)
{
    if (g_state.velocity_sample_count > 0 &&
        perf_ticks <= g_state.velocity_samples[g_state.velocity_sample_count - 1].perf_ticks)
    {
        g_state.velocity_samples[g_state.velocity_sample_count - 1].y = y;
        return;
    }

    if (g_state.velocity_sample_count < kVelocitySampleCapacity)
    {
        g_state.velocity_samples[g_state.velocity_sample_count++] =
            TouchSample{perf_ticks, y};
        return;
    }

    for (size_t i = 1; i < kVelocitySampleCapacity; ++i)
        g_state.velocity_samples[i - 1] = g_state.velocity_samples[i];

    g_state.velocity_samples[kVelocitySampleCapacity - 1] =
        TouchSample{perf_ticks, y};
}

float ComputeFlingVelocity(Uint64 release_perf)
{
    if (g_state.velocity_sample_count < 2)
        return 0.0f;

    const Uint64 freq = SDL_GetPerformanceFrequency();
    if (freq == 0)
        return 0.0f;

    const double inv_freq = 1.0 / static_cast<double>(freq);

    if (release_perf > g_state.last_motion_perf)
    {
        const double pause_sec =
            static_cast<double>(release_perf - g_state.last_motion_perf) * inv_freq;
        if (pause_sec > kFlingStationaryCutoffSec)
            return 0.0f;
    }

    const size_t n = g_state.velocity_sample_count;
    const Uint64 newest_perf = g_state.velocity_samples[n - 1].perf_ticks;

    size_t first_idx = n - 1;
    for (size_t i = n; i-- > 0;)
    {
        const double age_sec =
            newest_perf >= g_state.velocity_samples[i].perf_ticks
            ? static_cast<double>(newest_perf - g_state.velocity_samples[i].perf_ticks) * inv_freq
            : 0.0;

        if (age_sec <= kVelocityWindowSec)
        {
            first_idx = i;
        }
        else
        {
            break;
        }
    }

    if (first_idx >= n - 1)
        return 0.0f;

    double weighted_vel_sum = 0.0;
    double weight_sum = 0.0;
    double prev_seg_vel = 0.0;
    bool have_prev_seg = false;

    const double total_span = std::max(
        0.001,
        static_cast<double>(newest_perf - g_state.velocity_samples[first_idx].perf_ticks) * inv_freq);

    for (size_t i = first_idx + 1; i < n; ++i)
    {
        const TouchSample& a = g_state.velocity_samples[i - 1];
        const TouchSample& b = g_state.velocity_samples[i];

        if (b.perf_ticks <= a.perf_ticks)
            continue;

        const double seg_dt =
            static_cast<double>(b.perf_ticks - a.perf_ticks) * inv_freq;
        if (seg_dt < 0.0006)
            continue;

        const double seg_vel = -static_cast<double>(b.y - a.y) / seg_dt;

        // Filter out Android touch-lift micro-deceleration on the final sample.
        if (i == n - 1 &&
            have_prev_seg &&
            seg_dt < 0.014 &&
            std::fabs(seg_vel) < std::fabs(prev_seg_vel) * 0.45)
        {
            continue;
        }

        const double progress = std::clamp(
            static_cast<double>(b.perf_ticks - g_state.velocity_samples[first_idx].perf_ticks) *
                inv_freq / total_span,
            0.0,
            1.0);

        const double recency_weight = (0.30 + 1.70 * progress * progress) * seg_dt;

        weighted_vel_sum += seg_vel * recency_weight;
        weight_sum += recency_weight;
        prev_seg_vel = seg_vel;
        have_prev_seg = true;
    }

    if (weight_sum <= 0.0)
        return 0.0f;

    return static_cast<float>(weighted_vel_sum / weight_sum);
}

void StartHistoryMomentum(
    float raw_velocity_px_per_sec,
    float carried_velocity,
    Uint64 carried_time_ms,
    Uint64 release_ms)
{
    if (g_state.history_scroll == nullptr || GetMaxHistoryScroll() <= kGeometryEpsilon)
    {
        g_state.momentum_active = false;
        g_state.momentum_velocity = 0.0f;
        return;
    }

    const float dp_ratio = GetDpRatio();
    const float min_fling = kMinFlingVelocityDp * dp_ratio;
    if (std::fabs(raw_velocity_px_per_sec) < min_fling)
    {
        g_state.momentum_active = false;
        g_state.momentum_velocity = 0.0f;
        return;
    }

    // Progressive Gemini-like speed curve: 1:1 gentle -> up to 2.25x fast flick.
    const float abs_dp_vel = std::fabs(raw_velocity_px_per_sec) / dp_ratio;
    float speed_scale = 1.0f;
    if (abs_dp_vel > 500.0f)
    {
        const float t = std::min((abs_dp_vel - 500.0f) / 2700.0f, 1.0f);
        speed_scale = 1.0f + 1.25f * (t * (0.45f + 0.55f * t));
    }

    float velocity = raw_velocity_px_per_sec * speed_scale;

    // Chain momentum on consecutive flicks in the same direction.
    if (release_ms >= carried_time_ms &&
        (release_ms - carried_time_ms) <= kChainWindowMs &&
        (carried_velocity * velocity) > 0.0f)
    {
        velocity += carried_velocity * kChainBoostFactor;
    }

    const float max_fling = kHistoryMaxFlingVelocityDp * dp_ratio;
    g_state.momentum_active = true;
    g_state.momentum_pos = static_cast<double>(g_state.history_scroll->GetScrollTop());
    g_state.momentum_velocity = std::clamp(velocity, -max_fling, max_fling);
}

// -----------------------------------------------------------------------------
// Permanent storage (SDL_GetPrefPath — Android internal storage & desktop)
// -----------------------------------------------------------------------------

std::string GetStorageDirectory()
{
    char* pref = SDL_GetPrefPath("Ultron", "ObsidianWing");
    if (pref == nullptr)
        return {};

    std::string dir(pref);
    SDL_free(pref);
    return dir;
}

bool WriteExact(SDL_IOStream* stream, const void* data, size_t bytes)
{
    if (bytes == 0)
        return true;
    return SDL_WriteIO(stream, data, bytes) == bytes;
}

bool ReadExact(SDL_IOStream* stream, void* data, size_t bytes)
{
    if (bytes == 0)
        return true;
    return SDL_ReadIO(stream, data, bytes) == bytes;
}

bool WriteHistoryFile(const std::string& path)
{
    SDL_IOStream* stream = SDL_IOFromFile(path.c_str(), "wb");
    if (stream == nullptr)
        return false;

    const uint32_t version = kStorageVersion;
    const uint64_t next_id = g_state.next_session_id;
    const uint32_t session_count =
        static_cast<uint32_t>(g_state.sessions.size());

    bool ok =
        WriteExact(stream, kStorageMagic, sizeof(kStorageMagic)) &&
        WriteExact(stream, &version, sizeof(version)) &&
        WriteExact(stream, &next_id, sizeof(next_id)) &&
        WriteExact(stream, &session_count, sizeof(session_count));

    for (const ChatSession& session : g_state.sessions)
    {
        if (!ok)
            break;

        const uint64_t id = session.id;
        const uint8_t custom = session.custom_title ? 1u : 0u;
        const uint32_t title_len = static_cast<uint32_t>(session.title.size());
        const uint32_t msg_count = static_cast<uint32_t>(session.messages.size());

        ok = WriteExact(stream, &id, sizeof(id)) &&
             WriteExact(stream, &custom, sizeof(custom)) &&
             WriteExact(stream, &title_len, sizeof(title_len)) &&
             WriteExact(stream, session.title.data(), title_len) &&
             WriteExact(stream, &msg_count, sizeof(msg_count));

        for (const std::string& msg : session.messages)
        {
            if (!ok)
                break;
            const uint32_t msg_len = static_cast<uint32_t>(msg.size());
            ok = WriteExact(stream, &msg_len, sizeof(msg_len)) &&
                 WriteExact(stream, msg.data(), msg_len);
        }
    }

    const bool closed = SDL_CloseIO(stream);
    return ok && closed;
}

void SaveHistoryToDisk()
{
    const std::string dir = GetStorageDirectory();
    if (dir.empty())
        return;

    const std::string final_path = dir + kStorageFileName;
    const std::string temp_path = dir + kStorageTempName;

    if (WriteHistoryFile(temp_path))
    {
        if (std::rename(temp_path.c_str(), final_path.c_str()) != 0)
        {
            std::remove(final_path.c_str());
            if (std::rename(temp_path.c_str(), final_path.c_str()) != 0)
            {
                std::remove(temp_path.c_str());
                WriteHistoryFile(final_path);
            }
        }
    }
}

void LoadHistoryFromDisk()
{
    if (g_state.storage_loaded)
        return;

    g_state.storage_loaded = true;

    const std::string dir = GetStorageDirectory();
    if (dir.empty())
        return;

    const std::string path = dir + kStorageFileName;
    SDL_IOStream* stream = SDL_IOFromFile(path.c_str(), "rb");
    if (stream == nullptr)
    {
        SDL_ClearError();
        return;
    }

    char magic[4]{};
    uint32_t version = 0;
    uint64_t next_id = 1;
    uint32_t session_count = 0;

    bool ok =
        ReadExact(stream, magic, sizeof(magic)) &&
        std::memcmp(magic, kStorageMagic, sizeof(kStorageMagic)) == 0 &&
        ReadExact(stream, &version, sizeof(version)) &&
        version == kStorageVersion &&
        ReadExact(stream, &next_id, sizeof(next_id)) &&
        ReadExact(stream, &session_count, sizeof(session_count)) &&
        session_count <= 2000u;

    std::vector<ChatSession> loaded;
    if (ok)
        loaded.reserve(session_count);

    uint64_t max_seen_id = 0;

    for (uint32_t i = 0; ok && i < session_count; ++i)
    {
        ChatSession session{};
        uint8_t custom = 0;
        uint32_t title_len = 0;
        uint32_t msg_count = 0;

        ok = ReadExact(stream, &session.id, sizeof(session.id)) &&
             ReadExact(stream, &custom, sizeof(custom)) &&
             ReadExact(stream, &title_len, sizeof(title_len)) &&
             title_len <= 4096u;

        if (!ok)
            break;

        session.custom_title = (custom != 0u);
        session.title.resize(title_len);
        ok = ReadExact(stream, session.title.data(), title_len) &&
             ReadExact(stream, &msg_count, sizeof(msg_count)) &&
             msg_count <= 10000u;

        if (!ok)
            break;

        session.messages.reserve(msg_count);
        for (uint32_t m = 0; m < msg_count; ++m)
        {
            uint32_t msg_len = 0;
            if (!ReadExact(stream, &msg_len, sizeof(msg_len)) ||
                msg_len > 2u * 1024u * 1024u)
            {
                ok = false;
                break;
            }

            std::string msg(msg_len, '\0');
            if (!ReadExact(stream, msg.data(), msg_len))
            {
                ok = false;
                break;
            }

            session.messages.push_back(std::move(msg));
        }

        if (ok && session.id != 0)
        {
            if (session.title.empty() && !session.messages.empty())
                session.title = MakeAutoTitle(session.messages.front());

            max_seen_id = std::max(max_seen_id, session.id);
            loaded.push_back(std::move(session));
        }
    }

    SDL_CloseIO(stream);

    if (ok)
    {
        g_state.sessions = std::move(loaded);
        g_state.next_session_id = std::max(next_id, max_seen_id + 1);
        g_state.active_session_id = 0;
        g_state.list_dirty = true;
    }
}

// -----------------------------------------------------------------------------
// Panel DOM binding & automatic font-family sync from home.rml
// -----------------------------------------------------------------------------

void SyncFontFamilyFromBaseDocument()
{
    if (g_state.font_synced || g_state.panel_doc == nullptr)
        return;

    Rml::Context* context = g_state.panel_doc->GetContext();
    if (context == nullptr)
        return;

    const int doc_count = context->GetNumDocuments();
    for (int i = 0; i < doc_count; ++i)
    {
        Rml::ElementDocument* doc = context->GetDocument(i);
        if (doc == nullptr || doc == g_state.panel_doc)
            continue;

        Rml::Element* probes[] = {
            doc->GetElementById("chat-area"),
            doc->GetElementById("message-input"),
            doc
        };

        for (Rml::Element* probe : probes)
        {
            if (probe == nullptr)
                continue;

            if (const Rml::Property* prop = probe->GetProperty("font-family"))
            {
                const Rml::String family = prop->ToString();
                if (!family.empty())
                {
                    g_state.panel_doc->SetProperty("font-family", family);
                    if (g_state.rename_input != nullptr)
                        g_state.rename_input->SetProperty("font-family", family);
                    g_state.font_synced = true;
                    return;
                }
            }
        }
    }
}

bool BindPanelDocument(Rml::ElementDocument* doc)
{
    if (doc == nullptr)
        return false;

    Rml::Element* panel = doc->GetElementById(kPanelElementId);
    Rml::Element* scroll = doc->GetElementById(kHistoryScrollId);
    Rml::Element* list = doc->GetElementById(kHistoryListId);
    Rml::Element* vault = doc->GetElementById(kIconVaultId);
    Rml::Element* actions = doc->GetElementById(kRowActionsId);
    Rml::Element* btn_rename = doc->GetElementById(kActionRenameId);
    Rml::Element* btn_delete = doc->GetElementById(kActionDeleteId);
    Rml::Element* rename_bar = doc->GetElementById(kRenameBarId);
    Rml::Element* rename_in = doc->GetElementById(kRenameInputId);
    Rml::Element* rename_ok = doc->GetElementById(kRenameConfirmId);
    Rml::Element* rename_cancel = doc->GetElementById(kRenameCancelId);

    if (panel == nullptr || scroll == nullptr || list == nullptr ||
        vault == nullptr || actions == nullptr || btn_rename == nullptr ||
        btn_delete == nullptr || rename_bar == nullptr ||
        rename_in == nullptr || rename_in->GetTagName() != "input" ||
        rename_ok == nullptr || rename_cancel == nullptr)
    {
        return false;
    }

    g_state.panel_doc = doc;
    g_state.panel_el = panel;
    g_state.history_scroll = scroll;
    g_state.history_list = list;
    g_state.icon_vault = vault;
    g_state.row_actions = actions;
    g_state.action_rename = btn_rename;
    g_state.action_delete = btn_delete;
    g_state.rename_bar = rename_bar;
    g_state.rename_input =
        static_cast<Rml::ElementFormControlInput*>(rename_in);
    g_state.rename_confirm = rename_ok;
    g_state.rename_cancel = rename_cancel;

    SyncFontFamilyFromBaseDocument();
    HideNativeScrollbars(g_state.history_scroll);
    return true;
}

// -----------------------------------------------------------------------------
// Session management & history DOM rendering
// -----------------------------------------------------------------------------

ChatSession* FindSessionById(uint64_t id)
{
    if (id == 0)
        return nullptr;

    for (ChatSession& session : g_state.sessions)
    {
        if (session.id == id)
            return &session;
    }
    return nullptr;
}

Rml::Element* FindRowElement(uint64_t session_id)
{
    for (const RowBinding& binding : g_state.row_bindings)
    {
        if (binding.session_id == session_id)
            return binding.element;
    }
    return nullptr;
}

uint64_t FindSessionAtPoint(float x, float y)
{
    if (g_state.history_scroll == nullptr ||
        !IsPointInsideElement(g_state.history_scroll, x, y, 0.0f))
    {
        return 0;
    }

    const Rml::Vector2f point{x, y};
    for (const RowBinding& binding : g_state.row_bindings)
    {
        if (binding.element != nullptr &&
            binding.element->IsPointWithinElement(point))
        {
            return binding.session_id;
        }
    }
    return 0;
}

void ParkRowActionsInVault()
{
    if (g_state.row_actions == nullptr || g_state.icon_vault == nullptr)
        return;

    Rml::Element* parent = g_state.row_actions->GetParentNode();
    if (parent != nullptr && parent != g_state.icon_vault)
    {
        Rml::ElementPtr detached = parent->RemoveChild(g_state.row_actions);
        if (detached != nullptr)
            g_state.icon_vault->AppendChild(std::move(detached));
    }
}

void HideRowActions()
{
    if (g_state.action_session_id != 0)
    {
        if (Rml::Element* row = FindRowElement(g_state.action_session_id))
            row->SetClass("actions-open", false);
        g_state.action_session_id = 0;
    }

    ParkRowActionsInVault();

    if (g_state.panel_doc != nullptr)
    {
        g_state.panel_doc->UpdateDocument();
        HideNativeScrollbars(g_state.history_scroll);
    }
}

void OpenRowActions(uint64_t session_id)
{
    if (session_id == 0 ||
        g_state.panel_doc == nullptr ||
        g_state.row_actions == nullptr)
    {
        return;
    }

    if (g_state.rename_active)
        CancelRename(true);

    if (g_state.action_session_id != 0 &&
        g_state.action_session_id != session_id)
    {
        if (Rml::Element* prev = FindRowElement(g_state.action_session_id))
            prev->SetClass("actions-open", false);
    }

    Rml::Element* row = FindRowElement(session_id);
    if (row == nullptr)
    {
        HideRowActions();
        return;
    }

    Rml::Element* current_parent = g_state.row_actions->GetParentNode();
    if (current_parent != row && current_parent != nullptr)
    {
        Rml::ElementPtr detached = current_parent->RemoveChild(g_state.row_actions);
        if (detached != nullptr)
            row->AppendChild(std::move(detached));
    }

    row->SetClass("actions-open", true);
    g_state.action_session_id = session_id;
    g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;

    g_state.panel_doc->UpdateDocument();
    HideNativeScrollbars(g_state.history_scroll);
}

void BeginRename(uint64_t session_id)
{
    ChatSession* session = FindSessionById(session_id);
    if (session == nullptr ||
        g_state.panel_doc == nullptr ||
        g_state.rename_bar == nullptr ||
        g_state.rename_input == nullptr)
    {
        return;
    }

    HideRowActions();
    SyncFontFamilyFromBaseDocument();

    g_state.rename_active = true;
    g_state.rename_session_id = session_id;
    g_state.rename_bar->SetClass("hidden", false);

    if (SDL_Window* window = SDL_GetKeyboardFocus())
        SDL_ClearComposition(window);

    g_state.rename_input->SetValue(session->title);
    g_state.panel_doc->UpdateDocument();

    if (Rml::Context* context = g_state.panel_doc->GetContext())
    {
        if (context->GetFocusElement() == g_state.rename_input)
            g_state.rename_input->Blur();
    }

    g_state.rename_input->Focus();
    const int end_pos = static_cast<int>(session->title.size());
    g_state.rename_input->SetSelectionRange(end_pos, end_pos);
    g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
}

void CancelRename(bool dismiss_keyboard)
{
    if (!g_state.rename_active)
        return;

    g_state.rename_active = false;
    g_state.rename_session_id = 0;

    if (g_state.rename_bar != nullptr)
        g_state.rename_bar->SetClass("hidden", true);

    if (dismiss_keyboard)
        DismissRenameKeyboard();

    if (g_state.panel_doc != nullptr)
        g_state.panel_doc->UpdateDocument();
}

void CommitRename()
{
    if (!g_state.rename_active || g_state.rename_input == nullptr)
        return;

    const uint64_t target_id = g_state.rename_session_id;
    const Rml::String raw_value = g_state.rename_input->GetValue();
    const std::string new_title =
        TrimWhitespace(std::string_view(raw_value.c_str(), raw_value.size()));

    if (!new_title.empty())
    {
        if (ChatSession* session = FindSessionById(target_id))
        {
            session->title = new_title;
            session->custom_title = true;
            SaveHistoryToDisk();
            g_state.list_dirty = true;
        }
    }

    CancelRename(true);
    RebuildHistoryList(false);
    g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
}

void DeleteSession(uint64_t session_id)
{
    if (session_id == 0)
        return;

    HideRowActions();
    if (g_state.rename_active && g_state.rename_session_id == session_id)
        CancelRename(true);

    const size_t before = g_state.sessions.size();
    std::erase_if(
        g_state.sessions,
        [session_id](const ChatSession& s) { return s.id == session_id; });

    if (g_state.sessions.size() == before)
        return;

    if (g_state.active_session_id == session_id)
    {
        g_state.active_session_id = 0;
        UltronChat_LoadMessages(nullptr, 0);
    }

    SaveHistoryToDisk();
    g_state.list_dirty = true;
    RebuildHistoryList(false);
    g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
}

void OpenSession(uint64_t session_id)
{
    size_t found_index = g_state.sessions.size();
    for (size_t i = 0; i < g_state.sessions.size(); ++i)
    {
        if (g_state.sessions[i].id == session_id)
        {
            found_index = i;
            break;
        }
    }

    if (found_index >= g_state.sessions.size())
        return;

    HideRowActions();
    if (g_state.rename_active)
        CancelRename(true);

    // Promote the newly active chat to the top of the history list and persist.
    if (found_index > 0)
    {
        ChatSession promoted = std::move(g_state.sessions[found_index]);
        g_state.sessions.erase(
            g_state.sessions.begin() + static_cast<std::ptrdiff_t>(found_index));
        g_state.sessions.insert(g_state.sessions.begin(), std::move(promoted));
        SaveHistoryToDisk();
    }

    const ChatSession& active_session = g_state.sessions.front();
    g_state.active_session_id = active_session.id;

    std::vector<const char*> ptrs;
    ptrs.reserve(active_session.messages.size());
    for (const std::string& msg : active_session.messages)
        ptrs.push_back(msg.c_str());

    UltronChat_LoadMessages(
        ptrs.empty() ? nullptr : ptrs.data(),
        ptrs.size());

    // Rebuild immediately with scroll pinned at top so active dot sits at row 1.
    RebuildHistoryList(true);
    RequestClose();
}

void RebuildHistoryList(bool reset_scroll_to_top)
{
    if (g_state.panel_doc == nullptr || g_state.history_list == nullptr)
        return;

    SyncFontFamilyFromBaseDocument();

    const float saved_scroll =
        (!reset_scroll_to_top && g_state.history_scroll != nullptr)
        ? g_state.history_scroll->GetScrollTop()
        : 0.0f;

    const uint64_t keep_actions_id = g_state.action_session_id;

    // Detach pre-parsed inline SVG actions into vault BEFORE clearing rows.
    ParkRowActionsInVault();

    while (g_state.history_list->GetNumChildren(false) > 0)
    {
        g_state.history_list->RemoveChild(
            g_state.history_list->GetChild(0));
    }
    g_state.row_bindings.clear();

    Rml::Element* actions_target_row = nullptr;

    for (const ChatSession& session : g_state.sessions)
    {
        Rml::ElementPtr row = g_state.panel_doc->CreateElement("div");
        if (row == nullptr)
            continue;

        const bool is_active = (session.id == g_state.active_session_id);
        row->SetClass("history-item", true);
        if (is_active)
            row->SetClass("active", true);

        // Perfectly circular SVG status dot (solid glowing on active, hollow ring otherwise)
        Rml::Element* dot_raw = nullptr;
        Rml::ElementPtr dot_div = g_state.panel_doc->CreateElement("div");
        if (dot_div != nullptr)
        {
            dot_div->SetClass("history-dot", true);
            dot_raw = dot_div.get();
            row->AppendChild(std::move(dot_div));
        }

        Rml::ElementPtr title_div = g_state.panel_doc->CreateElement("div");
        if (title_div != nullptr)
        {
            title_div->SetClass("history-title", true);
            if (Rml::ElementPtr text_node =
                    g_state.panel_doc->CreateTextNode(session.title))
            {
                title_div->AppendChild(std::move(text_node));
            }
            row->AppendChild(std::move(title_div));
        }

        Rml::Element* appended =
            g_state.history_list->AppendChild(std::move(row));

        if (appended != nullptr)
        {
            if (dot_raw != nullptr)
            {
                dot_raw->SetInnerRML(
                    is_active ? kActiveDotSvg : kInactiveDotSvg);
            }

            g_state.row_bindings.push_back(RowBinding{session.id, appended});
            if (session.id == keep_actions_id)
                actions_target_row = appended;
        }
    }

    if (actions_target_row != nullptr && g_state.row_actions != nullptr)
    {
        if (Rml::Element* parent = g_state.row_actions->GetParentNode())
        {
            Rml::ElementPtr detached = parent->RemoveChild(g_state.row_actions);
            if (detached != nullptr)
            {
                actions_target_row->AppendChild(std::move(detached));
                actions_target_row->SetClass("actions-open", true);
            }
        }
    }
    else
    {
        g_state.action_session_id = 0;
    }

    g_state.list_dirty = false;
    g_state.scroll_reset_pending = false;
    g_state.panel_doc->UpdateDocument();
    HideNativeScrollbars(g_state.history_scroll);

    if (g_state.history_scroll != nullptr)
    {
        const float target_scroll =
            reset_scroll_to_top
            ? 0.0f
            : std::clamp(saved_scroll, 0.0f, GetMaxHistoryScroll());
        g_state.history_scroll->SetScrollTop(target_scroll);
    }
}

// -----------------------------------------------------------------------------
// Callbacks invoked by home.cpp
// -----------------------------------------------------------------------------

void OnChatMessagesChanged(const char* const* messages, size_t count)
{
    LoadHistoryFromDisk();

    if (messages == nullptr || count == 0)
        return;

    std::vector<std::string> copied;
    copied.reserve(count);
    for (size_t i = 0; i < count; ++i)
    {
        if (messages[i] != nullptr && messages[i][0] != '\0')
            copied.emplace_back(messages[i]);
    }

    if (copied.empty())
        return;

    size_t existing_index = g_state.sessions.size();
    if (g_state.active_session_id != 0)
    {
        for (size_t i = 0; i < g_state.sessions.size(); ++i)
        {
            if (g_state.sessions[i].id == g_state.active_session_id)
            {
                existing_index = i;
                break;
            }
        }
    }

    if (existing_index < g_state.sessions.size())
    {
        ChatSession session = std::move(g_state.sessions[existing_index]);
        g_state.sessions.erase(
            g_state.sessions.begin() + static_cast<std::ptrdiff_t>(existing_index));

        session.messages = std::move(copied);
        if (!session.custom_title)
            session.title = MakeAutoTitle(session.messages.front());

        g_state.sessions.insert(g_state.sessions.begin(), std::move(session));
    }
    else
    {
        ChatSession session{};
        session.id = g_state.next_session_id++;
        session.title = MakeAutoTitle(copied.front());
        session.custom_title = false;
        session.messages = std::move(copied);

        g_state.active_session_id = session.id;
        g_state.sessions.insert(g_state.sessions.begin(), std::move(session));
    }

    SaveHistoryToDisk();
    g_state.list_dirty = true;
    g_state.scroll_reset_pending = true;

    if (g_state.phase == PanelPhase::Open)
        RebuildHistoryList(true);
}

void OnNewChatRequested()
{
    LoadHistoryFromDisk();

    // Keep previous session saved in history; next sent message starts a new entry.
    g_state.active_session_id = 0;
    g_state.list_dirty = true;

    if (g_state.phase == PanelPhase::Open)
        RebuildHistoryList(false);
}

void EnsureHistoryCallbacksBound()
{
    if (!g_state.callbacks_bound)
    {
        UltronChat_SetHistoryCallbacks(
            &OnChatMessagesChanged,
            &OnNewChatRequested);
        g_state.callbacks_bound = true;
    }
}

// -----------------------------------------------------------------------------
// Panel open / close lifecycle
// -----------------------------------------------------------------------------

void SyncExternalHide()
{
    if (g_state.using_overlay &&
        g_state.phase != PanelPhase::Hidden &&
        !Ultron_IsOverlayElementActive(kPanelElementId))
    {
        if (g_state.rename_active)
            CancelRename(false);
        HideRowActions();

        g_state.phase = PanelPhase::Hidden;
        g_state.using_overlay = false;
        g_state.open_wait_frames = 0;
        g_state.close_start_ms = 0;
        g_state.momentum_active = false;
        g_state.momentum_velocity = 0.0f;
        g_state.ClearCarriedMomentum();
    }
}

void FinishClose()
{
    const bool was_overlay = g_state.using_overlay;

    if (g_state.rename_active)
        CancelRename(true);
    HideRowActions();

    g_state.phase = PanelPhase::Hidden;
    g_state.using_overlay = false;
    g_state.open_wait_frames = 0;
    g_state.close_start_ms = 0;
    g_state.momentum_active = false;
    g_state.momentum_velocity = 0.0f;
    g_state.ClearCarriedMomentum();

    if (was_overlay)
        Ultron_HideOverlayByElement(kPanelElementId);
}

bool RequestOpen()
{
    if (UltronSelection_IsActive())
        return false;

    SyncExternalHide();
    LoadHistoryFromDisk();

    // Re-open smoothly if user swiped right while the panel was still closing.
    if (g_state.phase == PanelPhase::Closing)
    {
        if (Ultron_SetElementClass(kPanelElementId, kClosedClass, false))
        {
            if (g_state.list_dirty)
                RebuildHistoryList(g_state.scroll_reset_pending);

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

    if (Ultron_ShowOverlayByElement(kPanelElementId))
    {
        Ultron_SetElementClass(kPanelElementId, kClosedClass, true);

        if (g_state.list_dirty)
            RebuildHistoryList(g_state.scroll_reset_pending);

        g_state.using_overlay = true;
        g_state.phase = PanelPhase::OpeningWaitFrame;
        g_state.open_wait_frames = 1;
        g_state.close_start_ms = 0;
        g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;
        return true;
    }

    if (Ultron_SetElementClass(kPanelElementId, kClosedClass, false))
    {
        if (g_state.list_dirty)
            RebuildHistoryList(g_state.scroll_reset_pending);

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

    if (g_state.rename_active)
        CancelRename(true);
    HideRowActions();

    g_state.momentum_active = false;
    g_state.momentum_velocity = 0.0f;
    g_state.ClearCarriedMomentum();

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

// -----------------------------------------------------------------------------
// Horizontal swipe evaluation
// -----------------------------------------------------------------------------

bool TryEvaluateSwipe(float current_x, float current_y, bool is_release)
{
    if (g_state.rename_active)
        return false;

    if (g_state.phase == PanelPhase::Hidden && UltronSelection_IsActive())
    {
        g_state.ResetGesture();
        return false;
    }

    const float dx = current_x - g_state.start_x;
    const float dy = current_y - g_state.start_y;
    const float abs_dx = std::abs(dx);
    const float abs_dy = std::abs(dy);

    if (!is_release &&
        abs_dy >= kVerticalCancelY &&
        abs_dy > abs_dx * kHorizontalDominance)
    {
        if (g_state.phase == PanelPhase::Hidden)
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

// -----------------------------------------------------------------------------
// SDL input handler (priority 100 — runs before selection.cpp, home.cpp, RmlUi)
// -----------------------------------------------------------------------------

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
            if (g_state.phase == PanelPhase::Hidden)
                return false;

            const bool is_top =
                !g_state.using_overlay || Ultron_IsTopOverlayElement(kPanelElementId);

            if (!is_top)
                return false;

            if (g_state.rename_active &&
                (event->key.key == SDLK_RETURN ||
                 event->key.key == SDLK_KP_ENTER) &&
                !event->key.repeat)
            {
                CommitRename();
                return true;
            }

            if (event->key.key == SDLK_AC_BACK && !event->key.repeat)
            {
                if (g_state.rename_active)
                {
                    CancelRename(true);
                    return true;
                }

                if (g_state.action_session_id != 0)
                {
                    HideRowActions();
                    return true;
                }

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
                return g_state.phase != PanelPhase::Hidden;
            }

            if (g_state.multi_touch_blocked)
                return g_state.phase != PanelPhase::Hidden;

            // Yield completely while text selection / handle dragging is active
            if (g_state.phase == PanelPhase::Hidden && UltronSelection_IsActive())
            {
                g_state.ResetGesture();
                return false;
            }

            const Uint64 now_ms = SDL_GetTicks();
            const Uint64 now_perf = SDL_GetPerformanceCounter();
            g_state.tracked_finger = key;
            g_state.tracking = true;
            g_state.triggered = false;
            g_state.is_scrolling_history = false;
            g_state.touch_moved = false;
            g_state.caught_momentum = false;
            g_state.smoothed_drag_y = 0.0f;
            g_state.have_smoothed_drag_y = false;
            g_state.lp_pending = false;
            g_state.lp_triggered = false;
            g_state.lp_session_id = 0;
            g_state.start_x = event->tfinger.x;
            g_state.start_y = event->tfinger.y;
            g_state.start_ms = now_ms;
            g_state.last_motion_perf = now_perf;
            g_state.velocity_sample_count = 0;

            // Hidden / animating-out: observe passively so home.cpp & selection.cpp work normally.
            if (g_state.phase != PanelPhase::Open)
            {
                g_state.touch_mode = PanelTouchMode::SwipeOnly;
                return false;
            }

            Rml::Context* context =
                g_state.panel_doc != nullptr
                ? g_state.panel_doc->GetContext()
                : nullptr;

            if (context == nullptr)
            {
                g_state.touch_mode = PanelTouchMode::SwipeOnly;
                return true;
            }

            const Rml::Vector2i dims = context->GetDimensions();
            const float px = event->tfinger.x * static_cast<float>(dims.x);
            const float py = event->tfinger.y * static_cast<float>(dims.y);
            const float dp_ratio = GetDpRatio();
            const float btn_pad = 8.0f * dp_ratio;

            g_state.start_px_x = px;
            g_state.start_px_y = py;

            // 1. Rename mode active in top half of panel
            if (g_state.rename_active)
            {
                if (IsPointInsideElement(g_state.rename_confirm, px, py, btn_pad))
                {
                    g_state.touch_mode = PanelTouchMode::RenameConfirm;
                }
                else if (IsPointInsideElement(g_state.rename_cancel, px, py, btn_pad))
                {
                    g_state.touch_mode = PanelTouchMode::RenameCancel;
                }
                else if (IsPointInsideElement(g_state.rename_input, px, py, 4.0f * dp_ratio))
                {
                    g_state.touch_mode = PanelTouchMode::RenameInput;
                }
                else
                {
                    g_state.touch_mode = PanelTouchMode::RenameGuard;
                }
                return true;
            }

            // 2. Visible Rename / Delete SVG buttons on the long-pressed row
            if (g_state.action_session_id != 0)
            {
                if (IsPointInsideElement(g_state.action_rename, px, py, btn_pad))
                {
                    g_state.touch_mode = PanelTouchMode::ActionRename;
                    return true;
                }
                if (IsPointInsideElement(g_state.action_delete, px, py, btn_pad))
                {
                    g_state.touch_mode = PanelTouchMode::ActionDelete;
                    return true;
                }
            }

            // 3. Touch inside #history-scroll (bottom 50% of panel)
            if (IsPointInsideElement(g_state.history_scroll, px, py, 0.0f))
            {
                const bool was_gliding =
                    g_state.momentum_active &&
                    std::fabs(g_state.momentum_velocity) > 70.0f * dp_ratio;

                if (was_gliding)
                {
                    g_state.carried_velocity = g_state.momentum_velocity;
                    g_state.carried_time_ms = now_ms;
                }
                else
                {
                    g_state.ClearCarriedMomentum();
                }

                g_state.momentum_active = false;
                g_state.momentum_velocity = 0.0f;

                g_state.touch_mode = PanelTouchMode::HistoryList;
                g_state.caught_momentum = was_gliding;
                g_state.start_scroll_top = g_state.history_scroll->GetScrollTop();
                g_state.smoothed_drag_y = py;
                g_state.have_smoothed_drag_y = false;
                PushVelocitySample(now_perf, py);

                if (!was_gliding && g_state.action_session_id == 0)
                {
                    const uint64_t hit_id = FindSessionAtPoint(px, py);
                    if (hit_id != 0)
                    {
                        g_state.lp_pending = true;
                        g_state.lp_session_id = hit_id;
                        g_state.lp_start_ms = now_ms;
                    }
                }

                return true;
            }

            // 4. Top 50% of panel or right backdrop
            g_state.ClearCarriedMomentum();
            g_state.touch_mode = PanelTouchMode::SwipeOnly;
            return true;
        }

        case SDL_EVENT_FINGER_MOTION:
        {
            if (g_state.phase == PanelPhase::Hidden && UltronSelection_IsActive())
            {
                g_state.ResetGesture();
                return false;
            }

            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};

            if (!g_state.tracking || g_state.multi_touch_blocked ||
                key != g_state.tracked_finger)
            {
                return g_state.phase == PanelPhase::Open;
            }

            if (g_state.triggered || g_state.lp_triggered)
                return true;

            if (g_state.touch_mode == PanelTouchMode::ActionRename ||
                g_state.touch_mode == PanelTouchMode::ActionDelete ||
                g_state.touch_mode == PanelTouchMode::RenameConfirm ||
                g_state.touch_mode == PanelTouchMode::RenameCancel ||
                g_state.touch_mode == PanelTouchMode::RenameInput ||
                g_state.touch_mode == PanelTouchMode::RenameGuard)
            {
                return true;
            }

            // History list: silky vertical scroll + horizontal left-swipe close
            if (g_state.phase == PanelPhase::Open &&
                g_state.touch_mode == PanelTouchMode::HistoryList &&
                g_state.panel_doc != nullptr &&
                g_state.history_scroll != nullptr)
            {
                Rml::Context* context = g_state.panel_doc->GetContext();
                if (context == nullptr)
                    return true;

                const Rml::Vector2i dims = context->GetDimensions();
                const float px = event->tfinger.x * static_cast<float>(dims.x);
                const float py = event->tfinger.y * static_cast<float>(dims.y);
                const Uint64 now_perf = SDL_GetPerformanceCounter();

                g_state.last_motion_perf = now_perf;
                PushVelocitySample(now_perf, py);

                const float drag_thresh = std::max(5.5f, kHistoryDragThresholdDp * GetDpRatio());
                const float dx_px = px - g_state.start_px_x;
                const float dy_px = py - g_state.start_px_y;
                const float max_scroll = GetMaxHistoryScroll();

                if (!g_state.is_scrolling_history)
                {
                    if (std::fabs(dx_px) >= drag_thresh ||
                        std::fabs(dy_px) >= drag_thresh)
                    {
                        g_state.touch_moved = true;
                        g_state.lp_pending = false;
                    }

                    // Horizontal left-swipe closes panel cleanly.
                    if (TryEvaluateSwipe(event->tfinger.x, event->tfinger.y, false))
                        return true;

                    // Vertical drag scrolls history list.
                    if (max_scroll > kGeometryEpsilon &&
                        std::fabs(dy_px) >= drag_thresh &&
                        std::fabs(dy_px) >= std::fabs(dx_px))
                    {
                        g_state.is_scrolling_history = true;
                        g_state.lp_pending = false;
                        g_state.start_px_y = py;
                        g_state.smoothed_drag_y = py;
                        g_state.have_smoothed_drag_y = true;
                        g_state.start_scroll_top =
                            g_state.history_scroll->GetScrollTop();
                    }

                    return true;
                }

                if (max_scroll > kGeometryEpsilon)
                {
                    // Ultra-light capacitive jitter filter for silky 1:1 tracking.
                    g_state.smoothed_drag_y =
                        g_state.have_smoothed_drag_y
                        ? (g_state.smoothed_drag_y * 0.16f + py * 0.84f)
                        : py;
                    g_state.have_smoothed_drag_y = true;

                    const float delta_y = g_state.smoothed_drag_y - g_state.start_px_y;
                    const float target_scroll = std::clamp(
                        g_state.start_scroll_top - delta_y,
                        0.0f,
                        max_scroll);
                    g_state.history_scroll->SetScrollTop(target_scroll);
                }

                return true;
            }

            if (TryEvaluateSwipe(event->tfinger.x, event->tfinger.y, false))
                return true;

            return g_state.phase == PanelPhase::Open;
        }

        case SDL_EVENT_FINGER_UP:
        {
            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};
            const bool was_open = (g_state.phase == PanelPhase::Open);
            bool handled = false;

            if (g_state.phase == PanelPhase::Hidden && UltronSelection_IsActive())
            {
                std::erase(g_state.active_fingers, key);
                g_state.ResetGesture();
                if (g_state.active_fingers.empty())
                    g_state.multi_touch_blocked = false;
                return false;
            }

            if (g_state.tracking && !g_state.multi_touch_blocked &&
                key == g_state.tracked_finger)
            {
                const PanelTouchMode mode = g_state.touch_mode;
                const bool was_triggered = g_state.triggered;
                const bool was_lp = g_state.lp_triggered;
                const bool was_scrolling = g_state.is_scrolling_history;
                const bool was_moved = g_state.touch_moved;
                const bool was_catching = g_state.caught_momentum;
                const float tap_x = g_state.start_px_x;
                const float tap_y = g_state.start_px_y;
                const float start_norm_x = g_state.start_x;
                const float start_norm_y = g_state.start_y;
                const Uint64 now_ms = SDL_GetTicks();
                const Uint64 now_perf = SDL_GetPerformanceCounter();
                const float carried_vel = g_state.carried_velocity;
                const Uint64 carried_ms = g_state.carried_time_ms;
                g_state.ClearCarriedMomentum();

                const float fling_vel =
                    was_scrolling ? ComputeFlingVelocity(now_perf) : 0.0f;

                Rml::Context* context =
                    g_state.panel_doc != nullptr
                    ? g_state.panel_doc->GetContext()
                    : nullptr;

                float up_px = tap_x;
                float up_py = tap_y;
                if (context != nullptr)
                {
                    const Rml::Vector2i dims = context->GetDimensions();
                    up_px = event->tfinger.x * static_cast<float>(dims.x);
                    up_py = event->tfinger.y * static_cast<float>(dims.y);
                }

                const float dp_ratio = GetDpRatio();
                const float release_pad = 14.0f * dp_ratio;

                if (!was_triggered && !was_lp)
                {
                    if (mode == PanelTouchMode::RenameConfirm)
                    {
                        if (IsPointInsideElement(
                                g_state.rename_confirm, up_px, up_py, release_pad))
                        {
                            CommitRename();
                        }
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::RenameCancel)
                    {
                        if (IsPointInsideElement(
                                g_state.rename_cancel, up_px, up_py, release_pad))
                        {
                            CancelRename(true);
                        }
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::RenameInput)
                    {
                        if (context != nullptr && g_state.rename_input != nullptr)
                        {
                            const Rml::Vector2f pos =
                                g_state.rename_input->GetAbsoluteOffset(Rml::BoxArea::Content);
                            const Rml::Vector2f sz =
                                g_state.rename_input->GetBox().GetSize(Rml::BoxArea::Content);
                            const float cx =
                                sz.x > 2.0f
                                ? std::clamp(tap_x, pos.x + 1.0f, pos.x + sz.x - 1.0f)
                                : tap_x;
                            const float cy =
                                sz.y > 2.0f
                                ? std::clamp(tap_y, pos.y + 1.0f, pos.y + sz.y - 1.0f)
                                : tap_y;

                            context->ProcessMouseMove(
                                static_cast<int>(std::round(cx)),
                                static_cast<int>(std::round(cy)),
                                0);
                            context->ProcessMouseButtonDown(0, 0);
                            context->ProcessMouseButtonUp(0, 0);

                            if (SDL_Window* window = SDL_GetKeyboardFocus();
                                window != nullptr &&
                                !SDL_ScreenKeyboardShown(window) &&
                                context->GetFocusElement() == g_state.rename_input)
                            {
                                g_state.rename_input->Blur();
                            }

                            if (context->GetFocusElement() != g_state.rename_input)
                                g_state.rename_input->Focus();
                        }
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::RenameGuard)
                    {
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::ActionRename)
                    {
                        if (g_state.action_session_id != 0 &&
                            IsPointInsideElement(
                                g_state.action_rename, up_px, up_py, release_pad))
                        {
                            BeginRename(g_state.action_session_id);
                        }
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::ActionDelete)
                    {
                        if (g_state.action_session_id != 0 &&
                            IsPointInsideElement(
                                g_state.action_delete, up_px, up_py, release_pad))
                        {
                            DeleteSession(g_state.action_session_id);
                        }
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::HistoryList)
                    {
                        if (was_scrolling)
                        {
                            StartHistoryMomentum(
                                fling_vel,
                                carried_vel,
                                carried_ms,
                                now_ms);
                        }
                        else if (!TryEvaluateSwipe(
                                     event->tfinger.x, event->tfinger.y, true) &&
                                 !was_moved && !was_catching)
                        {
                            if (g_state.action_session_id != 0)
                            {
                                HideRowActions();
                            }
                            else
                            {
                                const uint64_t tapped_id =
                                    FindSessionAtPoint(tap_x, tap_y);
                                if (tapped_id != 0)
                                    OpenSession(tapped_id);
                            }
                        }
                        handled = true;
                    }
                    else
                    {
                        handled = TryEvaluateSwipe(
                            event->tfinger.x, event->tfinger.y, true);

                        if (!handled && was_open)
                        {
                            const float dx = std::abs(event->tfinger.x - start_norm_x);
                            const float dy = std::abs(event->tfinger.y - start_norm_y);
                            if (dx <= kBackdropTapMaxMove && dy <= kBackdropTapMaxMove)
                            {
                                if (g_state.action_session_id != 0)
                                {
                                    HideRowActions();
                                    handled = true;
                                }
                                else if (start_norm_x > kPanelRightEdgeNorm &&
                                         event->tfinger.x > kPanelRightEdgeNorm)
                                {
                                    handled = RequestClose();
                                }
                            }
                        }
                    }
                }
                else
                {
                    handled = true;
                }
            }

            std::erase(g_state.active_fingers, key);
            if (key == g_state.tracked_finger)
                g_state.ResetGesture();

            if (g_state.active_fingers.empty())
                g_state.multi_touch_blocked = false;

            return handled || was_open;
        }

        case SDL_EVENT_FINGER_CANCELED:
        {
            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};
            std::erase(g_state.active_fingers, key);

            if (key == g_state.tracked_finger)
            {
                g_state.ResetGesture();
                g_state.ClearCarriedMomentum();
            }

            if (g_state.active_fingers.empty())
                g_state.multi_touch_blocked = false;

            return g_state.phase == PanelPhase::Open;
        }

        default:
            return false;
    }
}

// -----------------------------------------------------------------------------
// Per-frame tick: open animation frame, close fallback, long-press, momentum
// -----------------------------------------------------------------------------

void OnFrame(float fallback_dt, Uint64 now_ms, void*)
{
    EnsureHistoryCallbacksBound();
    LoadHistoryFromDisk();
    SyncExternalHide();

    const Uint64 now_perf = SDL_GetPerformanceCounter();
    const Uint64 freq = SDL_GetPerformanceFrequency();

    double dt = static_cast<double>(std::clamp(fallback_dt, 0.0f, 0.05f));
    if (g_state.last_frame_perf != 0 && now_perf > g_state.last_frame_perf && freq > 0)
    {
        const double measured =
            static_cast<double>(now_perf - g_state.last_frame_perf) /
            static_cast<double>(freq);
        if (measured > 0.0 && measured <= 0.12)
        {
            dt = std::clamp(measured, 0.0005, 0.05);
        }
    }
    g_state.last_frame_perf = now_perf;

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
        return;
    }

    if (g_state.phase != PanelPhase::Open)
        return;

    // 1. Long-press detection on a history item (600ms hold -> Rename/Delete symbols)
    if (g_state.lp_pending &&
        g_state.tracking &&
        g_state.touch_mode == PanelTouchMode::HistoryList &&
        !g_state.is_scrolling_history &&
        !g_state.touch_moved &&
        g_state.lp_session_id != 0)
    {
        if (now_ms >= g_state.lp_start_ms &&
            (now_ms - g_state.lp_start_ms) >= kHistoryLongPressMs)
        {
            const uint64_t target_id = g_state.lp_session_id;
            g_state.lp_pending = false;
            g_state.lp_triggered = true;
            OpenRowActions(target_id);
        }
    }

    // 2. Silky dynamic-friction momentum scroll inside #history-scroll
    if (g_state.momentum_active && g_state.history_scroll != nullptr)
    {
        const float max_scroll = GetMaxHistoryScroll();
        if (max_scroll <= kGeometryEpsilon)
        {
            g_state.history_scroll->SetScrollTop(0.0f);
            g_state.momentum_active = false;
            g_state.momentum_velocity = 0.0f;
            return;
        }

        const float dp_ratio = GetDpRatio();
        const float speed_dp = std::fabs(g_state.momentum_velocity) / dp_ratio;
        const float high_t = std::clamp(speed_dp / kFrictionBlendSpeedDp, 0.0f, 1.0f);
        const float smooth_t = high_t * high_t * (3.0f - 2.0f * high_t);
        const double friction = static_cast<double>(
            kFrictionLowSpeed + (kFrictionHighSpeed - kFrictionLowSpeed) * smooth_t);

        const double decay = std::exp(-friction * dt);
        const double delta =
            static_cast<double>(g_state.momentum_velocity) * (1.0 - decay) / friction;

        g_state.momentum_pos += delta;
        g_state.momentum_velocity =
            static_cast<float>(static_cast<double>(g_state.momentum_velocity) * decay);

        bool hit_edge = false;
        if (g_state.momentum_pos <= 0.0)
        {
            g_state.momentum_pos = 0.0;
            hit_edge = true;
        }
        else if (g_state.momentum_pos >= static_cast<double>(max_scroll))
        {
            g_state.momentum_pos = static_cast<double>(max_scroll);
            hit_edge = true;
        }

        g_state.history_scroll->SetScrollTop(static_cast<float>(g_state.momentum_pos));

        const float stop_threshold = kStopVelocityDp * dp_ratio;
        if (hit_edge || std::fabs(g_state.momentum_velocity) < stop_threshold)
        {
            g_state.momentum_active = false;
            g_state.momentum_velocity = 0.0f;
        }
    }
}

// -----------------------------------------------------------------------------
// RmlUi event handlers (load, click fallback, transitionend)
// -----------------------------------------------------------------------------

bool IsDescendantOf(Rml::Element* element, Rml::Element* ancestor)
{
    while (element != nullptr)
    {
        if (element == ancestor)
            return true;
        element = element->GetParentNode();
    }
    return false;
}

bool OnRmlLoad(Rml::Event* event, void*)
{
    if (event == nullptr)
        return false;

    Rml::Element* target = event->GetTargetElement();
    if (target == nullptr)
        return false;

    Rml::ElementDocument* doc = target->GetOwnerDocument();
    if (doc != nullptr && doc->GetElementById(kPanelElementId) != nullptr)
    {
        BindPanelDocument(doc);
        LoadHistoryFromDisk();
        EnsureHistoryCallbacksBound();
        RebuildHistoryList(true);
    }
    else if (g_state.panel_doc != nullptr && !g_state.font_synced)
    {
        SyncFontFamilyFromBaseDocument();
    }

    return false;
}

bool OnRmlClick(Rml::Event* event, void*)
{
    if (g_state.suppress_click_until_ms != 0)
    {
        const Uint64 now_ms = SDL_GetTicks();
        if (now_ms <= g_state.suppress_click_until_ms)
        {
            g_state.suppress_click_until_ms = 0;
            return true;
        }
        g_state.suppress_click_until_ms = 0;
    }

    if (event == nullptr || g_state.phase != PanelPhase::Open)
        return false;

    Rml::Element* target = event->GetTargetElement();
    if (target == nullptr)
        return false;

    // Desktop mouse click fallbacks
    if (IsDescendantOf(target, g_state.rename_confirm))
    {
        CommitRename();
        return true;
    }
    if (IsDescendantOf(target, g_state.rename_cancel))
    {
        CancelRename(true);
        return true;
    }
    if (IsDescendantOf(target, g_state.action_rename))
    {
        if (g_state.action_session_id != 0)
            BeginRename(g_state.action_session_id);
        return true;
    }
    if (IsDescendantOf(target, g_state.action_delete))
    {
        if (g_state.action_session_id != 0)
            DeleteSession(g_state.action_session_id);
        return true;
    }

    for (const RowBinding& binding : g_state.row_bindings)
    {
        if (IsDescendantOf(target, binding.element))
        {
            OpenSession(binding.session_id);
            return true;
        }
    }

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

// -----------------------------------------------------------------------------
// Automatic module registration
// -----------------------------------------------------------------------------

struct SlidePanelSwipeRegistrar
{
    SlidePanelSwipeRegistrar()
    {
        constexpr int kPriority = 100;

        EnsureHistoryCallbacksBound();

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
            kModuleName, "load", OnRmlLoad, nullptr, kPriority);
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
