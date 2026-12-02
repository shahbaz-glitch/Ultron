#pragma once

// Public C++20 API shared by main.cpp and independently authored feature modules.
// This is a C++ header (not a C-compatible header) because callbacks expose SDL3
// and RmlUi event types.

#include <SDL3/SDL.h>
#include <RmlUi/Core/Event.h>

#include <cstdint>

using UltronActionCallback = void (*)();
using UltronUITaskCallback = void (*)(void* user_data);
using UltronUITaskCleanupCallback = void (*)(void* user_data);

// Return true from an SDL callback to consume the event and prevent the normal
// RmlUi SDL input handler from receiving it. Return false to observe/pass it on.
using UltronEventCallback = bool (*)(const SDL_Event* event, void* user_data);

// Return true from an RmlUi callback to stop propagation/default handling.
// The Rml::Event pointer is valid only for the duration of the callback.
using UltronRmlEventCallback = bool (*)(Rml::Event* event, void* user_data);

// Runs once per active frame on the UI thread before rendering.
// delta_seconds is clamped to avoid large jumps after app resume.
using UltronFrameCallback = void (*)(
    float delta_seconds,
    Uint64 now_ms,
    void* user_data);

// Register for every SDL event type. Otherwise register for a specific SDL type.
inline constexpr Uint32 ULTRON_EVENT_ANY = 0xFFFFFFFFu;

extern "C"
{
    bool Ultron_RegisterAction(
        const char* name,
        UltronActionCallback callback);

    bool Ultron_UnregisterAction(
        const char* name);

    // Register raw SDL3 events. The same module name may register multiple types.
    // Higher priority handlers run first. A true callback result consumes the event.
    bool Ultron_RegisterEventHandler(
        const char* name,
        Uint32 event_type,
        UltronEventCallback callback,
        void* user_data = nullptr,
        int priority = 0);

    // Register RmlUi element/document events such as click, dblclick, drag,
    // keydown, focus, transitionend, or an application-defined RmlUi event.
    // Event names are written without the RML 'on' prefix.
    bool Ultron_RegisterRmlEventHandler(
        const char* name,
        const char* event_name,
        UltronRmlEventCallback callback,
        void* user_data = nullptr,
        int priority = 0);

    // Removes all SDL and RmlUi event handlers registered under this module name.
    bool Ultron_UnregisterEventHandlers(
        const char* name);

    // Register a per-frame UI-thread callback for smooth animations/updates.
    // Higher priority callbacks run first. Module name must be unique.
    bool Ultron_RegisterFrameCallback(
        const char* name,
        UltronFrameCallback callback,
        void* user_data = nullptr,
        int priority = 0);

    // Removes the per-frame callback registered under this module name.
    bool Ultron_UnregisterFrameCallback(
        const char* name);

    // Thread-safe shutdown check for background workers (e.g. AI/audio threads).
    // Returns true while the app is running and accepting Ultron_PostToUI tasks.
    bool Ultron_IsRunning();

    // Allocate one SDL user-event type. Call after SDL has initialized.
    // Returns 0 on failure.
    Uint32 Ultron_RegisterCustomEventType();

    // Full-screen navigation API (closes active overlays automatically).
    bool Ultron_ShowDocument(
        const char* document_name,
        const char* rml_path = nullptr);

    bool Ultron_GoBack();

    bool Ultron_IsDocumentLoaded(
        const char* document_name);

    bool Ultron_IsActiveDocument(
        const char* document_name);

    // Overlay layer API: shows a separate .rml document on top of the active
    // base screen while automatically resetting touches/keyboard focus.
    // Pass rml_path = nullptr if the .rml was already auto-loaded from ui/.
    bool Ultron_ShowOverlay(
        const char* document_name,
        const char* rml_path = nullptr);

    // Hides a specific overlay by name, or the top-most overlay if document_name
    // is nullptr or empty.
    bool Ultron_HideOverlay(
        const char* document_name = nullptr);

    // Hides all currently open overlays.
    void Ultron_HideAllOverlays();

    // If document_name is nullptr or empty, returns true if ANY overlay is open.
    // Otherwise returns true if that specific overlay is currently open.
    bool Ultron_IsOverlayActive(
        const char* document_name = nullptr);

    // Returns true if document_name is currently the top-most visible overlay.
    bool Ultron_IsTopOverlay(
        const char* document_name);

    bool Ultron_SetElementClass(
        const char* element_id,
        const char* class_name,
        bool enabled);

    bool Ultron_SetElementText(
        const char* element_id,
        const char* text);

    bool Ultron_SetElementProperty(
        const char* element_id,
        const char* property_name,
        const char* value);

    bool Ultron_SetElementAttribute(
        const char* element_id,
        const char* attribute_name,
        const char* value);

    bool Ultron_RemoveElementAttribute(
        const char* element_id,
        const char* attribute_name);

    // Safe to call from a worker thread.
    // If this returns true and cleanup != nullptr, cleanup(user_data) is
    // guaranteed to run exactly once on the UI thread—either right after
    // callback executes or if the task is discarded during shutdown.
    // If this returns false, nothing was queued and the caller owns user_data.
    bool Ultron_PostToUI(
        UltronUITaskCallback callback,
        void* user_data,
        UltronUITaskCleanupCallback cleanup = nullptr);
}
