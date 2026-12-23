// The live window as the native game's pad: src/b3replay/nativepad.h.
#include "nativepad.h"
#include "photomode.h"
#include "replaycams.h"   // the replay viewer's actions

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../native/input_keys_sdl.h"
#include "garagecam.h"
#include "orbitcam.h"
#include "menumouse.h"
#include "photomode.h"

namespace b3replay {

namespace {

// prompts.h keeps SDL's values for its pure mapping
static_assert(kSdlTypePS3 == SDL_GAMEPAD_TYPE_PS3 && kSdlTypePS4 == SDL_GAMEPAD_TYPE_PS4 && kSdlTypePS5 == SDL_GAMEPAD_TYPE_PS5);
// input_bindings.h pad_family keeps SDL's values too
static_assert(b3native::input::kSdlPadXbox360 == SDL_GAMEPAD_TYPE_XBOX360 && b3native::input::kSdlPadXboxOne == SDL_GAMEPAD_TYPE_XBOXONE &&
              b3native::input::kSdlPadPS3 == SDL_GAMEPAD_TYPE_PS3 && b3native::input::kSdlPadPS4 == SDL_GAMEPAD_TYPE_PS4 &&
              b3native::input::kSdlPadPS5 == SDL_GAMEPAD_TYPE_PS5 && b3native::input::kSdlPadSwitchPro == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO &&
              b3native::input::kSdlPadJoyConPair == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR &&
              b3native::input::kSdlPadGameCube == SDL_GAMEPAD_TYPE_GAMECUBE);
static_assert(kSdlLabelA == SDL_GAMEPAD_BUTTON_LABEL_A && kSdlLabelB == SDL_GAMEPAD_BUTTON_LABEL_B &&
              kSdlLabelCross == SDL_GAMEPAD_BUTTON_LABEL_CROSS);

// a gamepad's kind for the prompts, by its model (PS4 / PS5: the modern PlayStation) else its bottom face button's
// label (SDL3: positions are fixed, labels vary); prompts.h prompt_device_for_pad
PromptDevice device_of(SDL_JoystickID id) {
    SDL_GamepadButtonLabel label = SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
    SDL_GamepadType type = SDL_GAMEPAD_TYPE_UNKNOWN;
    if (SDL_Gamepad* g = SDL_GetGamepadFromID(id)) {
        label = SDL_GetGamepadButtonLabel(g, SDL_GAMEPAD_BUTTON_SOUTH);
        type = SDL_GetGamepadType(g);
    } else {
        type = SDL_GetGamepadTypeForID(id);
        label = SDL_GetGamepadButtonLabelForType(type, SDL_GAMEPAD_BUTTON_SOUTH);
    }
    return prompt_device_for_pad(int(type), int(label));
}

double now_s() { return double(SDL_GetTicks()) / 1000.0; }

// the keys that type on the on-screen keyboard (SDL scancodes = USB HID usages): letters, digits, Enter, Backspace,
// space and the punctuation keys, the keypad's digits, Shift; they do not press pad buttons meanwhile
bool typing_key(SDL_Scancode s) {
    return (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_0) || s == SDL_SCANCODE_RETURN || s == SDL_SCANCODE_BACKSPACE ||
           (s >= SDL_SCANCODE_SPACE && s <= SDL_SCANCODE_SLASH) || (s >= SDL_SCANCODE_KP_DIVIDE && s <= SDL_SCANCODE_KP_PERIOD) ||
           s == SDL_SCANCODE_LSHIFT || s == SDL_SCANCODE_RSHIFT || s == SDL_SCANCODE_NONUSBACKSLASH;
}

void window_fraction(SDL_WindowID id, float x, float y, float& fx, float& fy) {
    int w = 0, h = 0;
    if (SDL_Window* win = SDL_GetWindowFromID(id)) SDL_GetWindowSize(win, &w, &h);
    fx = w > 0 ? x / float(w) : 0.0f;
    fy = h > 0 ? y / float(h) : 0.0f;
}

}  // namespace

NativePad& NativePad::instance() {
    static NativePad p;
    return p;
}

void NativePad::enable() {
    if (enabled_.exchange(true)) return;
    if (const char* e = std::getenv("B3NATIVE_TEST_PAD"); e && *e) {   // a scripted pad (checks only)
        const std::string v = e;
        const int t = v == "xbox" ? int(SDL_GAMEPAD_TYPE_XBOXONE) : v == "ps" ? int(SDL_GAMEPAD_TYPE_PS5)
                    : v == "switch" ? int(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO) : v == "generic" ? int(SDL_GAMEPAD_TYPE_STANDARD) : -1;
        std::lock_guard<std::mutex> l(mu_);
        test_pad_type_ = t;
        if (t >= 0) pad_type_[0] = t;
        std::printf("[b3pad] test pad: %s (SDL gamepad type %d), player 1's%s\n", e, t, t < 0 ? ": unknown (xbox, ps, switch, generic): none" : "");
    }
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) std::fprintf(stderr, "[b3pad] no gamepads: %s\n", SDL_GetError());
    std::printf("[b3pad] the window is the game's pad: keys (docs/mac.md) and SDL gamepads\n");
    std::fflush(stdout);
}

