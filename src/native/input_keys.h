// Keyboard -> PS2 DualShock 2 report for the native game (the Mac has no controller). docs/mac.md "Keys".
// 0x12FA40), Square brake / reverse (GetBrake 0x12F970), the left stick X and
// the D-pad left / right pressures steering (0x12F850), R1 boost and, held while crashing, Impact Time + Aftertouch
// (0x12F160 -> StartBurn; GetCrashingDrivingControls), the left stick Y / D-pad up-down Aftertouch (0x12F720)
#ifndef B3NATIVE_INPUT_KEYS_H
#define B3NATIVE_INPUT_KEYS_H

#include <array>
#include <cstdint>
#include <utility>
#include <vector>

namespace b3native::input {

// One DS2 control a key can drive. The first 16 are libpad2's button indices (SCE_PAD2_*).
enum class Ds2 : std::uint8_t {
    Select = 0, L3, R3, Start, Up, Right, Down, Left, L2, R2, L1, R1, Triangle, Circle, Cross, Square,
    SteerLeft,    // left stick X toward -1, ramped (and the D-pad left pressure when bound with Left: see below)
    SteerRight,
    StickUp,      // left stick Y, full at once
    StickDown,
    RStickLeft,   // the right stick's half axes, full at once (the default map binds none)
    RStickRight,
    RStickUp,
    RStickDown,
    Count
};
const char* ds2_name(Ds2 c);   // "cross", "steer_left", ... (for a settings file later)

// SDL scancodes used by the default map (SDL3 SDL_scancode.h = USB HID usage page 7).
namespace sc {
inline constexpr std::uint16_t A = 4, C = 6, D = 7, E = 8, H = 11, Q = 20, R = 21, S = 22, V = 25, W = 26, X = 27,
                               Z = 29, N1 = 30, N3 = 32, Return = 40, Escape = 41, Backspace = 42, Tab = 43, Space = 44,
                               Right = 79, Left = 80, Down = 81, Up = 82, KpEnter = 88, LShift = 225, RShift = 229;
}

enum class KeyCtx : std::uint8_t { Any, Menu, Drive };
struct KeyBinding {
    std::uint16_t scancode;
    Ds2 control;
    KeyCtx ctx = KeyCtx::Any;
};
// The default layout (docs/mac.md): one row per key -> control (in a context); a key may drive several controls and a
// control may have several keys.
const std::vector<KeyBinding>& default_key_map();

struct RampTimes {
    float ramp_up = 0.12f;     // seconds from centre to full deflection
    float ramp_down = 0.06f;   // seconds from full back to centre (release, or the first half of a reversal)
};

class KeyPad {
public:
    explicit KeyPad(std::vector<KeyBinding> map = default_key_map(), RampTimes ramp = {});
    void set_map(std::vector<KeyBinding> map) { map_ = std::move(map); }
    const std::vector<KeyBinding>& map() const { return map_; }

    void key(std::uint16_t scancode, bool down);   // a key went down / up (repeats are ignored)
    void release_all();                            // focus lost: every key up, axes back to centre at once
    void step(float dt);                           // advance the steering ramp by dt seconds
    void set_driving(bool on) { driving_ = on; }   // the bindings' context: driving or menus (default menus)
    bool driving() const { return driving_; }
    float steer() const { return steer_; }         // -1 .. 1, the ramped steering value

    // The keyboard's own report (neutral where no key is held).
    std::array<std::uint8_t, 32> sample() const;
    // The keyboard combined with a real pad's report (`pad` may be nullptr: the keyboard alone).
    std::array<std::uint8_t, 32> compose(const std::uint8_t* pad) const;

