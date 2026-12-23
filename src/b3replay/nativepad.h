// nativepad.h -- the live window as the native game's pad (native_play).
#ifndef B3REPLAY_NATIVEPAD_H
#define B3REPLAY_NATIVEPAD_H

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include <SDL3/SDL.h>

#include "../native/input_bindings.h"
#include "../native/input_keys.h"
#include "../native/pad_actuator.h"
#include "../native/pad_gyro.h"
#include "../native/pad_triggers.h"
#include "prompts.h"

namespace b3replay {

class NativePad {
public:
    static NativePad& instance();

    // --native-pad: on (opens the SDL gamepad subsystem; call on the window thread after SDL_Init)
    void enable();
    bool enabled() const { return enabled_.load(); }

    // Window thread: one event; true if the pad used it (keys, focus loss, gamepads coming and going).
    bool handle(const SDL_Event& e);
    // Window thread, once per frame: the open gamepads' state -> their merged report.
    void poll_gamepads();

    // Game thread: the report for this VBlank (keys composed with the gamepads); the ramp advances by dt seconds.
    std::array<std::uint8_t, 32> sample(float dt);
    // pad2 (local 2-player): port 2's report for this VBlank into `out` -- the second gamepad's (input_keys.h PadSeats:
    // pads by connection order; the keyboard and mouse stay player 1's).
    bool sample2(std::array<std::uint8_t, 32>& out);
    // the report the last sample() made (the PC SETTINGS page reads the window's pad while the game sees neutral)
    std::array<std::uint8_t, 32> last() const;
    // the Vita, vita_render_live.cpp: a host that samples its own controls (b3vita_pad_sample: the Vita's buttons
    // composed with the scripted keys) hands each port-1 report here
    void set_host_report(const std::array<std::uint8_t, 32>& r);
    // OWN-C2.1: the press edges (a button up in one host report, down in the next) of every host report since the last
    // take, counted per button (report bits 0-15)
    std::array<std::uint8_t, 16> take_presses();
    // the Vita, vita_render.cpp; b3r_pad_host_bound / b3r_pad_host_capture: a host that reads its own pad.
    bool host_bound(const b3native::input::GamepadState& g, bool driving, std::array<std::uint8_t, 32>& out);
    void host_capture(const b3native::input::GamepadState& g);
    // Scripted input (tests, b3r_pad_key): as a key event on the window.
    static constexpr std::uint16_t kTestPadCode = 1024;
    void key(std::uint16_t scancode, bool down);
    // PageUp (bit 0) / PageDown (bit 1) held on the keyboard (the window's or a script's): the PC SETTINGS page's
    // previous / next section. No pad button: the game never sees them.
    int page_keys() const { return page_keys_.load(); }
    // player 1's right stick pushed up (1) / down (2): the PC SETTINGS page's previous / next section on any controller
    // layout (the PS2 report's L2 / R2 carry nothing in the menus on the Xbox layout)
    int section_stick() const { return section_stick_.load(); }
    // the key map's context, from the game thread (driving: the race simulation runs) (`orbit`, the orbit camera's
    // input, also in the game's replay: tools/native/pad_context.h)
    void set_driving(bool on, bool orbit);