bool NativePad::handle(const SDL_Event& e) {
    if (!enabled_) return false;
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED: {
        if (SDL_Gamepad* g = SDL_OpenGamepad(e.gdevice.which)) {
            std::lock_guard<std::mutex> l(mu_);
            open_.push_back(g);
            seats_.added(e.gdevice.which);   // pad2: player 1's, player 2's, or waiting (composed into player 1's)
            const bool p2 = seats_.role(e.gdevice.which) == b3native::input::PadSeats::Role::Player2;
            if (!p2) tracker_.press(device_of(e.gdevice.which), now_s());   // a pad just connected is the one about to be used
            pad_used(e.gdevice.which);   // padlayout
            // the prompts are player 1's device's (pad2: one family on screen, from player 1's inputs), so player 2's
            // line says whose they are (a DualSense's line read "prompts: Xbox": player 1's Xbox pad)
            std::printf("[b3pad] gamepad: %s, %s (%s: %s)\n", SDL_GetGamepadName(g) ? SDL_GetGamepadName(g) : "?",
                        p2 ? "player 2 (port 2 connected)" : "player 1", p2 ? "on-screen prompts: player 1's" : "prompts",
                        prompt_device_name(tracker_.active()));
            std::fflush(stdout);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {   // the prompts follow the device in use (only observed: the state is polled)
        std::lock_guard<std::mutex> l(mu_);
        if (capture_ == 2) {   // a rebind takes the button
            Capture c;
            c.in = {b3native::input::Device::Gamepad, 0, b3native::input::pad_input_of_button(e.gbutton.button)};
            if (c.in.pad != b3native::input::PadInput::None) capture_got(c);
            return true;
        }
        if (capture_ == 1 && (e.gbutton.button == SDL_GAMEPAD_BUTTON_EAST || e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK)) {
            Capture c;   // a keyboard rebind cancelled from a pad
            c.cancel = true;
            capture_got(c);
            return true;
        }
        if (seats_.drives_player1(e.gbutton.which)) tracker_.press(device_of(e.gbutton.which), now_s());   // pad2: player 1's
        pad_used(e.gbutton.which);   // padlayout
        MenuMouse::instance().other_device(now_s());
        return false;
    }
    case SDL_EVENT_MOUSE_MOTION: {   // menumouse.h
        float x, y;
        window_fraction(e.motion.windowID, e.motion.x, e.motion.y, x, y);
        MenuMouse::instance().move(x, y, now_s());
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        float x, y;
        window_fraction(e.button.windowID, e.button.x, e.button.y, x, y);
        MenuMouse::instance().move(x, y, now_s());
        MenuMouse::instance().button(e.button.button, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN, now_s());
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            std::lock_guard<std::mutex> l(mu_);
            if (capture_ && e.button.button == SDL_BUTTON_RIGHT) {   // a right click cancels a rebind
                Capture c;
                c.cancel = true;
                capture_got(c);
            }
            tracker_.press(PromptDevice::kKeyboard, now_s());   // the mouse is the keyboard's companion: its caps stay
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
        wheel_acc_ += e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y;
        const int steps = int(wheel_acc_);
        wheel_acc_ -= float(steps);
        if (steps) {
            MenuMouse::instance().wheel(steps, now_s());
            std::lock_guard<std::mutex> l(mu_);
            tracker_.press(PromptDevice::kKeyboard, now_s());
        }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT: {   // typed text while the game's keyboard is up
        if (text_mode_ && e.text.text) type(e.text.text);
        if (composing_) committed_at_ = now_s();   // an input method's commit
        composing_ = false;
        return true;
    }
    case SDL_EVENT_TEXT_EDITING: {   // an input method's composition (Enter then commits it)
        composing_ = e.edit.text && *e.edit.text;
        return true;
    }
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE: {   // pad1: gyro steering's samples
        for (Motion& m : motion_)
            if (m.id == e.gsensor.which && m.sensors) b3native::input::feed_gyro_event(m.steer, e);
        return true;
    }
    case SDL_EVENT_GAMEPAD_REMOVED: {
        for (auto it = motion_.begin(); it != motion_.end(); ++it)   // pad1 (gone: nothing to put back)
            if (it->id == e.gdevice.which) { motion_.erase(it); break; }
        std::lock_guard<std::mutex> l(mu_);
        for (auto it = open_.begin(); it != open_.end(); ++it)
            if (SDL_GetGamepadID(*it) == e.gdevice.which) { SDL_CloseGamepad(*it); open_.erase(it); break; }
        const bool was_p2 = seats_.role(e.gdevice.which) == b3native::input::PadSeats::Role::Player2;
        const bool had_p1 = seats_.any_player1_pad();
        seats_.removed(e.gdevice.which);   // pad2: its seat empties (or the oldest waiting pad takes it)
        if (had_p1 && !seats_.any_player1_pad()) tracker_.pads_gone(keyboard_used_, now_s());
        for (auto it = rumbling_.begin(); it != rumbling_.end(); ++it)
            if (it->id == e.gdevice.which) { rumbling_.erase(it); break; }
        if (was_p2 || seats_.pads() != 0) {
            std::printf("[b3pad] gamepad removed (%s); port 2 %s\n", was_p2 ? "player 2" : "player 1",
                        seats_.port2_connected() ? "connected" : "empty");
            std::fflush(stdout);
        }
        return true;
    }
    default: {
        if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP)
            page_key(std::uint16_t(e.key.scancode), e.type == SDL_EVENT_KEY_DOWN);
        if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) page_keys_ = 0;
        if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) focused_ = false;
        if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) MenuMouse::instance().focus_lost();   // no stuck right-button drag
        if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) focused_ = true;
        std::lock_guard<std::mutex> l(mu_);
        if (capture_ && e.type == SDL_EVENT_KEY_DOWN) {   // a rebind takes the key (ups still reach the pad)
            if (e.key.repeat) return true;
            if (e.key.scancode == SDL_SCANCODE_ESCAPE) {
                Capture c;
                c.cancel = true;
                capture_got(c);
                return true;
            }
            // any key, the modifier keys themselves too (a Ctrl + key is not one key)
            if (capture_ == 1 && (e.key.scancode >= SDL_SCANCODE_LCTRL || !(e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI))) &&
                !b3native::input::key_reserved(std::uint16_t(e.key.scancode))) {
                Capture c;
                c.in = {b3native::input::Device::Keyboard, std::uint16_t(e.key.scancode), b3native::input::PadInput::None};
                capture_got(c);
            }
            return true;
        }
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && !shortcut_mods_locked(e.key.mod) &&
            !(text_mode_ && typing_key(e.key.scancode)) &&   // not while a name is typed
            (b3native::input::port_actions_of_key(controls_.port, std::uint16_t(e.key.scancode)) >> int(b3native::input::PortAction::Restart) & 1))
            ask_restart("INSTANT RESTART key");   // INSTANT RESTART (when on); rebind2: whatever key it is on
        // SHIFT UP / SHIFT DOWN (counted; native_play applies them in a manual race only); the key goes on
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && !shortcut_mods_locked(e.key.mod) && !(text_mode_ && typing_key(e.key.scancode))) {
            const std::uint64_t m = b3native::input::port_actions_of_key(controls_.port, std::uint16_t(e.key.scancode));
            if (m >> int(b3native::input::PortAction::ShiftUp) & 1) shift_press(true, "key");
            if (m >> int(b3native::input::PortAction::ShiftDown) & 1) shift_press(false, "key");
            if (m >> int(b3native::input::PortAction::Replay) & 1) replay_presses_.fetch_add(1);   // replayview
        }
        if ((e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) && !e.key.repeat && !shortcut_mods_locked(e.key.mod) &&
            !(text_mode_ && typing_key(e.key.scancode)))
            party_key(std::uint16_t(e.key.scancode), e.type == SDL_EVENT_KEY_DOWN);
        // the replay viewer's keys (while the game's replay plays; the game reads no input then)
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && !shortcut_mods_locked(e.key.mod) && !(text_mode_ && typing_key(e.key.scancode))) {
            const std::uint64_t m = b3native::input::port_actions_of_key(controls_.port, std::uint16_t(e.key.scancode));
            const b3native::input::PortAction acts[5] = {b3native::input::PortAction::ReplayCameraPrev, b3native::input::PortAction::ReplayCameraNext,
                                                         b3native::input::PortAction::ReplayCarPrev, b3native::input::PortAction::ReplayCarNext,
                                                         b3native::input::PortAction::ReplayFreeCamera};
            bool mine = false;
            for (int k = 0; k < 5; ++k)
                if (m >> int(acts[k]) & 1) { replay_action(k, "key"); mine = true; }
            if (mine && replay_showing_.load()) return true;   // (while the game's replay is watched the key is the viewer's alone)
        }
        // the TIME OF DAY key on a track page (race_time.h) is the port's alone (its downs never reach the game)
        if (e.type == SDL_EVENT_KEY_DOWN && race_page_.load() && race_keys_safe_ && !shortcut_mods_locked(e.key.mod) && !(text_mode_ && typing_key(e.key.scancode)) &&
            (b3native::input::port_actions_of_key(controls_.port, std::uint16_t(e.key.scancode)) >> int(b3native::input::PortAction::RaceTime) & 1)) {
            if (!e.key.repeat) {
                race_time_press("key");
                tracker_.press(PromptDevice::kKeyboard, now_s());
                keyboard_used_ = true;
            }
            return true;
        }
        // the CAR PAINT PANEL key on SELECT CAR (paint_select.h) is the port's alone
        if (e.type == SDL_EVENT_KEY_DOWN && paint_page_.load() >= 0 && paint_keys_safe_ && !shortcut_mods_locked(e.key.mod) &&
            !(text_mode_ && typing_key(e.key.scancode)) &&
            (b3native::input::port_actions_of_key(controls_.port, std::uint16_t(e.key.scancode)) >> int(b3native::input::PortAction::PaintPanel) & 1)) {
            if (!e.key.repeat) {
                paint_press("key");
                tracker_.press(PromptDevice::kKeyboard, now_s());
                keyboard_used_ = true;
            }
            return true;
        }
        if (e.type == SDL_EVENT_KEY_DOWN && text_mode_ && typing_key(e.key.scancode) && !shortcut_mods_locked(e.key.mod)) {
            // a typing key while the game's keyboard is up: text, not a pad button (key ups still reach the pad, so a
            // key held when the keyboard came up is released) settingsui
            const bool enter = e.key.scancode == SDL_SCANCODE_RETURN || e.key.scancode == SDL_SCANCODE_KP_ENTER;
            const bool ime_enter = enter && (composing_ || now_s() - committed_at_ < 0.1);
            if ((!e.key.repeat || e.key.scancode == SDL_SCANCODE_BACKSPACE) && !(composing_ && e.key.scancode == SDL_SCANCODE_BACKSPACE)) {
                if (e.key.scancode == SDL_SCANCODE_BACKSPACE) text_.push_back(8);
                if (enter && !ime_enter) text_.push_back(10);
            }
            if (!e.key.repeat) { tracker_.press(PromptDevice::kKeyboard, now_s()); keyboard_used_ = true; }
            MenuMouse::instance().other_device(now_s());
            return true;
        }
        // each player's keys with the other's map: a Ctrl one of them plays with is no window shortcut for either
        const bool used = b3native::input::handle_sdl_event(keys_, e, &keys2_);
        b3native::input::handle_sdl_event(keys2_, e, &keys_);   // player 2's keys (none by default)
        // a shortcut's key (screenshot, fullscreen, ...) that is no game key does not make the prompts the keyboard's
        const std::uint16_t sc = std::uint16_t(e.key.scancode);
        const auto game_key = [&]() {
            for (const auto* km : {&keys_.map(), &keys2_.map()})
                for (const b3native::input::KeyBinding& k : *km)
                    if (k.scancode == sc) return true;
            return false;
        };
        const bool shortcut_only = e.type == SDL_EVENT_KEY_DOWN && b3native::input::port_actions_of_key(controls_.port, sc) != 0 && !game_key();
        if (used && e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && !shortcut_only) {   // a game key
            tracker_.press(PromptDevice::kKeyboard, now_s());
            keyboard_used_ = true;
            MenuMouse::instance().other_device(now_s());
        }
        return used;
    }
    }
}

