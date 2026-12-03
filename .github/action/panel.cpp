// panel.cpp
// Standalone C++20 overlay module:
// - Finger swipe, backdrop tap, and Back-button control for #slide-panel
// - Permanent chat history storage (SDL_GetPrefPath)
// - Bottom-half smooth scrollable history list with VSync momentum
// - Long-press (~600ms) symbol-only Rename & Delete controls

#include "ultron_api.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_filesystem.h>

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Event.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

// Weak hook implemented in home.cpp to load/clear bubbles in #chat-area.
__attribute__((weak)) void UltronChat_LoadConversation(
    const std::vector<Rml::String>& messages);

namespace
{

constexpr const char* kModuleName = "slide_panel_swipe";
constexpr const char* kPanelElementId = "slide-panel";
constexpr const char* kClosedClass = "closed";
constexpr const char* kHistoryScrollId = "history-scroll";
constexpr const char* kHistoryListId = "history-list";
constexpr const char* kRenameBarId = "rename-bar";
constexpr const char* kRenameInputId = "rename-input";
constexpr const char* kRenameSaveId = "rename-save";
constexpr const char* kRenameCancelId = "rename-cancel";

constexpr char kHistoryMagic[8] = {'U', 'L', 'T', 'R', 'H', 'I', 'S', 'T'};
constexpr uint32_t kHistoryVersion = 1;
constexpr size_t kMaxStoredSessions = 500;
constexpr size_t kMaxMessagesPerSession = 2000;
constexpr size_t kMaxStringBytes = 262144;
constexpr size_t kMaxDisplayTitleChars = 28;

// Normalized screen coordinates (0.0f .. 1.0f)
constexpr float kSwipeDistanceX = 0.09f;
constexpr float kQuickFlickDistanceX = 0.05f;
constexpr Uint64 kQuickFlickMaxMs = 260;
constexpr float kHorizontalDominance = 1.4f;
constexpr float kVerticalCancelY = 0.06f;
constexpr float kBackdropTapMaxMove = 0.03f;
constexpr float kPanelRightEdgeNorm = 0.785f;
constexpr Uint64 kClickSuppressMs = 120;
constexpr Uint64 kCloseFallbackMs = 780;
constexpr float kOpenMaxStartX = 1.0f;

// History interaction & scroll physics
constexpr Uint64 kLongPressDurationMs = 600;
constexpr size_t kVelocitySampleCapacity = 8;
constexpr Uint64 kVelocityWindowMs = 100;
constexpr Uint64 kFlingStationaryCutoffMs = 65;
constexpr float kMomentumFriction = 3.2f;
constexpr float kGeometryEpsilon = 0.5f;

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
    SwipeOrBackdrop,
    HistoryList,
    RenameButton,
    DeleteButton,
    RenameInput,
    RenameSave,
    RenameCancel
};

struct FingerKey
{
    SDL_TouchID touch_id{};
    SDL_FingerID finger_id{};

    bool operator==(const FingerKey&) const = default;
};

struct TouchSample
{
    Uint64 time_ms = 0;
    float y = 0.0f;
};

struct ChatSession
{
    uint64_t id = 0;
    bool custom_title = false;
    Rml::String title;
    std::vector<Rml::String> messages;
};

struct PanelState
{
    // Slide panel overlay state
    PanelPhase phase = PanelPhase::Hidden;
    bool using_overlay = false;
    int open_wait_frames = 0;
    Uint64 close_start_ms = 0;

    // Bound RmlUi elements
    Rml::ElementDocument* document = nullptr;
    Rml::Element* panel = nullptr;
    Rml::Element* history_scroll = nullptr;
    Rml::Element* history_list = nullptr;
    Rml::Element* rename_bar = nullptr;
    Rml::ElementFormControlInput* rename_input = nullptr;
    Rml::Element* rename_save = nullptr;
    Rml::Element* rename_cancel = nullptr;
    std::string inherited_font_family;

    // Persistent chat history
    bool history_loaded = false;
    uint64_t next_chat_id = 1;
    uint64_t active_chat_id = 0;
    uint64_t action_chat_id = 0;
    uint64_t renaming_chat_id = 0;
    bool rename_open = false;
    std::vector<ChatSession> sessions;

    // Finger gesture & history scroll state
    std::vector<FingerKey> active_fingers;
    FingerKey tracked_finger{};
    PanelTouchMode touch_mode = PanelTouchMode::None;
    bool tracking = false;
    bool triggered = false;
    bool multi_touch_blocked = false;
    bool is_scrolling_history = false;
    bool touch_moved = false;
    bool caught_momentum = false;
    uint64_t pressed_chat_id = 0;

    float start_x = 0.0f;
    float start_y = 0.0f;
    float start_px_x = 0.0f;
    float start_px_y = 0.0f;
    float start_scroll_top = 0.0f;
    Uint64 start_ms = 0;
    Uint64 last_motion_ms = 0;

    std::array<TouchSample, kVelocitySampleCapacity> velocity_samples{};
    size_t velocity_sample_count = 0;

    // History long-press state
    bool long_press_pending = false;
    bool long_press_triggered = false;
    Uint64 long_press_start_ms = 0;
    uint64_t long_press_chat_id = 0;

    // History momentum state
    bool momentum_active = false;
    float momentum_scroll_pos = 0.0f;
    float momentum_velocity = 0.0f;
    Uint64 momentum_last_ms = 0;

    Uint64 suppress_click_until_ms = 0;

    void ResetGesture() noexcept
    {
        touch_mode = PanelTouchMode::None;
        tracking = false;
        triggered = false;
        is_scrolling_history = false;
        touch_moved = false;
        caught_momentum = false;
        pressed_chat_id = 0;
        velocity_sample_count = 0;
        long_press_pending = false;
        long_press_triggered = false;
        long_press_start_ms = 0;
        long_press_chat_id = 0;
    }

    void ResetAll() noexcept
    {
        active_fingers.clear();
        ResetGesture();
        multi_touch_blocked = false;
        momentum_active = false;
        momentum_velocity = 0.0f;
    }
};

PanelState g_state;

// -----------------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------------

float GetDpRatio()
{
    if (g_state.document)
    {
        if (Rml::Context* context = g_state.document->GetContext())
            return std::max(context->GetDensityIndependentPixelRatio(), 1.0f);
    }
    return 1.0f;
}