    bool held(Ds2 c) const;   // any key bound to c is down

private:
    std::vector<KeyBinding> map_;
    RampTimes ramp_;
    std::array<bool, 512> down_{};
    bool driving_ = false;
    float steer_ = 0;                   // the left stick's X
    std::array<float, 2> dpad_{};       // the D-pad left / right pressures, 0..1
};

// An SDL gamepad in SDL's standard layout (no SDL here: the adapter fills it). Axes as SDL gives them: sticks
// -32768..32767 (y: down positive), triggers 0..32767.
struct GamepadState {
    bool south = false, east = false, west = false, north = false, back = false, start = false;
    bool left_shoulder = false, right_shoulder = false, dpad_up = false, dpad_down = false, dpad_left = false,
         dpad_right = false;
    std::int16_t left_x = 0, left_y = 0, left_trigger = 0, right_trigger = 0;
    // the rest of SDL's standard layout (the default bindings use none of them; input_bindings.h can)
    bool guide = false, left_stick = false, right_stick = false, misc1 = false, touchpad = false;
    std::array<bool, 4> paddles{};   // SDL's order: right 1, left 1, right 2, left 2
    std::int16_t right_x = 0, right_y = 0;
    // 1: the gyro's steering (-1..1, right positive) added to it (clamped); 2: in its place.
    std::uint8_t gyro_use = 0;
    float gyro_steer = 0;
};
struct GamepadTuning {   // user-visible settings (docs/specs/input.md)
    float stick_dead_zone = 0.24f;     // fraction of the stick's travel ignored around centre (clamped to 0..0.95)
    float trigger_threshold = 0.25f;   // trigger travel from which Cross / Square count as pressed (clamped to 0.01..1)
    // ANALOG PEDALS. An analog input (a trigger) on Cross (accelerate) or Square (brake) drives the right stick's
    // vertical axis instead of the button: the game's analog throttle and brake (CB3ControllerMapping::GetAccelerator
    // 0x12FA40 / GetBrake 0x12F970 add control 20 / 21, the right stick up / down, through DeadzoneAxis and a 4th power;
    // the button counts as full from 0.1). Off: the buttons with the trigger's pressure, as 1.0.0.
    bool analog_pedals = true;
};
// the right stick's travel (0..1) that makes the game's throttle / brake follow a pedal's travel (0..1) in a straight
// line
float pedal_stick(float travel);
// A gamepad's DS2 report with the default bindings (docs/specs/input.md): South cross, East circle, West square, North
// triangle, shoulders L1 / R1, Start, Back select, the D-pad, the left stick
std::array<std::uint8_t, 32> gamepad_sample(const GamepadState& g, const GamepadTuning& t = {});
// b3live/crashbreaker.h: a report built from the bindings (input_bindings.h gamepad_sample), with the R1 -> R2 rule
// gamepad_sample(g, t) above applies to the right shoulder
void crashbreaker_r1_as_r2(std::array<std::uint8_t, 32>& s);

// Two reports combined (KeyPad::compose's rule): a button pressed on either, the larger pressure, each stick axis the
// one further from centre; bytes 18-31 from `b`.
std::array<std::uint8_t, 32> merge_samples(const std::uint8_t* a, const std::uint8_t* b);
// src/b3replay/nativepad.h panel_feed: the car paint panel's input for the page's `player`. Player 1's panel:
// `player1`, player 1's report (the keyboard with player 1's pads).
std::array<std::uint8_t, 32> panel_report(int player, const std::uint8_t* player1, const std::uint8_t* keys, const std::uint8_t* pad2);

// Boost toggle (accessibility, PC SETTINGS > CONTROLS > DRIVING > BOOST: Toggle; b3settings boost_mode 1). OPT-IN and
// INPUT-CHANGING: off (Hold, the default) apply() leaves the report as it is, byte for byte.
class BoostLatch {
public:
    // `r`: the composed report for this VBlank (changed in place when latched)
    void apply(std::array<std::uint8_t, 32>& r, bool toggle, bool driving);
    bool latched() const { return latched_; }

private:
    bool prev_ = false, latched_ = false;
};

// Instant restart (PC SETTINGS > CONTROLS > DRIVING > INSTANT RESTART: On; b3settings instant_restart 1).
class RestartMacro {
public:
    struct Step { int at; Ds2 button; };
    static constexpr int kHold = 6;          // VBlanks each press is held (3 front-end polls at the menus' 30 Hz)
    static const std::vector<Step>& steps();
    static int length();                     // VBlanks from the trigger to the report given back
    // Start it (true), unless it is running already (false).
    bool trigger();
    bool active() const { return t_ >= 0; }
    int vblank() const { return t_; }        // VBlanks since the trigger (-1: idle)
    // Per pad sample (VBlank): while active, `r` becomes the macro's report and the macro advances; true while active.
    bool apply(std::array<std::uint8_t, 32>& r);
    void cancel() { t_ = -1; }

private:
    int t_ = -1;
};

// Car series on the shoulders (PC SETTINGS > CAR > GARAGE > CAR SERIES ON L1 / R1: On; b3settings series_shoulders 1).
// INPUT-CHANGING.
// 0x318A80 reads Back, Confirm, Up, Down, Left, Right and Buddies (Square: the paint) only]. On, while that page is the
// menu's current page, a press of L1 is given to the game as Left and a press of R1 as Right (the D-pad's digital bit
// and full pressure; the shoulder's own bit and pressure cleared), from the press until its release
class ShoulderSeries {
public:
    // `r`: the composed report for this VBlank (changed in place); `on`: the row; `page`: the car select page is up.
    // True when the report was changed.
    bool apply(std::array<std::uint8_t, 32>& r, bool on, bool page);
    bool translating(int side) const { return side ? right_ : left_; }   // 0: L1 -> Left, 1: R1 -> Right
    int presses() const { return presses_; }   // shoulder presses translated so far

private:
    bool left_ = false, right_ = false, prev_l_ = false, prev_r_ = false;
    int presses_ = 0;
};

// pad2: which window gamepad drives which controller port (local 2-player). The keyboard and mouse are always player 1
// (port 1, always plugged in).
class PadSeats {
public:
    enum class Role : std::uint8_t { None, Player1, Player2, Waiting };
    void added(std::uint32_t id);     // a pad connected (again: ignored)
    void removed(std::uint32_t id);   // a pad gone (an unknown one: ignored)
    Role role(std::uint32_t id) const;
    std::uint32_t seat(int player) const { return seats_[player & 1]; }   // 0 = empty
    // player 1's report takes this pad (player 1's seat or a waiting pad), player 2's report takes only player 2's seat
    bool drives_player1(std::uint32_t id) const { const Role r = role(id); return r == Role::Player1 || r == Role::Waiting; }
    bool port2_connected() const { return seats_[1] != 0; }
    bool any_player1_pad() const { return seats_[0] != 0 || !waiting_.empty(); }
    std::size_t pads() const { return (seats_[0] != 0) + (seats_[1] != 0) + waiting_.size(); }

private:
    std::array<std::uint32_t, 2> seats_{};
    std::vector<std::uint32_t> waiting_;   // connection order
};

// The 32 neutral bytes (equal to platform_sif's neutral_pad_sample()).
std::array<std::uint8_t, 32> neutral_sample();
// The report byte (6..17) of a button's pressure; -1 for Select, L3, R3, Start (digital only). input_report.cpp (with
// the stick bytes and gamepad_sample).
int pressure_byte(Ds2 c);
// Stick bytes from -1..1 (docs/specs/input.md; y: -1 = up).
std::uint8_t stick_x_byte(float v);
std::uint8_t stick_y_byte(float v);

}  // namespace b3native::input

#endif