void NativePad::poll_gamepads() {
    if (!enabled_) return;
    PhotoPad photo;   // photo mode (photomode.h): the sticks, triggers and buttons as they are, L3 / R3 too
    std::unique_lock<std::mutex> l(mu_);
    std::array<std::uint8_t, 32> all = b3native::input::neutral_sample();
    std::array<std::uint8_t, 32> two = b3native::input::neutral_sample();
    std::array<float, b3native::input::kPortActions> port_amt{};
    const double t = now_s();
    std::vector<std::pair<SDL_Gamepad*, int>> ports;   // each pad's port (0 player 1's, 1 player 2's)
    float garage_x = 0, garage_y = 0;                  // player 1's right stick (the pad pushed furthest)
    float orbit_x[2] = {}, orbit_y[2] = {};            // each player's free right stick (the pad pushed furthest)
    int section = 0;                                   // player 1's right stick up / down (the page's sections)
    bool race_held = false, race_any = false, race_taken = false;   // the TIME OF DAY chord held on the track page / at all / withheld
    float replay_amt[5] = {};   // the replay viewer's actions on player 1's pads (read before they are taken)
    for (SDL_Gamepad* g : open_) {
        const SDL_JoystickID id = SDL_GetGamepadID(g);
        const bool p1 = seats_.role(id) != b3native::input::PadSeats::Role::Player2;   // pad2: player 2's is its own report
        if (p1) {
            const int ry = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY);
            const int was = section_stick_.load();   // past 60 % to start, back under 40 % to end
            if (ry < -19660 || (was == 1 && ry < -13107)) section |= 1;
            if (ry > 19660 || (was == 2 && ry > 13107)) section |= 2;
        }
        ports.emplace_back(g, p1 ? 0 : 1);
        // a stick or trigger past half way, held (prompts.h PromptDeviceTracker: the hysteresis); pad2: player 1's
        bool past_half = false;
        for (SDL_GamepadAxis a : {SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY,
                                  SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER}) {
            const int v = SDL_GetGamepadAxis(g, a);
            past_half = past_half || v > 16384 || v < -16384;
        }
        if (p1) tracker_.axis(device_of(id), past_half, t);
        if (past_half) pad_used(id);   // padlayout
        b3native::input::GamepadState s = b3native::input::gamepad_state(g);
        {   // pad1: gyro steering (opt-in, per player; off: s untouched)
            const b3native::input::GyroControls& gy = controls_.player[p1 ? 0 : 1].gyro;
            Motion& m = motion_of(id);
            const bool want = gy.mode != 0 && SDL_GamepadHasSensor(g, SDL_SENSOR_GYRO);
            if (want != m.sensors) {
                const bool accel = SDL_GamepadHasSensor(g, SDL_SENSOR_ACCEL);
                const bool ok = SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_GYRO, want);
                if (accel) SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_ACCEL, want);
                m.sensors = want;
                m.steer.reset();
                m.recentre_prev = false;
                const std::string why = want && !ok ? std::string(": the sensor did not start: ") + SDL_GetError() : std::string();
                std::printf("[b3pad] gyro steering %s: %s (player %d)%s%s\n", want ? "on" : "off", SDL_GetGamepadName(g) ? SDL_GetGamepadName(g) : "?",
                            p1 ? 1 : 2, want ? (accel ? ", with its accelerometer" : ", gyroscope only") : "", why.c_str());
                std::fflush(stdout);
            }
            if (m.sensors) {
                if (b3native::input::apply_gyro(s, m.steer, gy, keys_.driving(), keys_.driving() && !drive_prev_, m.recentre_prev)) {
                    std::printf("[b3pad] gyro: recentred (player %d)\n", p1 ? 1 : 2);
                    std::fflush(stdout);
                }
                static const bool log = [] { const char* e = std::getenv("B3NATIVE_GYRO_LOG"); return e && *e && *e != '0'; }();
                const std::uint64_t now = SDL_GetTicks();
                if (log && now - m.log_ms >= 500) {
                    m.log_ms = now;
                    std::printf("[b3pad] gyro: player %d %s %.1f deg -> steer %.3f%s\n", p1 ? 1 : 2, gy.axis ? "yaw" : "roll",
                                double(m.steer.angle(b3native::pad::GyroAxis(gy.axis)) * 180.0f / b3native::pad::kPi),
                                double(m.steer.steer(b3native::pad::GyroAxis(gy.axis), gy.sensitivity, gy.dead_zone)),
                                keys_.driving() ? "" : " (not driving: unused)");
                    std::fflush(stdout);
                }
            }
        }
        if (capture_ == 2) {   // a stick or trigger pushed past half way, from rest, is a rebind's input
            auto it = std::find_if(capture_rest_.begin(), capture_rest_.end(), [id](const auto& r) { return r.first == id; });
            if (it == capture_rest_.end()) { capture_rest_.push_back({id, {}}); it = capture_rest_.end() - 1; }
            for (int k = 0; k < 10; ++k) {
                const auto in = b3native::input::PadInput(int(b3native::input::PadInput::LeftXNeg) + k);
                const float a = b3native::input::pad_input_amount(s, in, 0.24f);
                if (a < 0.3f) it->second[std::size_t(k)] = true;
                else if (a > 0.6f && it->second[std::size_t(k)]) {
                    Capture c;
                    c.in = {b3native::input::Device::Gamepad, 0, in};
                    capture_got(c);
                    break;
                }
            }
        }
        // the seat's bindings (player 1's for player 1's and the waiting pads); padlayout: the player's layout for this
        // pad's type (Auto), in the context the game is in (driving / menus, as the keys')
        if (p1) {   // on a track page (race_time.h) the TIME OF DAY chord is taken out of the game's report, and stays
                    // taken until it is released when the page goes meanwhile (CAR SERIES)
            const bool held = b3native::input::port_pad_amount(s, controls_.port, b3native::input::PortAction::RaceTime, 0.24f) >= 0.5f;
            if (capture_ == 0 && race_pad_safe_ && race_chord_.take(held, race_page_.load())) {
                b3native::input::take_port_chord(s, controls_.port, b3native::input::PortAction::RaceTime, 0.24f);
                race_taken = true;
                race_held = race_held || race_page_.load();
            }
            race_any = race_any || held;
            // while the game's replay is watched, the viewer's five bindings are read here and taken out of the game's
            // report (whatever context the game's input is in: the D-pad and Start never reach a menu under it)
            replay_take(s, replay_amt);
        }
        b3native::input::GamepadTuning tuning;   // ANALOG TRIGGERS
        tuning.analog_pedals = analog_pedals_.load();
        const auto one = b3native::input::gamepad_sample(s, controls_.player[p1 ? 0 : 1], tuning,
                                                         keys_.driving() ? b3native::input::KeyCtx::Drive : b3native::input::KeyCtx::Menu,
                                                         b3native::input::pad_family(int(SDL_GetGamepadType(g))));
        {   // orbitcam.h: the physical right stick, of a pad whose bindings leave it free while driving
            const int pl = p1 ? 0 : 1;
            const float rx = std::clamp(float(s.right_x) / 32767.0f, -1.0f, 1.0f), ry = std::clamp(float(s.right_y) / 32767.0f, -1.0f, 1.0f);
            const bool bound = b3native::input::right_stick_bound(
                b3native::input::pad_bindings(controls_.player[std::size_t(pl)], b3native::input::pad_family(int(SDL_GetGamepadType(g)))),
                b3native::input::KeyCtx::Drive, pl == 0 ? &controls_.port : nullptr);   // (the shortcuts are player 1's pads')
            if (capture_ == 0 && !bound && rx * rx + ry * ry > orbit_x[pl] * orbit_x[pl] + orbit_y[pl] * orbit_y[pl]) {
                orbit_x[pl] = rx;
                orbit_y[pl] = ry;
            }
        }
        if (!p1) {   // pad2: player 2's pad (port 2); not photo mode's (player 1's camera)
            two = one;
            continue;
        }
        all = b3native::input::merge_samples(all.data(), one.data());
        {   // garagecam.h: the physical right stick, before the bindings
            const float rx = std::clamp(float(s.right_x) / 32767.0f, -1.0f, 1.0f), ry = std::clamp(float(s.right_y) / 32767.0f, -1.0f, 1.0f);
            if (capture_ == 0 && rx * rx + ry * ry > garage_x * garage_x + garage_y * garage_y) {
                garage_x = rx;
                garage_y = ry;
            }
        }
        // the port actions' gamepad bindings (a chord: its inputs held together), the largest over player 1's pads
        for (int a = 0; a < b3native::input::kPortActions; ++a) {
            const auto pa = b3native::input::PortAction(a);
            if (controls_.port.pad[std::size_t(a)].empty()) continue;
            port_amt[std::size_t(a)] = std::max(port_amt[std::size_t(a)],
                                                b3native::input::port_pad_amount(s, controls_.port, pa, b3native::input::port_analog(pa) ? 0.0f : 0.24f));
        }
    }
    pads_ = all;
    if (race_chord_.end_poll(race_taken, race_any, race_held)) race_time_press("gamepad");   // a press begun on the page
    GarageCam::instance().set_window_stick(garage_x, garage_y);
    for (int pl = 0; pl < 2; ++pl) OrbitCam::instance().set_window_stick(pl, orbit_x[pl], orbit_y[pl]);
    section_stick_.store(section == 3 ? 0 : section);   // settingsui
    {   // each player's pad (the last used; else the first open one) and the layout it gets, logged on a change
        for (int p = 0; p < 2; ++p) {
            int type = -1;
            for (SDL_Gamepad* g : open_) {
                const SDL_JoystickID id = SDL_GetGamepadID(g);
                const bool mine = p == 0 ? seats_.role(id) != b3native::input::PadSeats::Role::Player2
                                         : seats_.role(id) == b3native::input::PadSeats::Role::Player2;
                if (!mine) continue;
                if (type < 0 || id == active_pad_[std::size_t(p)]) type = int(SDL_GetGamepadType(g));
            }
            if (p == 0 && type < 0 && test_pad_type_ >= 0) type = test_pad_type_;   // the scripted pad (checks)
            pad_type_[std::size_t(p)] = type;
            const b3native::input::PlayerControls& pc = controls_.player[std::size_t(p)];
            const int shown = type < 0 ? -1 : int(pc.layout) * 16 + int(b3native::input::pad_family(type));
            if (shown != layout_logged_[std::size_t(p)] && type >= 0) {
                const b3native::input::PadStyle fam = b3native::input::pad_family(type);
                std::printf("[b3pad] controller layout: player %d %s\n", p + 1, b3native::input::layout_text(pc, fam, true).c_str());
                std::fflush(stdout);
            }
            layout_logged_[std::size_t(p)] = shown;
        }
    }
    {
        using PA = b3native::input::PortAction;
        const auto amt = [&](PA a) { return port_amt[std::size_t(a)]; };
        const auto btn = [&](PA a) { return amt(a) >= 0.5f && capture_ == 0; };
        // photo mode (photomode.h): the camera's axes as the difference of the bound halves (its dead zone applies),
        // the rest as buttons
        photo.lx = amt(PA::PhotoRight) - amt(PA::PhotoLeft);
        photo.ly = amt(PA::PhotoBackward) - amt(PA::PhotoForward);
        photo.rx = amt(PA::PhotoLookRight) - amt(PA::PhotoLookLeft);
        photo.ry = amt(PA::PhotoLookDown) - amt(PA::PhotoLookUp);
        photo.rt = amt(PA::PhotoUp);
        photo.lt = amt(PA::PhotoDown);
        if (capture_ != 0) photo.lx = photo.ly = photo.rx = photo.ry = photo.rt = photo.lt = 0.0f;
        photo.south = btn(PA::PhotoFast);
        photo.slow = btn(PA::PhotoSlow);
        photo.west = btn(PA::PhotoReset);
        photo.north = btn(PA::PhotoHelp);
        photo.east = btn(PA::PhotoExit);
        photo.l1 = btn(PA::PhotoRollLeft);
        photo.r1 = btn(PA::PhotoRollRight);
        photo.up = btn(PA::PhotoNarrower);
        photo.down = btn(PA::PhotoWider);
        photo.left = btn(PA::PhotoFocusNear);
        photo.right = btn(PA::PhotoFocusFar);
        photo.back = btn(PA::PhotoDof);
        photo.start = btn(PA::PhotoBlurCycle);
        photo.blur_less = btn(PA::PhotoBlurLess);
        photo.blur_more = btn(PA::PhotoBlurMore);
        photo.target = btn(PA::PhotoTarget);
        photo.motion = btn(PA::PhotoMotion);   // photoblur
        photo.shutter_faster = btn(PA::PhotoShutterFaster);
        photo.shutter_slower = btn(PA::PhotoShutterSlower);
        photo.toggle = btn(PA::PhotoMode);
        // the INSTANT RESTART chord on player 1's pads (Select + Start; when on); the window's shortcuts: edges
        const bool combo = btn(PA::Restart);
        if (combo && !combo_prev_) ask_restart("INSTANT RESTART buttons");
        combo_prev_ = combo;
        // SHIFT UP / SHIFT DOWN on player 1's pads (edges)
        const bool su = btn(PA::ShiftUp), sd = btn(PA::ShiftDown);
        if (su && !shift_up_prev_) shift_press(true, "gamepad");
        if (sd && !shift_down_prev_) shift_press(false, "gamepad");
        shift_up_prev_ = su;
        shift_down_prev_ = sd;
        const bool rv = btn(PA::Replay);   // REPLAY on player 1's pads (edges)
        if (rv && !replay_prev_) replay_presses_.fetch_add(1);
        replay_prev_ = rv;
        std::uint64_t held = 0;
        for (PA a : {PA::Fullscreen, PA::Screenshot, PA::BugReport, PA::HdTextures})
            if (btn(a)) held |= std::uint64_t(1) << int(a);
        port_pad_edges_ |= held & ~port_pad_prev_;
        port_pad_prev_ = held;
        {   // the replay viewer's actions on player 1's pads (edges), while the game's replay plays only
            replay_edges(replay_amt, replay_pad_prev_, "gamepad");   // (read before the bindings were taken)
        }
        {   // PARTY MODES' buttons on player 1's pads (chords as bound; none by default)
            const bool moon = btn(PA::PartyMoonJump), crash = btn(PA::PartyCrash), ai = btn(PA::PartyAiDriver);
            party_moon_pad_.store(moon);
            if (crash && !party_pad_prev_[1]) party_crash_.fetch_add(1);
            if (ai && !party_pad_prev_[2]) party_ai_.fetch_add(1);
            party_pad_prev_[0] = moon;
            party_pad_prev_[1] = crash;
            party_pad_prev_[2] = ai;
        }
    }
    have_pad2_ = seats_.port2_connected();
    pad2_ = two;
    have_pads_ = seats_.any_player1_pad();   // (one pad or none: !open_.empty())
    photo.connected = have_pads_;
    drive_prev_ = keys_.driving();
    l.unlock();
    PhotoMode::instance().pad(photo);
    give_rumble(ports);
    give_triggers(ports);
}