    // The window was closed: the game is asked to end (native_play polls b3r_quit_requested).
    void request_quit() { quit_ = true; }
    bool quit_requested() const { return quit_.load(); }
    // the window has the keyboard focus (native_play holds the game while it has not)
    bool focused() const { return focused_.load(); }
    // PAUSE WHEN UNFOCUSED (PC SETTINGS): off, the window counts as focused for native_play's hold
    void set_hold_unfocused(bool on) { hold_unfocused_.store(on); }
    bool hold_unfocused() const { return hold_unfocused_.load(); }
    // Accessibility, BOOST: Toggle (PC SETTINGS; b3settings boost_mode 1; input_keys.h BoostLatch): opt-in, it changes
    // the reports the game reads. Off (Hold, the default) the reports are untouched.
    void set_boost_toggle(bool on) { boost_toggle_.store(on); }
    bool boost_toggle() const { return boost_toggle_.load(); }
    // INSTANT RESTART (PC SETTINGS; b3settings instant_restart 1; input_keys.h RestartMacro): opt-in, it injects the
    // pause menu's RESTART presses.
    void set_instant_restart(bool on) { restart_on_.store(on); }
    bool instant_restart() const { return restart_on_.load(); }
    // CAR SERIES ON L1 / R1 (PC SETTINGS; b3settings series_shoulders 1, the default; input_keys.h ShoulderSeries): it
    // changes the reports the game reads on the car select page.
    void set_series_shoulders(bool on) { series_on_.store(on); }
    bool series_shoulders() const { return series_on_.load(); }
    bool restarting() const;
    std::uint64_t samples_taken() const { return taken_.load(); }
    // PC SETTINGS > CONTROLLER; src/native/pad_actuator.h: RUMBLE On / Off, its strength (percent) and the triggers'
    // motors.
    void set_rumble(bool on, int strength_percent, bool triggers) {
        rumble_on_.store(on);
        rumble_strength_.store(strength_percent);
        rumble_triggers_.store(triggers);
    }
    bool rumble_on() const { return rumble_on_.load(); }
    // 1.0.1 ANALOG TRIGGERS (input_keys.h GamepadTuning::analog_pedals): from PC SETTINGS, live
    void set_analog_pedals(bool on) { analog_pedals_.store(on); }
    void set_motors(int port, std::uint8_t small, std::uint8_t large);
    // pad1 (PC SETTINGS > CONTROLLER > ADAPTIVE TRIGGERS; src/native/pad_triggers.h): presentation only, off by default
    // (then no effect is ever sent).
    void set_adaptive_triggers(bool on, int strength_percent) {
        triggers_on_.store(on);
        triggers_strength_.store(strength_percent);
    }
    bool adaptive_triggers() const { return triggers_on_.load(); }
    void set_trigger_game(int port, const b3native::pad::TriggerGame& g);
    // pad1: the pads as they were before the game (window thread, when the window closes): triggers free, sensors off
    void release_pads();
    // the device the prompts show (the button prompts, the video skip hint): the last one used -- a key press, a
    // gamepad's button, a gamepad connected
    PromptDevice device() const;
    // the key caps the keyboard's prompts show (the key map's keys, in the menus' or the driving context); remap1: for
    // a pad device, the glyph positions of player 1's gamepad bindings (the defaults: PromptKeys{})
    PromptKeys prompt_keys(PromptDevice d = PromptDevice::kKeyboard) const;

