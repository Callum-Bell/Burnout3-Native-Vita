// trigger_rumble.h -- TRIGGER RUMBLE on Xbox One / Series controllers on Windows.
// SDL 3.4.2's default Windows controller path (XInput) has no trigger motors (SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN is
// false), so SDL_RumbleGamepadTriggers is never sent. SDL's RawInput driver (SDL_HINT_JOYSTICK_RAWINPUT) with its XInput /
// Windows.Gaming.Input correlation (SDL_HINT_JOYSTICK_RAWINPUT_CORRELATE_XINPUT) reaches them. The hints are normal priority,
// so SDL_JOYSTICK_RAWINPUT=0 (or ..._CORRELATE_XINPUT=0) in the environment still wins. Both are set before SDL_Init, by the
// game's window (src/b3replay/live.cpp) and the launcher (src/b3launcher/main.cpp), only when pc_settings.ini's
// rumble_triggers is on. Not on other systems. Applies at the next start. Header only; needs SDL3's headers.
#ifndef B3PORT_TRIGGER_RUMBLE_H
#define B3PORT_TRIGGER_RUMBLE_H

#include <SDL3/SDL_hints.h>

namespace b3port {

// The rule, pure (tests): the RawInput controller path is asked for exactly on Windows with TRIGGER RUMBLE on
constexpr bool trigger_rumble_rawinput(bool rumble_triggers, bool windows) { return windows && rumble_triggers; }

// Before SDL_Init: sets both hints when the rule says so. Returns whether it did (for the log line).
inline bool apply_trigger_rumble_hints(bool rumble_triggers) {
#ifdef _WIN32
    constexpr bool windows = true;
#else
    constexpr bool windows = false;
#endif
    if (!trigger_rumble_rawinput(rumble_triggers, windows)) return false;
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT_CORRELATE_XINPUT, "1");
    return true;
}

}  // namespace b3port

#endif