NativePad::Motion& NativePad::motion_of(SDL_JoystickID id) {
    for (Motion& m : motion_)
        if (m.id == id) return m;
    motion_.push_back(Motion{});
    motion_.back().id = id;
    return motion_.back();
}

void NativePad::set_trigger_game(int port, const b3native::pad::TriggerGame& g) {
    if (port < 0 || port > 1) return;
    std::lock_guard<std::mutex> l(mu_);
    trigger_game_[port] = g;
}

// pad1 (window thread): each DualSense given its port's trigger effects when they change (the controller keeps an
// effect until the next one). Off and never on: nothing is sent. B3NATIVE_TRIGGER_LOG=1: each change.
void NativePad::give_triggers(const std::vector<std::pair<SDL_Gamepad*, int>>& pads) {
    const bool on = triggers_on_.load();
    const int strength = triggers_strength_.load();
    const std::uint64_t now = SDL_GetTicks();
    b3native::pad::TriggerGame game[2];
    std::uint8_t roles[2][2] = {};
    {
        std::lock_guard<std::mutex> l(mu_);
        for (int p = 0; p < 2; ++p) {
            game[p] = trigger_game_[p];
            game[p].active = game[p].active && on && keys_.driving();
            // a DualSense's layout (Auto: the PlayStation one; its triggers are the pedals, as the Xbox one's)
            const auto& b = b3native::input::pad_bindings(controls_.player[std::size_t(p)], b3native::input::PadStyle::PlayStation);
            roles[p][0] = b3native::input::trigger_role(b, false);
            roles[p][1] = b3native::input::trigger_role(b, true);
        }
    }
    static const bool log = [] { const char* e = std::getenv("B3NATIVE_TRIGGER_LOG"); return e && *e && *e != '0'; }();
    for (const auto& [g, port] : pads) {
        if (SDL_GetGamepadType(g) != SDL_GAMEPAD_TYPE_PS5) continue;
        Motion& m = motion_of(SDL_GetGamepadID(g));
        const b3native::pad::TriggerPair fx = m.fx.step(game[port], b3native::pad::TriggerRole(roles[port][0]),
                                                        b3native::pad::TriggerRole(roles[port][1]), strength, now);
        const b3native::pad::Ds5Block block = b3native::pad::ds5_trigger_block(fx.left, fx.right);
        if (!m.fx_sent && block == b3native::pad::ds5_triggers_off()) continue;   // never touched: leave the pad alone
        if (m.fx_sent && block == m.fx_last) continue;
        const bool ok = SDL_SendGamepadEffect(g, block.data(), int(block.size()));
        if (!m.fx_sent || log) {
            std::printf("[b3pad] adaptive triggers: %s (player %d): left %02X %u %u %u, right %02X %u %u %u%s%s\n",
                        SDL_GetGamepadName(g) ? SDL_GetGamepadName(g) : "?", port + 1, fx.left[0], fx.left[1], fx.left[2], fx.left[3],
                        fx.right[0], fx.right[1], fx.right[2], fx.right[3], ok ? "" : ": not taken: ", ok ? "" : SDL_GetError());
            std::fflush(stdout);
        }
        m.fx_sent = true;
        m.fx_last = block;
    }
}

void NativePad::release_pads() {
    if (!enabled_) return;
    std::lock_guard<std::mutex> l(mu_);
    for (SDL_Gamepad* g : open_) {
        const SDL_JoystickID id = SDL_GetGamepadID(g);
        for (Motion& m : motion_) {
            if (m.id != id) continue;
            if (m.fx_sent && m.fx_last != b3native::pad::ds5_triggers_off()) {
                const b3native::pad::Ds5Block off = b3native::pad::ds5_triggers_off();
                SDL_SendGamepadEffect(g, off.data(), int(off.size()));
                m.fx_last = off;
            }
            if (m.sensors) {
                SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_GYRO, false);
                if (SDL_GamepadHasSensor(g, SDL_SENSOR_ACCEL)) SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_ACCEL, false);
                m.sensors = false;
            }
        }
    }
}