    // src/native/input_bindings.h, controls.ini: the players' bindings. Player 1's keys and every player 1 pad, player
    // 2's pad; player 2's keys (none by default) drive port 2 too, which is then plugged in.
    void set_controls(const b3native::input::Controls& c);
    b3native::input::Controls controls() const;
    // the SDL_GamepadType of the pad a player uses (0 player 1, 1 player 2): the last of the player's pads to press a
    // button, connect or push a stick / trigger past half way (else the first open one); -1: none connected.
    int pad_type(int player) const;
    // the PC SETTINGS page's rebind: the next physical input of the device (a key down, a gamepad button, a stick or
    // trigger pushed past half way from rest) is taken instead of reaching the pad
    struct Capture {
        bool cancel = false;
        b3native::input::PhysInput in;
    };
    void begin_capture(b3native::input::Device d);
    void end_capture();
    bool take_capture(Capture& out);
    bool capturing() const;
    // input_bindings.h PortAction: the port actions a key drives (a bit per PortAction; 0 during a rebind or for a
    // window shortcut such as Ctrl + key)
    std::uint64_t port_mask(std::uint16_t scancode, unsigned sdl_mod = 0) const;
    std::uint64_t take_port_pad();
    // a script's HD TEXTURES key presses (key(): native_play --keys), each stamped with the first poll it applies to
    // (the newest poll handed to the renderer + 1, PhotoMode::game_poll), and taken by the render thread
    std::vector<std::uint32_t> take_hd_presses(std::uint32_t upto = 0xFFFFFFFFu);
    // tools/native/race_time.h: native_play says each VBlank whether a track page (Single Event's, Multiplayer's) is up
    // (b3r_race_time_page)
    void set_race_time_page(bool up) { race_page_.store(up); }
    int take_race_time_presses() { return race_presses_.exchange(0); }
    // tools/native/paint_select.h: native_play says each VBlank whether SELECT CAR takes input and whose page it is
    // (b3r_paint_page: 0 / 1, -1 none).
    void set_paint_page(int player) { paint_page_.store(player == 0 || player == 1 ? player : -1); }
    int paint_page() const { return paint_page_.load(); }
    int take_paint_presses() { return paint_presses_.exchange(0); }
    // the SHIFT UP / SHIFT DOWN presses since the last call (keys, player 1's pads); native_play applies them in a race
    // with TRANSMISSION Manual only (tools/native/gearbox.h)
    int take_shift_presses(bool up) { return (up ? shift_up_presses_ : shift_down_presses_).exchange(0); }
    // PARTY MODES' buttons since the last call -- bit 0 MOON JUMP held, bits 8..15 CRASH presses, 16..23 AI DRIVER
    // presses (the window's keys, a script's, player 1's pads)
    int take_party_keys() {
        const int moon = party_moon_keys_.load() > 0 || party_moon_pad_.load() ? 1 : 0;
        return moon | std::min(party_crash_.exchange(0), 255) << 8 | std::min(party_ai_.exchange(0), 255) << 16;
    }
    // REPLAY presses (key and pad) since the last call; native_play acts on them on a results page or in a replay
    int take_replay_presses() { return replay_presses_.exchange(0); }
    // native_play says each VBlank whether the game's replay is being watched (replay_view.h showing(), from the
    // request to the leave)
    void set_replay_showing(bool on) { replay_showing_.store(on); }
    // the paint panel's input on the game's VBlank grid: from panel_feed(true) (the game thread, as the panel opens)
    // each sample's report
    void panel_feed(bool on, int player = 0);
    std::vector<std::array<std::uint8_t, 32>> take_panel_reports();
    bool panel_feeding() const { return panel_feed_.load(); }
    // The first key bound to a port action as a label ("F9"; "-" when none): for the texts that name it
    std::string port_key_text(b3native::input::PortAction a) const;
    // Ctrl / GUI held, and that modifier is not itself bound to anything: a window shortcut, not a game key
    bool shortcut_mods(unsigned sdl_mod) const;