void HideNativeScrollbars(Rml::Element* container)
{
    if (!container)
        return;

    const int count = container->GetNumChildren(true);
    for (int i = 0; i < count; ++i)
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

float GetMaxHistoryScroll()
{
    if (!g_state.history_scroll)
        return 0.0f;

    return std::max(
        0.0f,
        g_state.history_scroll->GetScrollHeight() -
            g_state.history_scroll->GetClientHeight());
}

void StopHistoryMomentum()
{
    g_state.momentum_active = false;
    g_state.momentum_velocity = 0.0f;
}

void PushVelocitySample(Uint64 time_ms, float y)
{
    if (g_state.velocity_sample_count < kVelocitySampleCapacity)
    {
        g_state.velocity_samples[g_state.velocity_sample_count++] =
            TouchSample{time_ms, y};
        return;
    }

    for (size_t i = 1; i < kVelocitySampleCapacity; ++i)
        g_state.velocity_samples[i - 1] = g_state.velocity_samples[i];

    g_state.velocity_samples[kVelocitySampleCapacity - 1] =
        TouchSample{time_ms, y};
}

float ComputeFlingVelocity(Uint64 release_ms)
{
    if (g_state.velocity_sample_count < 2)
        return 0.0f;

    if (release_ms > g_state.last_motion_ms &&
        release_ms - g_state.last_motion_ms > kFlingStationaryCutoffMs)
    {
        return 0.0f;
    }

    const TouchSample& newest =
        g_state.velocity_samples[g_state.velocity_sample_count - 1];
    const TouchSample* oldest = &newest;

    for (size_t i = g_state.velocity_sample_count; i-- > 0;)
    {
        const TouchSample& sample = g_state.velocity_samples[i];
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

    return -(newest.y - oldest->y) / dt_sec;
}

bool IsPointInsideElement(Rml::Element* element, float x, float y, float pad = 0.0f)
{
    if (!element || !element->IsVisible())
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

Rml::String TrimSpaces(const Rml::String& text)
{
    size_t start = 0;
    while (start < text.size() &&
           std::isspace(static_cast<unsigned char>(text[start])) != 0)
    {
        ++start;
    }

    size_t end = text.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(text[end - 1])) != 0)
    {
        --end;
    }

    return text.substr(start, end - start);
}

// Collapses whitespace to single spaces and safely truncates UTF-8 text.
Rml::String FormatDisplayTitle(const Rml::String& raw)
{
    Rml::String clean;
    clean.reserve(std::min(raw.size(), size_t{96}));

    bool last_space = true;
    for (const char ch : raw)
    {
        const unsigned char uch = static_cast<unsigned char>(ch);
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ')
        {
            if (!last_space)
            {
                clean.push_back(' ');
                last_space = true;
            }
        }
        else if (uch >= 0x20)
        {
            clean.push_back(ch);
            last_space = false;
        }
    }

    while (!clean.empty() && clean.back() == ' ')
        clean.pop_back();

    if (clean.empty())
        return "New Chat";

    // Count UTF-8 code points to avoid slicing multi-byte characters.
    size_t codepoints = 0;
    size_t cut_byte = clean.size();
    for (size_t i = 0; i < clean.size();)
    {
        const unsigned char byte = static_cast<unsigned char>(clean[i]);
        size_t char_len = 1;
        if ((byte & 0xE0) == 0xC0) char_len = 2;
        else if ((byte & 0xF0) == 0xE0) char_len = 3;
        else if ((byte & 0xF8) == 0xF0) char_len = 4;

        if (i + char_len > clean.size())
            break;

        ++codepoints;
        i += char_len;

        if (codepoints == kMaxDisplayTitleChars && i < clean.size())
        {
            cut_byte = i;
            break;
        }
    }

    if (cut_byte < clean.size())
    {
        Rml::String out = clean.substr(0, cut_byte);
        while (!out.empty() && out.back() == ' ')
            out.pop_back();
        out += "...";
        return out;
    }

    return clean;
}

void DismissPanelKeyboard()
{
    if (g_state.rename_input)
        g_state.rename_input->Blur();

    if (SDL_Window* window = SDL_GetKeyboardFocus())
    {
        SDL_ClearComposition(window);
        if (SDL_TextInputActive(window))
            SDL_StopTextInput(window);
    }
}

// -----------------------------------------------------------------------------
// Permanent storage (SDL_GetPrefPath)
// -----------------------------------------------------------------------------

std::string GetHistoryFilePath()
{
    char* pref_path = SDL_GetPrefPath("Ultron", "Ultron");
    if (!pref_path)
        return {};

    std::string path(pref_path);
    SDL_free(pref_path);

    if (!path.empty() && path.back() != '/' && path.back() != '\\')
        path.push_back('/');

    path += "chat_history.dat";
    return path;
}

bool WriteAll(SDL_IOStream* stream, const void* data, size_t size)
{
    return size == 0 || SDL_WriteIO(stream, data, size) == size;
}

bool ReadAll(SDL_IOStream* stream, void* data, size_t size)
{
    return size == 0 || SDL_ReadIO(stream, data, size) == size;
}

void SaveHistoryToDisk()
{
    const std::string final_path = GetHistoryFilePath();
    if (final_path.empty())
        return;

    const std::string temp_path = final_path + ".tmp";
    SDL_IOStream* stream = SDL_IOFromFile(temp_path.c_str(), "wb");
    if (!stream)
        return;

    bool ok = WriteAll(stream, kHistoryMagic, sizeof(kHistoryMagic));
    const uint32_t version = kHistoryVersion;
    ok = ok && WriteAll(stream, &version, sizeof(version));
    ok = ok && WriteAll(stream, &g_state.next_chat_id, sizeof(g_state.next_chat_id));

    const uint32_t count = static_cast<uint32_t>(
        std::min(g_state.sessions.size(), kMaxStoredSessions));
    ok = ok && WriteAll(stream, &count, sizeof(count));

    for (uint32_t i = 0; i < count && ok; ++i)
    {
        const ChatSession& s = g_state.sessions[i];
        const uint8_t custom = s.custom_title ? 1 : 0;
        const uint32_t title_len = static_cast<uint32_t>(
            std::min(s.title.size(), kMaxStringBytes));
        const uint32_t msg_count = static_cast<uint32_t>(
            std::min(s.messages.size(), kMaxMessagesPerSession));

        ok = ok && WriteAll(stream, &s.id, sizeof(s.id));
        ok = ok && WriteAll(stream, &custom, sizeof(custom));
        ok = ok && WriteAll(stream, &title_len, sizeof(title_len));
        ok = ok && WriteAll(stream, s.title.data(), title_len);
        ok = ok && WriteAll(stream, &msg_count, sizeof(msg_count));

        for (uint32_t m = 0; m < msg_count && ok; ++m)
        {
            const Rml::String& msg = s.messages[m];
            const uint32_t msg_len = static_cast<uint32_t>(
                std::min(msg.size(), kMaxStringBytes));
            ok = ok && WriteAll(stream, &msg_len, sizeof(msg_len));
            ok = ok && WriteAll(stream, msg.data(), msg_len);
        }
    }

    SDL_CloseIO(stream);

    if (ok)
    {
        if (!SDL_RenamePath(temp_path.c_str(), final_path.c_str()))
        {
            SDL_RemovePath(final_path.c_str());
            SDL_RenamePath(temp_path.c_str(), final_path.c_str());
        }
    }
    else
    {
        SDL_RemovePath(temp_path.c_str());
    }
}

void LoadHistoryFromDisk()
{
    if (g_state.history_loaded)
        return;

    g_state.history_loaded = true;

    const std::string path = GetHistoryFilePath();
    if (path.empty())
        return;

    SDL_IOStream* stream = SDL_IOFromFile(path.c_str(), "rb");
    if (!stream)
    {
        SDL_ClearError();
        return;
    }

    char magic[8]{};
    uint32_t version = 0;
    uint64_t next_id = 1;
    uint32_t count = 0;

    bool ok = ReadAll(stream, magic, sizeof(magic)) &&
              std::memcmp(magic, kHistoryMagic, sizeof(kHistoryMagic)) == 0 &&
              ReadAll(stream, &version, sizeof(version)) &&
              version == kHistoryVersion &&
              ReadAll(stream, &next_id, sizeof(next_id)) &&
              ReadAll(stream, &count, sizeof(count)) &&
              count <= kMaxStoredSessions;

    std::vector<ChatSession> loaded;
    if (ok)
        loaded.reserve(count);

    uint64_t max_seen_id = 0;

    for (uint32_t i = 0; i < count && ok; ++i)
    {
        ChatSession s;
        uint8_t custom = 0;
        uint32_t title_len = 0;
        uint32_t msg_count = 0;

        ok = ok && ReadAll(stream, &s.id, sizeof(s.id));
        ok = ok && ReadAll(stream, &custom, sizeof(custom));
        ok = ok && ReadAll(stream, &title_len, sizeof(title_len));
        ok = ok && (title_len <= kMaxStringBytes);

        if (ok)
        {
            s.custom_title = (custom != 0);
            s.title.resize(title_len);
            ok = ReadAll(stream, s.title.data(), title_len);
        }

        ok = ok && ReadAll(stream, &msg_count, sizeof(msg_count));
        ok = ok && (msg_count <= kMaxMessagesPerSession);

        if (ok)
            s.messages.reserve(msg_count);

        for (uint32_t m = 0; m < msg_count && ok; ++m)
        {
            uint32_t msg_len = 0;
            ok = ok && ReadAll(stream, &msg_len, sizeof(msg_len));
            ok = ok && (msg_len <= kMaxStringBytes);

            if (ok)
            {
                Rml::String msg(msg_len, '\0');
                ok = ReadAll(stream, msg.data(), msg_len);
                if (ok)
                    s.messages.push_back(std::move(msg));
            }
        }

        if (ok && s.id != 0)
        {
            max_seen_id = std::max(max_seen_id, s.id);
            loaded.push_back(std::move(s));
        }
    }

    SDL_CloseIO(stream);

    if (ok)
    {
        g_state.sessions = std::move(loaded);
        g_state.next_chat_id = std::max(next_id, max_seen_id + 1);
    }
}

// -----------------------------------------------------------------------------
// DOM binding & history rendering
// -----------------------------------------------------------------------------

void ApplyInheritedFont()
{
    if (g_state.panel && !g_state.inherited_font_family.empty())
        g_state.panel->SetProperty("font-family", g_state.inherited_font_family);
}

void RebuildHistoryList();

bool BindPanelDocument(Rml::Element* source)
{
    if (!source)
        return false;

    Rml::ElementDocument* doc = source->GetOwnerDocument();
    if (!doc)
        return false;

    Rml::Element* panel = doc->GetElementById(kPanelElementId);
    Rml::Element* history_scroll = doc->GetElementById(kHistoryScrollId);
    Rml::Element* history_list = doc->GetElementById(kHistoryListId);
    Rml::Element* rename_bar = doc->GetElementById(kRenameBarId);
    Rml::Element* rename_input = doc->GetElementById(kRenameInputId);
    Rml::Element* rename_save = doc->GetElementById(kRenameSaveId);
    Rml::Element* rename_cancel = doc->GetElementById(kRenameCancelId);

    if (!panel || !history_scroll || !history_list || !rename_bar ||
        !rename_input || !rename_save || !rename_cancel)
    {
        return false;
    }

    g_state.document = doc;
    g_state.panel = panel;
    g_state.history_scroll = history_scroll;
    g_state.history_list = history_list;
    g_state.rename_bar = rename_bar;
    g_state.rename_input =
        rename_input->GetTagName() == "input"
        ? static_cast<Rml::ElementFormControlInput*>(rename_input)
        : nullptr;
    g_state.rename_save = rename_save;
    g_state.rename_cancel = rename_cancel;

    ApplyInheritedFont();
    HideNativeScrollbars(g_state.history_scroll);
    LoadHistoryFromDisk();
    RebuildHistoryList();
    return true;
}

Rml::ElementPtr CreateIconElement(
    Rml::ElementDocument* doc,
    const char* class_name)
{
    Rml::ElementPtr el = doc->CreateElement("div");
    if (el)
        el->SetClass(class_name, true);
    return el;
}

void RebuildHistoryList()
{
    if (!g_state.document || !g_state.history_list)
        return;

    const float saved_scroll =
        g_state.history_scroll ? g_state.history_scroll->GetScrollTop() : 0.0f;

    while (g_state.history_list->GetNumChildren(false) > 0)
    {
        g_state.history_list->RemoveChild(g_state.history_list->GetChild(0));
    }

    for (const ChatSession& session : g_state.sessions)
    {
        Rml::ElementPtr row = g_state.document->CreateElement("div");
        if (!row)
            continue;

        row->SetClass("history-item", true);
        row->SetAttribute("data-chat-id", std::to_string(session.id));

        if (session.id == g_state.active_chat_id)
            row->SetClass("active", true);

        if (session.id == g_state.action_chat_id)
            row->SetClass("editing-actions", true);

        // Title label
        if (Rml::ElementPtr title_div = g_state.document->CreateElement("div"))
        {
            title_div->SetClass("history-title", true);
            const Rml::String display_title = FormatDisplayTitle(session.title);
            if (Rml::ElementPtr text_node =
                    g_state.document->CreateTextNode(display_title))
            {
                title_div->AppendChild(std::move(text_node));
            }
            row->AppendChild(std::move(title_div));
        }

        // Long-press action buttons (symbols only, no text)
        if (Rml::ElementPtr actions = g_state.document->CreateElement("div"))
        {
            actions->SetClass("history-actions", true);

            // Rename (Pencil symbol)
            if (Rml::ElementPtr rename_btn = g_state.document->CreateElement("div"))
            {
                rename_btn->SetClass("history-action-btn", true);
                rename_btn->SetClass("history-rename-btn", true);

                if (Rml::ElementPtr icon = CreateIconElement(g_state.document, "icon-pencil"))
                {
                    if (auto cap = CreateIconElement(g_state.document, "icon-pencil-cap"))
                        icon->AppendChild(std::move(cap));
                    if (auto body = CreateIconElement(g_state.document, "icon-pencil-body"))
                        icon->AppendChild(std::move(body));
                    if (auto tip = CreateIconElement(g_state.document, "icon-pencil-tip"))
                        icon->AppendChild(std::move(tip));
                    rename_btn->AppendChild(std::move(icon));
                }

                actions->AppendChild(std::move(rename_btn));
            }

            // Delete (Dustbin symbol)
            if (Rml::ElementPtr delete_btn = g_state.document->CreateElement("div"))
            {
                delete_btn->SetClass("history-action-btn", true);
                delete_btn->SetClass("history-delete-btn", true);

                if (Rml::ElementPtr icon = CreateIconElement(g_state.document, "icon-trash"))
                {
                    if (auto h = CreateIconElement(g_state.document, "icon-trash-handle"))
                        icon->AppendChild(std::move(h));
                    if (auto l = CreateIconElement(g_state.document, "icon-trash-lid"))
                        icon->AppendChild(std::move(l));
                    if (auto b = CreateIconElement(g_state.document, "icon-trash-body"))
                        icon->AppendChild(std::move(b));
                    if (auto bl = CreateIconElement(g_state.document, "icon-trash-bar-l"))
                        icon->AppendChild(std::move(bl));
                    if (auto br = CreateIconElement(g_state.document, "icon-trash-bar-r"))
                        icon->AppendChild(std::move(br));
                    delete_btn->AppendChild(std::move(icon));
                }

                actions->AppendChild(std::move(delete_btn));
            }

            row->AppendChild(std::move(actions));
        }

        g_state.history_list->AppendChild(std::move(row));
    }

    g_state.document->UpdateDocument();
    HideNativeScrollbars(g_state.history_scroll);

    if (g_state.history_scroll)
    {
        const float clamped = std::clamp(saved_scroll, 0.0f, GetMaxHistoryScroll());
        g_state.history_scroll->SetScrollTop(clamped);
    }
}

void UpdateRowClassesInPlace()
{
    if (!g_state.history_list)
        return;

    const int count = g_state.history_list->GetNumChildren(false);
    for (int i = 0; i < count; ++i)
    {
        Rml::Element* row = g_state.history_list->GetChild(i);
        if (!row || !row->IsClassSet("history-item"))
            continue;

        const uint64_t id = static_cast<uint64_t>(
            std::strtoull(
                row->GetAttribute<Rml::String>("data-chat-id", "0").c_str(),
                nullptr,
                10));

        row->SetClass("active", id != 0 && id == g_state.active_chat_id);
        row->SetClass("editing-actions", id != 0 && id == g_state.action_chat_id);
    }
}

void ClearActionButtons()
{
    if (g_state.action_chat_id != 0)
    {
        g_state.action_chat_id = 0;
        UpdateRowClassesInPlace();
    }
}

ChatSession* FindSessionById(uint64_t id)
{
    for (ChatSession& s : g_state.sessions)
    {
        if (s.id == id)
            return &s;
    }
    return nullptr;
}

uint64_t GetRowChatId(Rml::Element* row)
{
    if (!row)
        return 0;

    return static_cast<uint64_t>(
        std::strtoull(
            row->GetAttribute<Rml::String>("data-chat-id", "0").c_str(),
            nullptr,
            10));
}

Rml::Element* FindHistoryRowAtPoint(float x, float y)
{
    if (!g_state.history_list || !g_state.history_scroll)
        return nullptr;

    if (!IsPointInsideElement(g_state.history_scroll, x, y, 0.0f))
        return nullptr;

    const int count = g_state.history_list->GetNumChildren(false);
    for (int i = 0; i < count; ++i)
    {
        Rml::Element* row = g_state.history_list->GetChild(i);
        if (row && row->IsClassSet("history-item") &&
            IsPointInsideElement(row, x, y, 0.0f))
        {
            return row;
        }
    }

    return nullptr;
}

Rml::Element* FindActionButtonInRow(Rml::Element* row, const char* class_name)
{
    if (!row)
        return nullptr;

    const int count = row->GetNumChildren(false);
    for (int i = 0; i < count; ++i)
    {
        Rml::Element* child = row->GetChild(i);
        if (child && child->IsClassSet("history-actions"))
        {
            const int btn_count = child->GetNumChildren(false);
            for (int b = 0; b < btn_count; ++b)
            {
                Rml::Element* btn = child->GetChild(b);
                if (btn && btn->IsClassSet(class_name))
                    return btn;
            }
        }
    }

    return nullptr;
}

// -----------------------------------------------------------------------------
// Rename bar lifecycle (upper half of panel)
// -----------------------------------------------------------------------------

void CloseRenameBar(bool dismiss_keyboard)
{
    g_state.rename_open = false;
    g_state.renaming_chat_id = 0;

    if (g_state.rename_bar)
        g_state.rename_bar->SetClass("visible", false);

    if (dismiss_keyboard)
        DismissPanelKeyboard();
}

void OpenRenameBarForChat(uint64_t chat_id)
{
    ChatSession* session = FindSessionById(chat_id);
    if (!session || !g_state.rename_bar || !g_state.rename_input)
        return;

    ClearActionButtons();
    g_state.renaming_chat_id = chat_id;
    g_state.rename_open = true;

    g_state.rename_bar->SetClass("visible", true);
    g_state.rename_input->SetValue(session->title);

    if (g_state.document)
        g_state.document->UpdateDocument();

    if (SDL_Window* window = SDL_GetKeyboardFocus())
        SDL_ClearComposition(window);

    g_state.rename_input->Focus();
}

void CommitRename()
{
    if (!g_state.rename_open || !g_state.rename_input)
        return;

    const uint64_t chat_id = g_state.renaming_chat_id;
    const Rml::String new_title = TrimSpaces(g_state.rename_input->GetValue());

    CloseRenameBar(true);

    if (ChatSession* session = FindSessionById(chat_id))
    {
        if (!new_title.empty())
        {
            session->title = new_title;
            session->custom_title = true;
            SaveHistoryToDisk();
            RebuildHistoryList();
        }
    }
}

void DeleteChatById(uint64_t chat_id)
{
    const bool was_active = (chat_id != 0 && chat_id == g_state.active_chat_id);

    if (g_state.renaming_chat_id == chat_id)
        CloseRenameBar(true);

    if (g_state.action_chat_id == chat_id)
        g_state.action_chat_id = 0;

    std::erase_if(
        g_state.sessions,
        [chat_id](const ChatSession& s) { return s.id == chat_id; });

    if (was_active)
    {
        g_state.active_chat_id = 0;
        if (UltronChat_LoadConversation)
            UltronChat_LoadConversation({});
    }

    SaveHistoryToDisk();
    RebuildHistoryList();
}

bool RequestClose();

void SelectChatById(uint64_t chat_id)
{
    ChatSession* session = FindSessionById(chat_id);
    if (!session)
        return;

    ClearActionButtons();
    CloseRenameBar(true);

    g_state.active_chat_id = session->id;
    UpdateRowClassesInPlace();

    if (UltronChat_LoadConversation)
        UltronChat_LoadConversation(session->messages);

    RequestClose();
}

// -----------------------------------------------------------------------------
// Slide panel overlay lifecycle
// -----------------------------------------------------------------------------

void SyncExternalHide()
{
    if (g_state.using_overlay &&
        g_state.phase != PanelPhase::Hidden &&
        !Ultron_IsOverlayElementActive(kPanelElementId))
    {
        CloseRenameBar(false);
        ClearActionButtons();
        StopHistoryMomentum();
        g_state.phase = PanelPhase::Hidden;
        g_state.using_overlay = false;
        g_state.open_wait_frames = 0;
        g_state.close_start_ms = 0;
    }
}

void FinishClose()
{
    CloseRenameBar(true);
    ClearActionButtons();
    StopHistoryMomentum();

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

    if (Ultron_IsOverlayActive(nullptr))
        return false;

    if (Ultron_ShowOverlayByElement(kPanelElementId))
    {
        Ultron_SetElementClass(kPanelElementId, kClosedClass, true);
        g_state.using_overlay = true;
        g_state.phase = PanelPhase::OpeningWaitFrame;
        g_state.open_wait_frames = 1;
        g_state.close_start_ms = 0;
        g_state.suppress_click_until_ms = SDL_GetTicks() + kClickSuppressMs;

        ApplyInheritedFont();
        HideNativeScrollbars(g_state.history_scroll);
        return true;
    }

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

    CloseRenameBar(true);
    ClearActionButtons();
    StopHistoryMomentum();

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
// SDL event handler (touch swipe + history scroll + long-press + rename keys)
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
            if (g_state.rename_open && !event->key.repeat)
            {
                if (event->key.key == SDLK_RETURN ||
                    event->key.key == SDLK_KP_ENTER)
                {
                    CommitRename();
                    return true;
                }
                if (event->key.key == SDLK_ESCAPE ||
                    event->key.key == SDLK_AC_BACK)
                {
                    CloseRenameBar(true);
                    return true;
                }
            }

            if (event->key.key == SDLK_AC_BACK &&
                !event->key.repeat &&
                g_state.phase != PanelPhase::Hidden &&
                (!g_state.using_overlay || Ultron_IsTopOverlayElement(kPanelElementId)))
            {
                if (g_state.action_chat_id != 0)
                {
                    ClearActionButtons();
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
                return false;
            }

            if (g_state.multi_touch_blocked)
                return false;

            const Uint64 now = SDL_GetTicks();
            g_state.tracked_finger = key;
            g_state.tracking = true;
            g_state.triggered = false;
            g_state.is_scrolling_history = false;
            g_state.touch_moved = false;
            g_state.caught_momentum = false;
            g_state.pressed_chat_id = 0;
            g_state.long_press_pending = false;
            g_state.long_press_triggered = false;
            g_state.long_press_chat_id = 0;
            g_state.velocity_sample_count = 0;
            g_state.start_x = event->tfinger.x;
            g_state.start_y = event->tfinger.y;
            g_state.start_ms = now;
            g_state.last_motion_ms = now;
            g_state.touch_mode = PanelTouchMode::SwipeOrBackdrop;

            // When panel is open, capture panel-internal targets cleanly.
            if (g_state.phase == PanelPhase::Open &&
                g_state.document &&
                (!g_state.using_overlay || Ultron_IsTopOverlayElement(kPanelElementId)))
            {
                Rml::Context* context = g_state.document->GetContext();
                if (context)
                {
                    const Rml::Vector2i dims = context->GetDimensions();
                    const float px = event->tfinger.x * static_cast<float>(dims.x);
                    const float py = event->tfinger.y * static_cast<float>(dims.y);
                    g_state.start_px_x = px;
                    g_state.start_px_y = py;

                    const float btn_pad = 6.0f * GetDpRatio();

                    // Priority 1: Rename bar controls (when active)
                    if (g_state.rename_open)
                    {
                        if (IsPointInsideElement(g_state.rename_save, px, py, btn_pad))
                        {
                            g_state.touch_mode = PanelTouchMode::RenameSave;
                            return true;
                        }
                        if (IsPointInsideElement(g_state.rename_cancel, px, py, btn_pad))
                        {
                            g_state.touch_mode = PanelTouchMode::RenameCancel;
                            return true;
                        }
                        if (IsPointInsideElement(g_state.rename_input, px, py, btn_pad))
                        {
                            g_state.touch_mode = PanelTouchMode::RenameInput;
                            return true;
                        }
                    }

                    // Priority 2: Bottom-half history scroll container
                    if (IsPointInsideElement(g_state.history_scroll, px, py, 0.0f))
                    {
                        Rml::Element* row = FindHistoryRowAtPoint(px, py);
                        const uint64_t row_id = GetRowChatId(row);

                        // Check active Rename / Delete symbol buttons first
                        if (row && row_id != 0 && row_id == g_state.action_chat_id)
                        {
                            Rml::Element* r_btn =
                                FindActionButtonInRow(row, "history-rename-btn");
                            Rml::Element* d_btn =
                                FindActionButtonInRow(row, "history-delete-btn");

                            if (IsPointInsideElement(r_btn, px, py, btn_pad))
                            {
                                g_state.touch_mode = PanelTouchMode::RenameButton;
                                g_state.pressed_chat_id = row_id;
                                return true;
                            }
                            if (IsPointInsideElement(d_btn, px, py, btn_pad))
                            {
                                g_state.touch_mode = PanelTouchMode::DeleteButton;
                                g_state.pressed_chat_id = row_id;
                                return true;
                            }
                        }

                        const bool was_gliding =
                            g_state.momentum_active &&
                            std::fabs(g_state.momentum_velocity) > 80.0f * GetDpRatio();

                        StopHistoryMomentum();

                        g_state.touch_mode = PanelTouchMode::HistoryList;
                        g_state.caught_momentum = was_gliding;
                        g_state.pressed_chat_id = row_id;
                        g_state.start_scroll_top =
                            g_state.history_scroll
                            ? g_state.history_scroll->GetScrollTop()
                            : 0.0f;
                        PushVelocitySample(now, py);

                        if (row_id != 0 && !was_gliding && !g_state.rename_open)
                        {
                            g_state.long_press_pending = true;
                            g_state.long_press_start_ms = now;
                            g_state.long_press_chat_id = row_id;
                        }

                        return true;
                    }

                    // Priority 3: Consume touches inside panel so RmlUi never leaks
                    // stray clicks while panel is open.
                    return true;
                }
            }

            // Panel is hidden: observe touch without blocking home.cpp.
            return false;
        }

        case SDL_EVENT_FINGER_MOTION:
        {
            if (!g_state.tracking || g_state.multi_touch_blocked)
                return g_state.phase == PanelPhase::Open;

            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};
            if (key != g_state.tracked_finger)
                return false;

            if (g_state.triggered || g_state.long_press_triggered)
                return true;

            if (g_state.touch_mode == PanelTouchMode::RenameButton ||
                g_state.touch_mode == PanelTouchMode::DeleteButton ||
                g_state.touch_mode == PanelTouchMode::RenameSave ||
                g_state.touch_mode == PanelTouchMode::RenameCancel ||
                g_state.touch_mode == PanelTouchMode::RenameInput)
            {
                return true;
            }

            if (g_state.touch_mode == PanelTouchMode::HistoryList &&
                g_state.document && g_state.history_scroll)
            {
                Rml::Context* context = g_state.document->GetContext();
                if (!context)
                    return true;

                const Rml::Vector2i dims = context->GetDimensions();
                const float px = event->tfinger.x * static_cast<float>(dims.x);
                const float py = event->tfinger.y * static_cast<float>(dims.y);
                const Uint64 now = SDL_GetTicks();
                g_state.last_motion_ms = now;
                PushVelocitySample(now, py);

                const float drag_threshold = 10.0f * GetDpRatio();
                const float dx_px = px - g_state.start_px_x;
                const float dy_px = py - g_state.start_px_y;

                if (!g_state.is_scrolling_history)
                {
                    // Horizontal left-swipe closes panel even when starting on history.
                    if (TryEvaluateSwipe(event->tfinger.x, event->tfinger.y, false))
                    {
                        g_state.long_press_pending = false;
                        return true;
                    }

                    if (std::fabs(dx_px) >= drag_threshold ||
                        std::fabs(dy_px) >= drag_threshold)
                    {
                        g_state.touch_moved = true;
                        g_state.long_press_pending = false;
                    }

                    const float max_scroll = GetMaxHistoryScroll();
                    if (max_scroll > kGeometryEpsilon &&
                        std::fabs(dy_px) >= drag_threshold &&
                        std::fabs(dy_px) >= std::fabs(dx_px))
                    {
                        g_state.is_scrolling_history = true;
                        g_state.long_press_pending = false;
                        ClearActionButtons();
                        g_state.start_px_y = py;
                        g_state.start_scroll_top =
                            g_state.history_scroll->GetScrollTop();
                    }

                    return true;
                }

                const float max_scroll = GetMaxHistoryScroll();
                if (max_scroll > kGeometryEpsilon)
                {
                    const float delta_y = py - g_state.start_px_y;
                    const float target = std::clamp(
                        g_state.start_scroll_top - delta_y,
                        0.0f,
                        max_scroll);
                    g_state.history_scroll->SetScrollTop(target);
                }

                return true;
            }

            // Panel hidden or outside history: evaluate horizontal swipe.
            if (TryEvaluateSwipe(event->tfinger.x, event->tfinger.y, false))
                return true;

            return g_state.phase == PanelPhase::Open;
        }

        case SDL_EVENT_FINGER_UP:
        {
            const FingerKey key{event->tfinger.touchID, event->tfinger.fingerID};
            bool handled = false;
            const bool panel_open = (g_state.phase == PanelPhase::Open);

            if (g_state.tracking &&
                !g_state.multi_touch_blocked &&
                key == g_state.tracked_finger)
            {
                const PanelTouchMode mode = g_state.touch_mode;
                const uint64_t row_id = g_state.pressed_chat_id;
                const bool was_scrolling = g_state.is_scrolling_history;
                const bool was_moved = g_state.touch_moved;
                const bool was_catching = g_state.caught_momentum;
                const bool was_long_press = g_state.long_press_triggered;
                const bool already_triggered = g_state.triggered;
                const float start_x = g_state.start_x;
                const float start_y = g_state.start_y;
                const Uint64 now = SDL_GetTicks();
                const float fling_vel =
                    was_scrolling ? ComputeFlingVelocity(now) : 0.0f;

                float release_px = g_state.start_px_x;
                float release_py = g_state.start_px_y;
                Rml::Context* context =
                    g_state.document ? g_state.document->GetContext() : nullptr;

                if (context)
                {
                    const Rml::Vector2i dims = context->GetDimensions();
                    release_px = event->tfinger.x * static_cast<float>(dims.x);
                    release_py = event->tfinger.y * static_cast<float>(dims.y);
                }

                const float btn_pad = 12.0f * GetDpRatio();

                if (!already_triggered && !was_long_press)
                {
                    if (mode == PanelTouchMode::RenameSave)
                    {
                        if (IsPointInsideElement(
                                g_state.rename_save, release_px, release_py, btn_pad))
                        {
                            CommitRename();
                        }
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::RenameCancel)
                    {
                        if (IsPointInsideElement(
                                g_state.rename_cancel, release_px, release_py, btn_pad))
                        {
                            CloseRenameBar(true);
                        }
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::RenameInput)
                    {
                        if (context && g_state.rename_input)
                        {
                            const int px = static_cast<int>(std::round(release_px));
                            const int py = static_cast<int>(std::round(release_py));
                            context->ProcessMouseMove(px, py, 0);
                            context->ProcessMouseButtonDown(0, 0);
                            context->ProcessMouseButtonUp(0, 0);

                            if (SDL_Window* window = SDL_GetKeyboardFocus();
                                window != nullptr &&
                                !SDL_ScreenKeyboardShown(window) &&
                                context->GetFocusElement() == g_state.rename_input)
                            {
                                g_state.rename_input->Blur();
                            }

                            g_state.rename_input->Focus();
                        }
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::RenameButton)
                    {
                        if (Rml::Element* row = FindHistoryRowAtPoint(release_px, release_py);
                            row && GetRowChatId(row) == row_id)
                        {
                            Rml::Element* r_btn =
                                FindActionButtonInRow(row, "history-rename-btn");
                            if (IsPointInsideElement(r_btn, release_px, release_py, btn_pad))
                                OpenRenameBarForChat(row_id);
                        }
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::DeleteButton)
                    {
                        if (Rml::Element* row = FindHistoryRowAtPoint(release_px, release_py);
                            row && GetRowChatId(row) == row_id)
                        {
                            Rml::Element* d_btn =
                                FindActionButtonInRow(row, "history-delete-btn");
                            if (IsPointInsideElement(d_btn, release_px, release_py, btn_pad))
                                DeleteChatById(row_id);
                        }
                        handled = true;
                    }
                    else if (mode == PanelTouchMode::HistoryList)
                    {
                        if (was_scrolling)
                        {
                            const float dp = GetDpRatio();
                            if (std::fabs(fling_vel) >= 110.0f * dp &&
                                g_state.history_scroll)
                            {
                                g_state.momentum_active = true;
                                g_state.momentum_scroll_pos =
                                    g_state.history_scroll->GetScrollTop();
                                g_state.momentum_velocity = std::clamp(
                                    fling_vel,
                                    -3600.0f * dp,
                                    3600.0f * dp);
                                g_state.momentum_last_ms = now;
                            }
                        }
                        else
                        {
                            if (!TryEvaluateSwipe(event->tfinger.x, event->tfinger.y, true) &&
                                !was_moved && !was_catching)
                            {
                                if (g_state.action_chat_id != 0)
                                {
                                    ClearActionButtons();
                                }
                                else if (row_id != 0)
                                {
                                    SelectChatById(row_id);
                                }
                            }
                        }
                        handled = true;
                    }
                    else
                    {
                        handled = TryEvaluateSwipe(
                            event->tfinger.x, event->tfinger.y, true);

                        if (!handled && panel_open &&
                            (!g_state.using_overlay ||
                             Ultron_IsTopOverlayElement(kPanelElementId)))
                        {
                            const float dx = std::abs(event->tfinger.x - start_x);
                            const float dy = std::abs(event->tfinger.y - start_y);
                            if (dx <= kBackdropTapMaxMove &&
                                dy <= kBackdropTapMaxMove)
                            {
                                if (start_x > kPanelRightEdgeNorm &&
                                    event->tfinger.x > kPanelRightEdgeNorm)
                                {
                                    handled = RequestClose();
                                }
                                else if (g_state.action_chat_id != 0)
                                {
                                    ClearActionButtons();
                                    handled = true;
                                }
                            }
                        }
                    }
                }
                else
                {
                    handled = panel_open || already_triggered;
                }
            }

            std::erase(g_state.active_fingers, key);
            if (key == g_state.tracked_finger)
                g_state.ResetGesture();

            if (g_state.active_fingers.empty())
                g_state.multi_touch_blocked = false;

            return handled || panel_open;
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

// -----------------------------------------------------------------------------
// Per-frame tick (panel open/close + long-press timer + smooth scroll momentum)
// -----------------------------------------------------------------------------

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
        return;
    }

    // Long-press detection on history rows
    if (g_state.long_press_pending &&
        g_state.tracking &&
        g_state.touch_mode == PanelTouchMode::HistoryList &&
        !g_state.is_scrolling_history &&
        !g_state.touch_moved &&
        g_state.phase == PanelPhase::Open &&
        now_ms >= g_state.long_press_start_ms &&
        (now_ms - g_state.long_press_start_ms) >= kLongPressDurationMs)
    {
        g_state.long_press_pending = false;
        g_state.long_press_triggered = true;
        g_state.action_chat_id = g_state.long_press_chat_id;
        UpdateRowClassesInPlace();
    }

    // Smooth exponential momentum scroll inside #history-scroll
    if (g_state.momentum_active &&
        g_state.phase == PanelPhase::Open &&
        g_state.history_scroll)
    {
        const float max_scroll = GetMaxHistoryScroll();
        if (max_scroll <= kGeometryEpsilon)
        {
            g_state.history_scroll->SetScrollTop(0.0f);
            StopHistoryMomentum();
            return;
        }

        const Uint64 elapsed_ms =
            now_ms >= g_state.momentum_last_ms
            ? (now_ms - g_state.momentum_last_ms)
            : 0;
        g_state.momentum_last_ms = now_ms;

        if (elapsed_ms > 0)
        {
            const float dt = std::min(
                static_cast<float>(elapsed_ms) * 0.001f,
                0.05f);
            const float decay = std::exp(-kMomentumFriction * dt);
            const float delta =
                g_state.momentum_velocity * (1.0f - decay) / kMomentumFriction;

            g_state.momentum_scroll_pos += delta;
            g_state.momentum_velocity *= decay;

            bool hit_edge = false;
            if (g_state.momentum_scroll_pos <= 0.0f)
            {
                g_state.momentum_scroll_pos = 0.0f;
                hit_edge = true;
            }
            else if (g_state.momentum_scroll_pos >= max_scroll)
            {
                g_state.momentum_scroll_pos = max_scroll;
                hit_edge = true;
            }

            g_state.history_scroll->SetScrollTop(g_state.momentum_scroll_pos);

            if (hit_edge ||
                std::fabs(g_state.momentum_velocity) < 18.0f * GetDpRatio())
            {
                StopHistoryMomentum();
            }
        }
    }
}