// the game's motors (b3r_rumble, game thread). B3NATIVE_RUMBLE_LOG=1: each change, as a pad is given it.
void NativePad::set_motors(int port, std::uint8_t small, std::uint8_t large) {
    if (port < 0 || port > 1) return;
    static const bool log = [] {
        const char* e = std::getenv("B3NATIVE_RUMBLE_LOG");
        return e && *e && *e != '0';
    }();
    const b3native::pad::Motors m{small, large};
    bool changed = false;
    {
        std::lock_guard<std::mutex> l(mu_);
        changed = !(motors_[port] == m);
        motors_[port] = m;
        motors_ms_[port] = SDL_GetTicks();
    }
    if (log && changed) {
        const auto o = b3native::pad::rumble_out(m, rumble_strength_.load(), rumble_triggers_.load());
        std::printf("[b3pad] rumble: port %d small %u large %u -> low %u high %u triggers %u %u\n", port + 1, unsigned(small),
                    unsigned(large), unsigned(o.low), unsigned(o.high), unsigned(o.left_trigger), unsigned(o.right_trigger));
        std::fflush(stdout);
    }
}

// each open pad given its port's motors -- when they change, and again every 500 ms while they run (each effect lasts 1
// s, so a pad that missed nothing never stops between)
void NativePad::give_rumble(const std::vector<std::pair<SDL_Gamepad*, int>>& pads) {
    if (pads.empty()) return;
    const bool on = rumble_on_.load(), triggers = rumble_triggers_.load();
    const int strength = rumble_strength_.load();
    const std::uint64_t now = SDL_GetTicks();
    b3native::pad::Motors m[2];
    {
        std::lock_guard<std::mutex> l(mu_);
        for (int p = 0; p < 2; ++p)
            if (on && now - motors_ms_[p] <= 250) m[p] = motors_[p];
    }
    for (const auto& [g, port] : pads) {
        const SDL_JoystickID id = SDL_GetGamepadID(g);
        Rumbling* r = nullptr;
        for (Rumbling& x : rumbling_) if (x.id == id) r = &x;
        if (!r) {
            rumbling_.push_back(Rumbling{id, {}, 0});
            r = &rumbling_.back();
        }
        const bool can_triggers = SDL_GetBooleanProperty(SDL_GetGamepadProperties(g), SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN, false);
        const b3native::pad::RumbleOut o = b3native::pad::rumble_out(m[port], strength, triggers && can_triggers);
        if (o == r->out && (!o.any() || now - r->at < 500)) continue;
        const std::uint32_t ms = o.any() ? 1000 : 0;
        const bool given = SDL_RumbleGamepad(g, o.low, o.high, ms);
        if (can_triggers && (o.left_trigger || o.right_trigger || r->out.left_trigger || r->out.right_trigger))
            SDL_RumbleGamepadTriggers(g, o.left_trigger, o.right_trigger, ms);
        if (o.any() && !r->out.any() && r->at == 0) {   // the first time this pad rumbles
            std::printf("[b3pad] rumble: %s (player %d)%s\n", SDL_GetGamepadName(g) ? SDL_GetGamepadName(g) : "?", port + 1,
                        given ? (can_triggers && triggers ? ", triggers too" : "") : ": no rumble on this pad");
            std::fflush(stdout);
        }
        r->out = o;
        r->at = now;
    }
}

std::array<std::uint8_t, 32> NativePad::sample(float dt) {
    std::lock_guard<std::mutex> l(mu_);
    keys_.step(dt);
    keys2_.step(dt);   // player 2's keys (none by default: neutral)
    ++taken_;
    if (test_pad_type_ >= 0) {   // the scripted pad, merged as a window pad of player 1
        b3native::input::GamepadState tp = test_pad_;   // its viewer presses as a window pad's (read, then taken)
        float amt[5] = {};
        replay_take(tp, amt);
        replay_edges(amt, test_replay_prev_, "test pad");
        const auto t = test_report(tp);
        const auto both = have_pads_ ? b3native::input::merge_samples(pads_.data(), t.data()) : t;
        last_ = keys_.compose(both.data());
        paint_circle(0, last_, both.data());   // paintsel
    } else {
        last_ = keys_.compose(have_pads_ ? pads_.data() : nullptr);
        paint_circle(0, last_, have_pads_ ? pads_.data() : nullptr);   // paintsel
    }
    panel_queue();   // the paint panel's input, on the VBlank grid
    if (restart_pending_) {   // INSTANT RESTART, at this VBlank (the pad's grid)
        restart_pending_ = false;
        const bool go = restart_on_.load() && keys_.driving() && restart_.trigger();
        std::printf("[b3pad] instant restart %s at sample %llu\n", go ? "started (the pause menu's RESTART, YES)" :
                    !restart_on_.load() ? "not on" : restart_.active() ? "already running" : "ignored: not driving",
                    static_cast<unsigned long long>(taken_.load()));
        std::fflush(stdout);
    }
    if (restart_.apply(last_)) {   // the macro's report alone while it runs
        if (!restart_.active()) {
            std::printf("[b3pad] instant restart done at sample %llu: the pad is the player's again\n", static_cast<unsigned long long>(taken_.load()));
            std::fflush(stdout);
        }
        return last_;
    }
    const bool was = boost_.latched();
    boost_.apply(last_, boost_toggle_.load(), keys_.driving());   // BOOST Toggle (off: untouched)
    if (boost_.latched() != was) {
        std::printf("[b3pad] boost toggle: %s at sample %llu\n", boost_.latched() ? "latched" : "released",
                    static_cast<unsigned long long>(taken_.load()));
        std::fflush(stdout);
    }
    return last_;
}

bool NativePad::sample2(std::array<std::uint8_t, 32>& out) {
    std::lock_guard<std::mutex> l(mu_);
    if (!have_pad2_ && !keys2_on_) {
        auto n = b3native::input::neutral_sample();
        boost2_.apply(n, false, false);   // (resets the latch: a pad seated later starts unlatched)
        return false;
    }
    // player 2's keys, when they have any, with player 2's pad
    out = keys2_on_ ? keys2_.compose(have_pad2_ ? pad2_.data() : nullptr) : pad2_;
    paint_circle(1, out, have_pad2_ ? pad2_.data() : nullptr);   // paintsel
    boost2_.apply(out, boost_toggle_.load(), keys_.driving());   // BOOST Toggle for player 2 too (off: untouched)
    return true;
}

std::array<std::uint8_t, 32> NativePad::last() const {
    std::lock_guard<std::mutex> l(mu_);
    return last_;
}

void NativePad::panel_feed(bool on, int player) {   // paintsel
    std::lock_guard<std::mutex> l(mu_);
    panel_q_.clear();
    panel_player_ = player;
    panel_prev_.fill(0);   // (no report is all zeros: the first one is queued)
    panel_feed_.store(on);
}

std::vector<std::array<std::uint8_t, 32>> NativePad::take_panel_reports() {
    std::lock_guard<std::mutex> l(mu_);
    std::vector<std::array<std::uint8_t, 32>> o;
    o.swap(panel_q_);
    return o;
}

void NativePad::panel_queue() {
    if (!panel_feed_.load()) return;
    // player 2's panel: player 2's pad and the keyboard, not player 1's pads (input_keys.h panel_report)
    const std::array<std::uint8_t, 32> keys = panel_player_ == 1 ? keys_.compose(nullptr) : last_;
    std::array<std::uint8_t, 32> r = b3native::input::panel_report(panel_player_, last_.data(), keys.data(), have_pad2_ ? pad2_.data() : nullptr);
    if (paint_page_.load() >= 0) r[1] |= 0x20;   // (no Circle: it is the panel's button, as in the game's report)
    if (r == panel_prev_) return;
    panel_prev_ = r;
    if (panel_q_.size() < 1024) panel_q_.push_back(r);
}

// on SELECT CAR (paint_page_), the page player's controller Circle (its pads' report `pad`, after the player's layout:
// Circle, Y on Xbox / Nintendo pads; not the keyboard's X / H) is a CAR PAINT PANEL press on its going down
void NativePad::paint_circle(int port, std::array<std::uint8_t, 32>& report, const std::uint8_t* pad) {
    constexpr unsigned kCircleBit = 13;   // libpad2 order, active low (byte 1 bit 5)
    const int page = paint_page_.load();
    const bool down = pad && (pad[kCircleBit / 8] & (1u << (kCircleBit % 8))) == 0;
    if (page == port && down && !circle_prev_[std::size_t(port)] && capture_ == 0) paint_press(port == 0 ? "player 1's controller" : "player 2's controller");
    circle_prev_[std::size_t(port)] = down;
    if (page >= 0) report[kCircleBit / 8] |= std::uint8_t(1u << (kCircleBit % 8));
}