    // remaster-features menumouse.h: the mouse goes to MenuMouse (positions as fractions of the window)
    void mouse(int kind, float x, float y, int n);
    // typed text for the game's on-screen keyboard (native_play's b3r_text_mode while the keyboard is up).
    void set_text_mode(bool on) { text_mode_.store(on); }
    bool text_mode() const { return text_mode_.load(); }
    // a key that types while the game's keyboard is up (a letter, a digit, Enter ...: not a shortcut then); the
    // window's shortcuts check it first (a shortcut rebound to a letter does not fire while a name is typed)
    bool typing(std::uint16_t scancode, unsigned sdl_mod) const;
    void sync_text_input(SDL_Window* w);   // window thread, once per frame: SDL's text input follows the mode
    void type(const char* utf8);
    int take_text(char* out, int max);

private:
    std::array<std::uint8_t, 32> last_{};
    std::array<std::uint8_t, 16> host_presses_{};   // OWN-C2.1 (under mu_)
    bool host_default_ = true;                       // player 1's pad bindings are the 1.x defaults (under mu_)
    std::uint32_t host_buttons_ = 0;                 // the host pad's buttons held at its last sample (under mu_)
    // CAPHOOK PAD_MEMO (B3NATIVE_PAD_MEMO=1, default 0; nativepad.cpp host_bound): the bindings' report before the
    // Crashbreaker rule, kept for the last pad state / context / controls (memo_gen_ bumped by set_controls)
    int memo_on_ = -1;
    std::uint64_t memo_gen_ = 1, memo_at_ = 0;
    b3native::input::GamepadState memo_g_{};
    bool memo_driving_ = false;
    std::array<std::uint8_t, 32> memo_out_{};
    std::uint64_t memo_hits_ = 0, memo_calls_ = 0;
    mutable std::mutex mu_;
    b3native::input::KeyPad keys_;
    b3native::input::KeyPad keys2_{std::vector<b3native::input::KeyBinding>{}};   // player 2's keys (none by default)
    b3native::input::Controls controls_ = b3native::input::default_controls();
    bool keys2_on_ = false;                                                         // player 2 has keys (under mu_)
    int capture_ = 0;                     // 0 none, 1 keyboard, 2 gamepad (under mu_)
    bool capture_have_ = false;
    Capture capture_out_;
    std::vector<std::pair<SDL_JoystickID, std::array<bool, 10>>> capture_rest_;   // per pad: each analog input seen at rest
    void capture_got(const Capture& c);   // (mu_ held)
    std::array<std::uint8_t, 32> pads_ = b3native::input::neutral_sample();    // player 1's pads merged
    bool have_pads_ = false;
    std::array<std::uint8_t, 32> pad2_ = b3native::input::neutral_sample();    // pad2: player 2's pad
    bool have_pad2_ = false;
    b3native::input::PadSeats seats_;     // pad2: which pad is whose (under mu_)
    b3native::input::BoostLatch boost2_;  // pad2: player 2's BOOST Toggle (under mu_)
    std::vector<SDL_Gamepad*> open_;
    std::atomic<bool> enabled_{false}, quit_{false}, focused_{true}, hold_unfocused_{true}, boost_toggle_{false};
    std::atomic<int> page_keys_{0};
    std::atomic<int> section_stick_{0};   // settingsui // devnav1: PageUp (1) / PageDown (2) held
    b3native::input::BoostLatch boost_;   // (under mu_)
    b3native::input::RestartMacro restart_;
    bool restart_pending_ = false, combo_prev_ = false;   // (under mu_)
    std::atomic<bool> restart_on_{false};
    std::atomic<bool> series_on_{false};
    void ask_restart(const char* by);     // (mu_ held)
    void page_key(std::uint16_t scancode, bool down);   // page_keys_ (the section keys: port actions)
    bool shortcut_mods_locked(unsigned sdl_mod) const;  // (mu_ held)
    std::uint64_t port_pad_prev_ = 0;                   // (under mu_) the gamepad port actions held at the last poll
    std::atomic<std::uint64_t> port_pad_edges_{0};
    // tools/native/party_modes.h: PARTY MODES' buttons -- MOON JUMP's held keys and chord, CRASH / AI DRIVER presses
    std::atomic<int> party_moon_keys_{0}, party_crash_{0}, party_ai_{0};
    std::atomic<bool> party_moon_pad_{false};
    bool party_pad_prev_[3] = {};
    bool replay_pad_prev_[5] = {};   // replaycams
    // one of the replay viewer's actions (0 camera -, 1 camera +, 2 car -, 3 car +, 4 free camera)
    void replay_action(int k, const char* how);
    void party_key(std::uint16_t scancode, bool down);
    std::vector<std::uint32_t> hd_presses_;   // hdkey (under mu_)
    std::atomic<bool> race_page_{false};      // todrace
    std::atomic<int> race_presses_{0};
    b3native::input::PageChord race_chord_;   // the chord's withholding, kept until released (under mu_)
    bool race_keys_safe_ = true, race_pad_safe_ = true;   // the bindings take nothing the pages read (under mu_)
    void race_time_press(const char* by);
    std::atomic<int> paint_page_{-1}, paint_presses_{0};   // paintsel
    std::atomic<int> shift_up_presses_{0}, shift_down_presses_{0};   // gearbox
    bool shift_up_prev_ = false, shift_down_prev_ = false, replay_prev_ = false;
    std::atomic<int> replay_presses_{0};   // replayview
    std::atomic<bool> replay_showing_{false};   // replaycams (set_replay_showing)
    void shift_press(bool up, const char* by);
    bool paint_keys_safe_ = true;                           // its key is none SELECT CAR reads (under mu_)
    std::array<bool, 2> circle_prev_{};                     // each port's pad Circle at the last sample (under mu_)
    void paint_press(const char* by);
    std::atomic<bool> panel_feed_{false};
    int panel_player_ = 0;                                   // (under mu_)
    std::vector<std::array<std::uint8_t, 32>> panel_q_;      // (under mu_)
    std::array<std::uint8_t, 32> panel_prev_{};              // (under mu_) the last report queued
    void panel_queue();                                      // (mu_ held) the report of this sample, when it changed
    void paint_circle(int port, std::array<std::uint8_t, 32>& report, const std::uint8_t* pad);   // (mu_ held)
    std::atomic<std::uint64_t> taken_{0};
    PromptDeviceTracker tracker_;
    std::array<SDL_JoystickID, 2> active_pad_{};   // each player's last used pad (under mu_)
    std::array<int, 2> pad_type_{-1, -1};          // its SDL_GamepadType, -1 none (under mu_)
    std::array<int, 2> layout_logged_{-2, -2};     // the layout last logged per player (under mu_)
    int test_pad_type_ = -1;                       // B3NATIVE_TEST_PAD's SDL type, -1 none (under mu_)
    b3native::input::GamepadState test_pad_;       // its state (under mu_)
    std::array<std::uint8_t, 32> test_report() const;   // (mu_ held)
    std::array<std::uint8_t, 32> test_report(const b3native::input::GamepadState& g) const;   // (mu_ held) of `g`
    // the replay viewer's five actions on pad state `s` read into amt[] (the largest so far), then, while the game's
    // replay is watched, taken out of `s` (the game's report never has them); replay_edges acts on presses
    void replay_take(b3native::input::GamepadState& s, float amt[5]);
    void replay_edges(const float amt[5], bool prev[5], const char* how);
    bool test_replay_prev_[5] = {};   // the scripted test pad's presses
    void pad_used(SDL_JoystickID id);              // (mu_ held)
    bool keyboard_used_ = false;
    std::atomic<bool> text_mode_{false};
    bool composing_ = false;     // an input method's composition is open (its Enter commits it, not Done)
    double committed_at_ = -1;   // ... and when one was last committed (the Enter that did it may come just after)
    bool text_started_ = false;            // (window thread)
    std::vector<char> text_;               // (under mu_)
    float wheel_acc_ = 0;                  // (window thread)
    std::atomic<bool> rumble_on_{false}, rumble_triggers_{false};
    std::atomic<bool> analog_pedals_{true};
    std::atomic<int> rumble_strength_{100};
    b3native::pad::Motors motors_[2];      // (under mu_) the game's, per port
    std::uint64_t motors_ms_[2] = {0, 0};  // (under mu_) when they were handed (SDL ticks)
    struct Rumbling {
        SDL_JoystickID id = 0;
        b3native::pad::RumbleOut out;
        std::uint64_t at = 0;
    };
    std::vector<Rumbling> rumbling_;       // (window thread) what each pad was last given
    void give_rumble(const std::vector<std::pair<SDL_Gamepad*, int>>& pads);   // (window thread)
    // pad1: gyro steering (per pad: its sensors and steering state) and adaptive triggers (what each pad was given)
    struct Motion {
        SDL_JoystickID id = 0;
        bool sensors = false;              // gyro (and accelerometer) on: the player's gyro is on and the pad has one
        bool recentre_prev = false;
        b3native::pad::GyroSteer steer;
        std::uint64_t log_ms = 0;
        bool fx_sent = false;              // a trigger effect was ever sent (then the pad is put back free at the end)
        b3native::pad::Ds5Block fx_last{};
        b3native::pad::TriggerFx fx;
    };
    std::vector<Motion> motion_;           // (window thread)
    Motion& motion_of(SDL_JoystickID id);
    bool drive_prev_ = false;              // (window thread) the driving context at the last poll
    b3native::pad::TriggerGame trigger_game_[2];   // (under mu_)
    std::atomic<bool> triggers_on_{false};
    std::atomic<int> triggers_strength_{100};
    void give_triggers(const std::vector<std::pair<SDL_Gamepad*, int>>& pads);   // (window thread)
};

}  // namespace b3replay

#endif
