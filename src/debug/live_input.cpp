// SPDX-License-Identifier: GPL-2.0-or-later
#include "debug/live_input.h"
#include <SDL3/SDL.h>
#include <atomic>

#ifdef _WIN32
#define GOW3_EXPORT extern "C" __declspec(dllexport)
#else
#define GOW3_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace Gow3::LiveInput {
namespace {
std::atomic<SDL_WindowID> window_id;
std::atomic<SDL_JoystickID> gamepad_id;
SDL_Joystick* joystick; // owned by the main thread for the lifetime of this process

// Return a copy of the main thread's SDL error to the calling thread.
template <typename Fn>
const char* OnMainThread(Fn fn) {
    thread_local char error[256];
    error[0] = 0;
    struct { Fn fn; char* error; } request{fn, error};
    if (!window_id.load()) return "the SDL game window is not ready";
    const auto run = [](void* opaque) {
        auto& req = *static_cast<decltype(request)*>(opaque);
        const auto id = window_id.load();
        if (!id || !req.fn(id))
            SDL_strlcpy(req.error, id ? SDL_GetError() : "the SDL game window closed", sizeof(error));
    };
    if (!SDL_RunOnMainThread(run, &request, true)) return SDL_GetError();
    return *error ? error : nullptr;
}

bool OpenGamepad() {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.name = "gowscope";
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    const auto id = SDL_AttachVirtualJoystick(&desc);
    if (!id) return false;
    SDL_Gamepad* gamepad = SDL_OpenGamepad(id);
    if (!gamepad) {
        char error[256];
        SDL_strlcpy(error, SDL_GetError(), sizeof(error));
        SDL_DetachVirtualJoystick(id);
        return SDL_SetError("could not open the gowscope virtual gamepad: %s", error);
    }
    joystick = SDL_GetGamepadJoystick(gamepad);
    gamepad_id.store(id);
    return true;
}
} // namespace

void SetWindow(SDL_WindowID id) { window_id.store(id); }
SDL_JoystickID Gamepad() { return gamepad_id.load(); }

GOW3_EXPORT SDL_WindowID gow3_input_window() { return window_id.load(); }

GOW3_EXPORT const char* gow3_input_key(const char* name, int down) {
    return OnMainThread([&](SDL_WindowID id) {
        const auto scan = SDL_GetScancodeFromName(name);
        if (scan == SDL_SCANCODE_UNKNOWN) return false;
        if (down < 0) return true;
        SDL_Event event{};
        event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        event.key.windowID = id;
        event.key.scancode = scan;
        event.key.key = SDL_GetKeyFromScancode(scan, SDL_KMOD_NONE, false);
        event.key.mod = SDL_GetModState();
        event.key.down = down != 0;
        SDL_ClearError();
        return SDL_PushEvent(&event) || (*SDL_GetError() ? false : SDL_SetError("the keyboard event was filtered"));
    });
}

GOW3_EXPORT const char* gow3_input_pad(Uint32 buttons, Uint32 sticks, Uint32 triggers) {
    return OnMainThread([&](SDL_WindowID) {
        if (!joystick && !OpenGamepad()) return false;
        for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; ++i) {
            if (!SDL_SetJoystickVirtualButton(joystick, i, (buttons & (1u << i)) != 0)) return false;
        }
        for (int i = 0; i < SDL_GAMEPAD_AXIS_COUNT; ++i) {
            const bool trigger = i >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
            const int value = trigger ? (triggers & (1u << (i - SDL_GAMEPAD_AXIS_LEFT_TRIGGER)) ? 32767 : -32768)
                                      : int((sticks >> (8 * i)) & 255) * 256 - 32768;
            if (!SDL_SetJoystickVirtualAxis(joystick, i, Sint16(value))) return false;
        }
        const auto hint = SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS;
        const bool background = !SDL_GetKeyboardFocus() && !SDL_GetHintBoolean(hint, false);
        const bool configured = SDL_GetHint(hint) != nullptr;
        if (background && !SDL_SetHintWithPriority(hint, "1", SDL_HINT_OVERRIDE)) return false;
        SDL_UpdateJoysticks();
        if (background) {
            if (configured) SDL_SetHintWithPriority(hint, "0", SDL_HINT_OVERRIDE);
            else SDL_ResetHint(hint);
        }
        return true;
    });
}
} // namespace Gow3::LiveInput