void NativePad::paint_press(const char* by) {   // paintsel
    paint_presses_.fetch_add(1);
    std::printf("[b3pad] car paint panel: a press (%s) on SELECT CAR (player %d's)\n", by, paint_page_.load() + 1);
    std::fflush(stdout);
}

void NativePad::set_host_report(const std::array<std::uint8_t, 32>& r) {
    std::lock_guard<std::mutex> l(mu_);
    // OWN-C2.1: the buttons going down since the previous host report (active low: was set, now clear)
    const unsigned was = unsigned(last_[0]) | unsigned(last_[1]) << 8, now = unsigned(r[0]) | unsigned(r[1]) << 8;
    const unsigned down = was & ~now & 0xFFFFu;
    for (unsigned b = 0; b < 16; ++b)
        if ((down >> b) & 1u && host_presses_[b] < 255) ++host_presses_[b];
    last_ = r;
}

bool NativePad::host_bound(const b3native::input::GamepadState& g, bool driving, std::array<std::uint8_t, 32>& out) {
    namespace in = b3native::input;
    std::lock_guard<std::mutex> l(mu_);
    if (host_default_) return false;
    // CAPHOOK PAD_MEMO (B3NATIVE_PAD_MEMO=1, default 0): the bindings' report is a function of the pad state
    if (memo_on_ < 0) {
        const char* e = std::getenv("B3NATIVE_PAD_MEMO");
        memo_on_ = e && *e == '1' ? 1 : 0;
        if (memo_on_) std::printf("[b3controls] CAPHOOK PAD_MEMO 1: the bindings' report kept while the pad, context and bindings stay\n");
    }
    const auto same = [](const in::GamepadState& a, const in::GamepadState& b) {
        return a.south == b.south && a.east == b.east && a.west == b.west && a.north == b.north && a.back == b.back &&
               a.start == b.start && a.left_shoulder == b.left_shoulder && a.right_shoulder == b.right_shoulder &&
               a.dpad_up == b.dpad_up && a.dpad_down == b.dpad_down && a.dpad_left == b.dpad_left && a.dpad_right == b.dpad_right &&
               a.left_x == b.left_x && a.left_y == b.left_y && a.left_trigger == b.left_trigger && a.right_trigger == b.right_trigger &&
               a.guide == b.guide && a.left_stick == b.left_stick && a.right_stick == b.right_stick && a.misc1 == b.misc1 &&
               a.touchpad == b.touchpad && a.paddles == b.paddles && a.right_x == b.right_x && a.right_y == b.right_y &&
               a.gyro_use == b.gyro_use && std::memcmp(&a.gyro_steer, &b.gyro_steer, sizeof a.gyro_steer) == 0;
    };
    if (memo_on_ == 1) {
        ++memo_calls_;
        if (memo_at_ == memo_gen_ && memo_driving_ == driving && same(memo_g_, g)) {
            ++memo_hits_;
            out = memo_out_;
        } else {
            out = in::gamepad_sample(g, controls_.player[0], in::GamepadTuning{}, driving ? in::KeyCtx::Drive : in::KeyCtx::Menu,
                                     in::PadStyle::PlayStation);
            memo_out_ = out;
            memo_g_ = g;
            memo_driving_ = driving;
            memo_at_ = memo_gen_;
        }
        if (memo_calls_ % 3600 == 0)
            std::printf("[b3controls] CAPHOOK PAD_MEMO: %llu of %llu samples from the kept report\n", (unsigned long long)memo_hits_,
                        (unsigned long long)memo_calls_);
        in::crashbreaker_r1_as_r2(out);   // whichever input the bindings put on R1
        return true;
    }
    out = in::gamepad_sample(g, controls_.player[0], in::GamepadTuning{}, driving ? in::KeyCtx::Drive : in::KeyCtx::Menu,
                             in::PadStyle::PlayStation);
    in::crashbreaker_r1_as_r2(out);   // whichever input the bindings put on R1
    return true;
}

void NativePad::host_capture(const b3native::input::GamepadState& g) {
    namespace in = b3native::input;
    std::lock_guard<std::mutex> l(mu_);
    std::uint32_t now = 0;
    for (int k = 0; k < in::kPadButtonInputs; ++k)
        if (in::pad_input_amount(g, in::PadInput(k + 1), 0.24f) > 0) now |= 1u << k;
    const std::uint32_t down = now & ~host_buttons_;   // (the press that opened the rebind is still held: not an edge)
    host_buttons_ = now;
    if (capture_ != 2 || capture_have_) return;
    for (int k = 0; k < in::kPadButtonInputs; ++k)
        if ((down >> k) & 1u) {
            Capture c;
            c.in = {in::Device::Gamepad, 0, in::PadInput(k + 1)};
            capture_got(c);
            return;
        }
    const SDL_JoystickID id = 0;   // (no SDL pad has id 0: the host's own)
    auto it = std::find_if(capture_rest_.begin(), capture_rest_.end(), [id](const auto& r) { return r.first == id; });
    if (it == capture_rest_.end()) { capture_rest_.push_back({id, {}}); it = capture_rest_.end() - 1; }
    for (int k = 0; k < 8; ++k) {   // the sticks' half axes (the host has no triggers to take)
        const auto pin = in::PadInput(int(in::PadInput::LeftXNeg) + k);
        const float a = in::pad_input_amount(g, pin, 0.24f);
        if (a < 0.3f) it->second[std::size_t(k)] = true;
        else if (a > 0.6f && it->second[std::size_t(k)]) {
            Capture c;
            c.in = {in::Device::Gamepad, 0, pin};
            capture_got(c);
            return;
        }
    }
}

std::array<std::uint8_t, 16> NativePad::take_presses() {
    std::lock_guard<std::mutex> l(mu_);
    std::array<std::uint8_t, 16> o = host_presses_;
    host_presses_.fill(0);
    return o;
}

PromptDevice NativePad::device() const {
    static const int fixed = [] {
        const char* e = std::getenv("B3_PROMPT_DEVICE");
        PromptDevice d = PromptDevice::kPlayStation;
        return e && prompt_device_parse(e, d) ? int(d) : -1;
    }();
    if (fixed >= 0) return PromptDevice(fixed);
    std::lock_guard<std::mutex> l(mu_);
    return tracker_.active();
}

PromptKeys NativePad::prompt_keys(PromptDevice d) const {
    std::lock_guard<std::mutex> l(mu_);
    if (d != PromptDevice::kKeyboard) {   // remap1; padlayout: player 1's pad's layout, in the game's context (no pad:
        // the layout of the prompts' own look -- the PlayStation look, the game's own pictures)
        using PS = b3native::input::PadStyle;
        const int type = pad_type_[0];
        const PS look = d == PromptDevice::kPlayStation || d == PromptDevice::kPlayStationModern ? PS::PlayStation
                      : d == PromptDevice::kXbox ? PS::Xbox : d == PromptDevice::kNintendo ? PS::Nintendo : PS::Generic;
        const auto& b = b3native::input::pad_bindings(controls_.player[0], type < 0 ? look : b3native::input::pad_family(type));
        return prompt_pad_glyphs(b3native::input::pad_glyphs(b, keys_.driving() ? b3native::input::KeyCtx::Drive : b3native::input::KeyCtx::Menu));
    }
    return b3replay::prompt_keys(keys_.map(), keys_.driving());
}

void NativePad::set_controls(const b3native::input::Controls& c) {
    PhotoMode::instance().set_bindings(c.port);
    std::lock_guard<std::mutex> l(mu_);
    controls_ = c;
    ++memo_gen_;   // CAPHOOK PAD_MEMO: the kept report is stale
    host_default_ = b3native::input::pad_bindings(c.player[0], b3native::input::PadStyle::PlayStation) ==
                    b3native::input::default_player(0).pad;
    keys_.set_map(b3native::input::key_map(c.player[0]));
    keys2_.set_map(b3native::input::key_map(c.player[1]));
    keys2_on_ = c.player[1].has_keys();
    // a TIME OF DAY PER RACE bound (in controls.ini) to an input the track pages read is left to the game there
    race_keys_safe_ = b3native::input::port_page_safe(c, b3native::input::PortAction::RaceTime, b3native::input::Device::Keyboard);
    race_pad_safe_ = b3native::input::port_page_safe(c, b3native::input::PortAction::RaceTime, b3native::input::Device::Gamepad);
    paint_keys_safe_ = b3native::input::port_page_safe(c, b3native::input::PortAction::PaintPanel, b3native::input::Device::Keyboard);   // paintsel
    if (!paint_keys_safe_) std::printf("[b3controls] CAR PAINT PANEL: its key is one SELECT CAR reads: not taken there\n");
    if (!race_keys_safe_ || !race_pad_safe_)
        std::printf("[b3controls] TIME OF DAY PER RACE: its %s binding is one the track pages read: not taken there\n",
                    !race_keys_safe_ && !race_pad_safe_ ? "keyboard and controller" : !race_keys_safe_ ? "keyboard" : "controller");
}

b3native::input::Controls NativePad::controls() const {
    std::lock_guard<std::mutex> l(mu_);
    return controls_;
}