// -----------------------------------------------------------------------------
// RmlUi events (load, desktop click fallback, transitionend)
// -----------------------------------------------------------------------------

bool OnRmlLoad(Rml::Event* event, void*)
{
    if (!event)
        return false;

    BindPanelDocument(event->GetTargetElement());
    return false;
}

Rml::Element* FindAncestorWithClass(Rml::Element* el, const char* class_name)
{
    while (el != nullptr)
    {
        if (el->IsClassSet(class_name))
            return el;
        el = el->GetParentNode();
    }
    return nullptr;
}

bool IsInsideId(Rml::Element* el, const char* id)
{
    while (el != nullptr)
    {
        if (el->GetId() == id)
            return true;
        el = el->GetParentNode();
    }
    return false;
}

bool OnRmlClick(Rml::Event* event, void*)
{
    if (g_state.suppress_click_until_ms != 0)
    {
        const Uint64 now_ms = SDL_GetTicks();
        g_state.suppress_click_until_ms = 0;
        if (now_ms <= g_state.suppress_click_until_ms)
            return true;
    }

    if (!event || g_state.phase != PanelPhase::Open)
        return false;

    Rml::Element* target = event->GetTargetElement();
    if (!target || target->GetOwnerDocument() != g_state.document)
        return false;

    if (IsInsideId(target, kRenameSaveId))
    {
        CommitRename();
        return true;
    }
    if (IsInsideId(target, kRenameCancelId))
    {
        CloseRenameBar(true);
        return true;
    }
    if (FindAncestorWithClass(target, "history-rename-btn"))
    {
        if (Rml::Element* row = FindAncestorWithClass(target, "history-item"))
            OpenRenameBarForChat(GetRowChatId(row));
        return true;
    }
    if (FindAncestorWithClass(target, "history-delete-btn"))
    {
        if (Rml::Element* row = FindAncestorWithClass(target, "history-item"))
            DeleteChatById(GetRowChatId(row));
        return true;
    }
    if (Rml::Element* row = FindAncestorWithClass(target, "history-item"))
    {
        if (g_state.action_chat_id != 0)
            ClearActionButtons();
        else
            SelectChatById(GetRowChatId(row));
        return true;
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

// -----------------------------------------------------------------------------
// History bridge API called by home.cpp (zero changes required in main.cpp)
// -----------------------------------------------------------------------------

void UltronHistory_SyncMessages(const std::vector<Rml::String>& messages)
{
    LoadHistoryFromDisk();

    if (messages.empty())
        return;

    if (g_state.active_chat_id == 0)
    {
        ChatSession session;
        session.id = g_state.next_chat_id++;
        session.custom_title = false;
        session.title = FormatDisplayTitle(messages.front());
        session.messages = messages;

        g_state.active_chat_id = session.id;
        g_state.sessions.insert(g_state.sessions.begin(), std::move(session));

        if (g_state.sessions.size() > kMaxStoredSessions)
            g_state.sessions.resize(kMaxStoredSessions);
    }
    else
    {
        auto it = std::find_if(
            g_state.sessions.begin(),
            g_state.sessions.end(),
            [](const ChatSession& s) { return s.id == g_state.active_chat_id; });

        if (it == g_state.sessions.end())
        {
            ChatSession session;
            session.id = g_state.active_chat_id;
            session.custom_title = false;
            session.title = FormatDisplayTitle(messages.front());
            session.messages = messages;
            g_state.sessions.insert(g_state.sessions.begin(), std::move(session));
        }
        else
        {
            it->messages = messages;
            if (!it->custom_title)
                it->title = FormatDisplayTitle(messages.front());

            // Move the updated chat to the top (most recent).
            if (it != g_state.sessions.begin())
            {
                ChatSession moved = std::move(*it);
                g_state.sessions.erase(it);
                g_state.sessions.insert(g_state.sessions.begin(), std::move(moved));
            }
        }
    }

    SaveHistoryToDisk();
    RebuildHistoryList();
}

void UltronHistory_StartNewChat()
{
    LoadHistoryFromDisk();
    g_state.active_chat_id = 0;
    ClearActionButtons();
    UpdateRowClassesInPlace();
}

void UltronHistory_RegisterFontFamily(const char* font_family)
{
    if (!font_family || font_family[0] == '\0')
        return;

    g_state.inherited_font_family = font_family;
    ApplyInheritedFont();
}