void NativePad::begin_capture(b3native::input::Device d) {
    std::lock_guard<std::mutex> l(mu_);
    capture_ = d == b3native::input::Device::Keyboard ? 1 : 2;
    capture_have_ = false;
    capture_out_ = {};
    capture_rest_.clear();
}

void NativePad::end_capture() {
    std::lock_guard<std::mutex> l(mu_);
    capture_ = 0;
    capture_have_ = false;
}

void NativePad::capture_got(const Capture& c) {
    if (!capture_ || capture_have_) return;
    capture_out_ = c;
    capture_have_ = true;
}

bool NativePad::take_capture(Capture& out) {
    std::lock_guard<std::mutex> l(mu_);
    if (!capture_have_) return false;
    out = capture_out_;
    capture_have_ = false;
    return true;
}

int NativePad::pad_type(int player) const {
    std::lock_guard<std::mutex> l(mu_);
    return pad_type_[std::size_t(player & 1)];
}

void NativePad::pad_used(SDL_JoystickID id) {
    active_pad_[seats_.role(id) == b3native::input::PadSeats::Role::Player2 ? 1 : 0] = id;
}

void NativePad::set_driving(bool on, bool orbit) {
    std::lock_guard<std::mutex> l(mu_);
    keys_.set_driving(on);
    keys2_.set_driving(on);
    OrbitCam::instance().set_driving(orbit);   // the race's look counts only while driving (and in a replay)
}

void NativePad::mouse(int kind, float x, float y, int n) {
    MenuMouse& m = MenuMouse::instance();
    const double t = now_s();
    if (kind == 0) m.move(x, y, t);
    else if (kind == 1 || kind == 2) m.button(n, kind == 1, t);
    else if (kind == 3) m.wheel(n, t);
    if (kind == 1 || kind == 3) {
        std::lock_guard<std::mutex> l(mu_);
        tracker_.press(PromptDevice::kKeyboard, t);
    }
}

void NativePad::sync_text_input(SDL_Window* w) {
    const bool want = text_mode_.load();
    if (!w || want == text_started_) return;
    text_started_ = want;
    if (want) {
        // the game's name entry has its own letters on the pad, so the system's on-screen keyboard (Steam's in the
        // Steam Deck's Gaming Mode, which SDL shows for any text input by default) must not open over it
        const char* e = std::getenv("B3_SYSTEM_KEYBOARD");
        if (e && *e == '1') SDL_ResetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD);
        else SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0");
        SDL_StartTextInput(w);
    } else {
        SDL_StopTextInput(w);
        SDL_ResetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD);
    }
    std::printf("[b3pad] the game's keyboard is %s: the keys %s\n", want ? "up" : "down", want ? "type" : "are the pad again");
    std::fflush(stdout);
}

void NativePad::type(const char* utf8) {
    std::lock_guard<std::mutex> l(mu_);
    for (const char* c = utf8; c && *c; ++c)
        if (static_cast<unsigned char>(*c) < 0x80 && text_.size() < 256) text_.push_back(*c);   // ASCII (the game's callback takes a char)
}

int NativePad::take_text(char* out, int max) {
    std::lock_guard<std::mutex> l(mu_);
    int n = 0;
    for (; n < max && std::size_t(n) < text_.size(); ++n) out[n] = text_[std::size_t(n)];
    text_.erase(text_.begin(), text_.begin() + n);
    return n;
}

void NativePad::page_key(std::uint16_t scancode, bool down) {
    using b3native::input::PortAction;
    std::uint64_t m;
    {
        std::lock_guard<std::mutex> l(mu_);
        m = b3native::input::port_actions_of_key(controls_.port, scancode);
    }
    const int bit = (m >> int(PortAction::SectionPrev) & 1 ? 1 : 0) | (m >> int(PortAction::SectionNext) & 1 ? 2 : 0);   // any keys
    if (!bit) {
        if (!down) {   // a key that was a section key when it went down and has been rebound since
            if (scancode == SDL_SCANCODE_PAGEUP || scancode == SDL_SCANCODE_PAGEDOWN) page_keys_ = 0;
        }
        return;
    }
    if (down) page_keys_ |= bit;
    else page_keys_ &= ~bit;
}

bool NativePad::typing(std::uint16_t scancode, unsigned sdl_mod) const {
    if (!text_mode_.load() || !typing_key(SDL_Scancode(scancode))) return false;
    std::lock_guard<std::mutex> l(mu_);
    return !shortcut_mods_locked(sdl_mod);
}

bool NativePad::shortcut_mods_locked(unsigned mod) const {
    const auto bound = [&](std::uint16_t a, std::uint16_t b) {
        for (const auto* km : {&keys_.map(), &keys2_.map()})
            for (const b3native::input::KeyBinding& k : *km)
                if (k.scancode == a || k.scancode == b) return true;
        for (const auto& l : controls_.port.keys)
            for (std::uint16_t k : l)
                if (k == a || k == b) return true;
        return false;
    };
    if ((mod & SDL_KMOD_CTRL) && !bound(SDL_SCANCODE_LCTRL, SDL_SCANCODE_RCTRL)) return true;
    if ((mod & SDL_KMOD_GUI) && !bound(SDL_SCANCODE_LGUI, SDL_SCANCODE_RGUI)) return true;
    return false;
}

bool NativePad::shortcut_mods(unsigned mod) const {
    std::lock_guard<std::mutex> l(mu_);
    return shortcut_mods_locked(mod);
}

bool NativePad::capturing() const {
    std::lock_guard<std::mutex> l(mu_);
    return capture_ != 0;
}

std::uint64_t NativePad::port_mask(std::uint16_t scancode, unsigned mod) const {
    std::lock_guard<std::mutex> l(mu_);
    if (capture_) return 0;
    if (!b3native::input::function_key_ignores_mods(scancode) && shortcut_mods_locked(mod)) return 0;
    return b3native::input::port_actions_of_key(controls_.port, scancode);
}

std::uint64_t NativePad::take_port_pad() { return port_pad_edges_.exchange(0); }

std::vector<std::uint32_t> NativePad::take_hd_presses(std::uint32_t upto) {
    std::lock_guard<std::mutex> l(mu_);
    std::vector<std::uint32_t> out;
    std::size_t n = 0;
    while (n < hd_presses_.size() && hd_presses_[n] <= upto) out.push_back(hd_presses_[n++]);
    hd_presses_.erase(hd_presses_.begin(), hd_presses_.begin() + std::ptrdiff_t(n));
    return out;
}

std::string NativePad::port_key_text(b3native::input::PortAction a) const {
    std::lock_guard<std::mutex> l(mu_);
    const auto& k = controls_.port.keys[std::size_t(a)];
    return k.empty() ? "-" : b3native::input::key_label(k.front());
}

std::array<std::uint8_t, 32> NativePad::test_report() const { return test_report(test_pad_); }

void NativePad::replay_take(b3native::input::GamepadState& s, float amt[5]) {
    using PA = b3native::input::PortAction;
    static constexpr PA kActs[5] = {PA::ReplayCameraPrev, PA::ReplayCameraNext, PA::ReplayCarPrev, PA::ReplayCarNext, PA::ReplayFreeCamera};
    const bool take = replay_showing_.load() && capture_ == 0;   // (the game's state, per VBlank: set_replay_showing)
    for (int k = 0; k < 5; ++k) {
        if (controls_.port.pad[std::size_t(kActs[k])].empty()) continue;
        amt[k] = std::max(amt[k], b3native::input::port_pad_amount(s, controls_.port, kActs[k], 0.24f));
        if (take) b3native::input::take_port_chord(s, controls_.port, kActs[k], 0.24f);
    }
}

void NativePad::replay_edges(const float amt[5], bool prev[5], const char* how) {
    for (int k = 0; k < 5; ++k) {
        const bool b = amt[k] >= 0.5f && capture_ == 0;
        if (b && !prev[k]) replay_action(k, how);
        prev[k] = b;
    }
}

std::array<std::uint8_t, 32> NativePad::test_report(const b3native::input::GamepadState& g) const {
    b3native::input::GamepadTuning tuning;
    tuning.analog_pedals = analog_pedals_.load();
    return b3native::input::gamepad_sample(g, controls_.player[0], tuning,
                                           keys_.driving() ? b3native::input::KeyCtx::Drive : b3native::input::KeyCtx::Menu,
                                           b3native::input::pad_family(test_pad_type_));
}

void NativePad::key(std::uint16_t scancode, bool down) {
    if (scancode >= kTestPadCode && scancode < kTestPadCode + 64) {   // the scripted pad's input
        std::lock_guard<std::mutex> l(mu_);
        if (test_pad_type_ < 0) return;
        const int k = scancode - kTestPadCode;
        b3native::input::GamepadState& g = test_pad_;
        switch (k) {
        case SDL_GAMEPAD_BUTTON_SOUTH: g.south = down; break;
        case SDL_GAMEPAD_BUTTON_EAST: g.east = down; break;
        case SDL_GAMEPAD_BUTTON_WEST: g.west = down; break;
        case SDL_GAMEPAD_BUTTON_NORTH: g.north = down; break;
        case SDL_GAMEPAD_BUTTON_BACK: g.back = down; break;
        case SDL_GAMEPAD_BUTTON_START: g.start = down; break;
        case SDL_GAMEPAD_BUTTON_LEFT_STICK: g.left_stick = down; break;
        case SDL_GAMEPAD_BUTTON_RIGHT_STICK: g.right_stick = down; break;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: g.left_shoulder = down; break;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: g.right_shoulder = down; break;
        case SDL_GAMEPAD_BUTTON_DPAD_UP: g.dpad_up = down; break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: g.dpad_down = down; break;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: g.dpad_left = down; break;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: g.dpad_right = down; break;
        case 32: g.left_trigger = down ? 32767 : 0; break;
        case 33: g.right_trigger = down ? 32767 : 0; break;
        case 34: g.right_y = down ? -32768 : 0; break;
        case 35: g.right_x = down ? -32768 : 0; break;   // the right stick left
        case 36: g.right_x = down ? 32767 : 0; break;    // right
        case 37: g.right_y = down ? 32767 : 0; break;    // down
        case 38: g.left_x = down ? -32768 : 0; break;    // the left stick left (the steering alone)
        case 39: g.left_x = down ? 32767 : 0; break;     // right
        default: return;
        }
        GarageCam::instance().set_test_stick(std::clamp(float(g.right_x) / 32767.0f, -1.0f, 1.0f),
                                             std::clamp(float(g.right_y) / 32767.0f, -1.0f, 1.0f));
        {   // the scripted pad's right stick, where its layout leaves it free while driving (player 1's)
            const bool bound = b3native::input::right_stick_bound(
                b3native::input::pad_bindings(controls_.player[0], b3native::input::pad_family(test_pad_type_)), b3native::input::KeyCtx::Drive,
                &controls_.port);
            OrbitCam::instance().set_test_stick(bound ? 0.0f : std::clamp(float(g.right_x) / 32767.0f, -1.0f, 1.0f),
                                                bound ? 0.0f : std::clamp(float(g.right_y) / 32767.0f, -1.0f, 1.0f));
        }
        if (down) tracker_.press(prompt_device_for_pad(test_pad_type_, int(SDL_GetGamepadButtonLabelForType(SDL_GamepadType(test_pad_type_), SDL_GAMEPAD_BUTTON_SOUTH))), now_s());
        // the report's 16 buttons (active low) as this context gives them: the check reads the pad recording too
        b3native::input::GamepadState tp = test_pad_;   // (as the game gets it, the viewer's bindings taken)
        float amt[5] = {};
        replay_take(tp, amt);
        const auto r = test_report(tp);
        const unsigned held = ~(unsigned(r[0]) | (unsigned(r[1]) << 8)) & 0xFFFFu;
        static const char* const kNames[16] = {"SELECT", "L3", "R3", "START", "UP", "RIGHT", "DOWN", "LEFT", "L2", "R2", "L1", "R1",
                                               "TRIANGLE", "CIRCLE", "CROSS", "SQUARE"};
        std::string names;
        for (int b = 0; b < 16; ++b)
            if (held >> b & 1) names += (names.empty() ? "" : " ") + std::string(kNames[b]);
        std::printf("[b3pad] test pad: input %d %s (%s): the game gets %s%s\n", k, down ? "down" : "up", keys_.driving() ? "driving" : "menus",
                    names.empty() ? "no button" : names.c_str(), r[3] != 0x7F ? (r[3] < 0x7F ? ", right stick up (throttle)" : ", right stick down (brake)") : "");
        std::fflush(stdout);
        return;
    }
    if (PhotoMode::instance().key(scancode, down)) return;   // photo mode's keys (a script's too); ups still come here
    page_key(scancode, down);
    const std::uint32_t hd_poll = PhotoMode::instance().game_poll() + 1;   // hdkey (read before mu_: no nested locks)
    std::lock_guard<std::mutex> l(mu_);
    if (capture_ && down) {   // a script's key during a rebind (as a window key)
        Capture c;
        if (scancode == SDL_SCANCODE_ESCAPE) c.cancel = true;
        else c.in = {b3native::input::Device::Keyboard, scancode, b3native::input::PadInput::None};
        if (c.cancel || (capture_ == 1 && !b3native::input::key_reserved(scancode))) capture_got(c);
        return;
    }
    if (down) {   // a script's SHIFT UP / SHIFT DOWN key (the key goes on)
        const std::uint64_t m = b3native::input::port_actions_of_key(controls_.port, scancode);
        if (m >> int(b3native::input::PortAction::ShiftUp) & 1) shift_press(true, "key (script)");
        if (m >> int(b3native::input::PortAction::ShiftDown) & 1) shift_press(false, "key (script)");
        if (m >> int(b3native::input::PortAction::Replay) & 1) replay_presses_.fetch_add(1);   // replayview
        const b3native::input::PortAction acts[5] = {b3native::input::PortAction::ReplayCameraPrev, b3native::input::PortAction::ReplayCameraNext,
                                                     b3native::input::PortAction::ReplayCarPrev, b3native::input::PortAction::ReplayCarNext,
                                                     b3native::input::PortAction::ReplayFreeCamera};
        for (int k = 0; k < 5; ++k)   // a script's replay viewer keys
            if (m >> int(acts[k]) & 1) replay_action(k, "key (script)");
    }
    if (b3native::input::port_actions_of_key(controls_.port, scancode) >> int(b3native::input::PortAction::Restart) & 1) {   // a script's restart key
        if (down) ask_restart("restart key (script)");
        return;
    }
    if (b3native::input::port_actions_of_key(controls_.port, scancode) >> int(b3native::input::PortAction::HdTextures) & 1) {   // hdkey
        if (down) hd_presses_.push_back(hd_poll);
        return;
    }
    party_key(scancode, down);   // a script's PARTY MODES key
    if (down && race_page_.load() && race_keys_safe_ && (b3native::input::port_actions_of_key(controls_.port, scancode) >> int(b3native::input::PortAction::RaceTime) & 1)) {
        race_time_press("key (script)");   // a script's TIME OF DAY key on the track page (never the game's)
        return;
    }
    if (paint_page_.load() >= 0 && paint_keys_safe_ && (b3native::input::port_actions_of_key(controls_.port, scancode) >> int(b3native::input::PortAction::PaintPanel) & 1)) {
        if (down) paint_press("key (script)");   // a script's CAR PAINT PANEL key on SELECT CAR (never the game's)
        return;
    }
    keys_.key(scancode, down);
    keys2_.key(scancode, down);
}

void NativePad::shift_press(bool up, const char* by) {   // gearbox
    (up ? shift_up_presses_ : shift_down_presses_).fetch_add(1);
    std::printf("[b3pad] %s (%s)\n", up ? "shift up" : "shift down", by);
    std::fflush(stdout);
}

// a key of PARTY MODES' buttons (MOON JUMP held while down; CRASH / AI DRIVER on the down)
void NativePad::party_key(std::uint16_t scancode, bool down) {
    using PA = b3native::input::PortAction;
    const std::uint64_t acts = b3native::input::port_actions_of_key(controls_.port, scancode);
    if (acts >> int(PA::PartyMoonJump) & 1) {
        if (down) party_moon_keys_.fetch_add(1);
        else if (party_moon_keys_.load() > 0) party_moon_keys_.fetch_sub(1);
    }
    if (down && (acts >> int(PA::PartyCrash) & 1)) party_crash_.fetch_add(1);
    if (down && (acts >> int(PA::PartyAiDriver) & 1)) party_ai_.fetch_add(1);
}

void NativePad::race_time_press(const char* by) {   // todrace
    race_presses_.fetch_add(1);
    std::printf("[b3pad] time of day: a press (%s) on the track page\n", by);
    std::fflush(stdout);
}

void NativePad::ask_restart(const char* by) {
    if (!restart_on_.load()) return;   // off: F5 / the combo do nothing (Start reaches the game as always)
    restart_pending_ = true;
    std::printf("[b3pad] instant restart asked (%s)\n", by);
    std::fflush(stdout);
}

bool NativePad::restarting() const {
    std::lock_guard<std::mutex> l(mu_);
    return restart_.active();
}

void NativePad::replay_action(int k, const char* how) {
    ReplayCams& rc = ReplayCams::instance();
    if (!replay_showing_.load() || !rc.playing()) return;   // (the game's state and the renderer's both: a press after a leave is the game's)
    PhotoMode& pm = PhotoMode::instance();
    if (k == 4) {
        if (pm.toggle_live("REPLAY FREE CAMERA")) std::printf("[replaycams] free camera %s (%s)\n", pm.active() ? "on" : "off", how);
        std::fflush(stdout);
        return;
    }
    if (pm.active()) return;   // (the free camera takes the controls)
    const std::uint32_t poll = pm.game_poll() + 1;   // (the first tick it applies to)
    if (k < 2) rc.angle_step(k == 0 ? -1 : 1, poll);
    else rc.car_step(k == 2 ? -1 : 1, poll);
    std::printf("[replaycams] %s %s (%s)\n", k < 2 ? "camera" : "car", (k % 2) ? "next" : "previous", how);
    std::fflush(stdout);
}

}  // namespace b3replay
