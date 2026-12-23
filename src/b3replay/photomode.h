// photomode.h -- photo mode (remaster-features "Photo mode"): from the race's pause menu, a free camera over the frozen
// scene, the HUD and the pause menu hidden, for screenshots. Renderer only.
#ifndef B3REPLAY_PHOTOMODE_H
#define B3REPLAY_PHOTOMODE_H

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <SDL3/SDL.h>

#include "b3gfx/b3gfx.h"
#include "../native/input_bindings.h"
#include "capture.h"
#include "notice.h"
#include "photohud.h"
#include "prompts.h"

namespace b3replay {

// The window's gamepads merged (NativePad::poll_gamepads): sticks -1..1 (y down positive, as SDL), triggers 0..1
// rebind2
struct PhotoPad {
    float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
    bool south = false, east = false, west = false, north = false, l1 = false, r1 = false, target = false, toggle = false;
    bool up = false, down = false, left = false, right = false, start = false, back = false;
    bool slow = false, blur_less = false, blur_more = false;
    bool motion = false, shutter_faster = false, shutter_slower = false;   // R3 alone; R3 + D-pad left / right
    bool connected = false;
    bool any_button() const {
        return south || east || west || north || l1 || r1 || target || toggle || up || down || left || right || start || back || slow ||
               blur_less || blur_more || motion || shutter_faster || shutter_slower || lt > 0.25f || rt > 0.25f;
    }
};

// The depth of field's pure parts (test_photomode)
struct PhotoDof {
    static constexpr int kLevels = 6;
    static constexpr float kMaxStops = 4.0f;
    bool on = false;
    int level = 4;            // blur strength 1..kLevels
    int target = 0;           // 0: the player's car, 1: the screen centre
    float stops = 0;          // the focus offset: the distance x 2^stops (-kMaxStops..kMaxStops)
    // the largest blur circle's radius, a fraction of the output height (0 when off)
    float radius() const;
    void toggle() { on = !on; }
    void blur(int dir);       // the level -1 / +1, clamped; 0: the next level, cycling (the pad's Start)
    void next_target() { target = 1 - target; stops = 0; }
    void focus(float dstops); // nearer (< 0) / farther, clamped
    // the frame's parameters from camera `cam`; `car`: the player's car's position (nullptr: none); `view_proj`: the
    // frame's (column-major).
    b3gfx::FrameParams::Dof params(const Camera& cam, const float* car, const float* view_proj = nullptr, int* subject = nullptr) const;
    // the help box's status ("DOF OFF", "DOF 4   FOCUS CAR", "DOF 2 FOCUS CENTRE X1.41"); subject 0: by the target
    std::string status(int subject) const;
};

// the motion blur's pure parts (test_photomode; b3gfx FrameParams::Motion).
struct PhotoMotion {
    enum Mode : int { kOff, kTracking, kPanning, kStatic, kModes };
    static constexpr int kShutters = 6;
    int mode = kOff;
    int shutter = 3;                       // 1/500, 1/250, 1/125, 1/60, 1/30, 1/15 s
    bool on() const { return mode != kOff; }
    int denominator() const;
    float seconds() const { return 1.0f / float(denominator()); }
    void next_mode() { mode = (mode + 1) % kModes; }
    void step_shutter(int dir);            // -1 faster (less blur), +1 slower; clamped
    static const char* mode_name(int mode);   // "OFF", "TRACKING", "PANNING", "STATIC"
    std::string status() const;            // "MOTION OFF", "MOTION PANNING 1/60"
    // The frame's parameters from camera `cam` (its position `eye` = cam.m.r[3]) and the frame's vehicles
    b3gfx::FrameParams::Motion params(const Camera& cam, const std::vector<Vehicle>& cars, std::uint32_t subject) const;
};

// The free camera's pure parts (test_photomode)
struct PhotoCam {
    float pos[3] = {};
    float yaw = 0, pitch = 0, roll = 0;   // radians; yaw 0 looks along +z, pitch up positive, roll clockwise positive
    float fov = 1.0f;                     // vertical field of view, radians
    // how long the field of view, the roll and the focus keys have been held one way (their speed-up)
    struct Hold {
        int dir = 0;
        float held = 0;
    };
    Hold hold_fov, hold_roll, hold_focus;
    void forward(float f[3]) const;
    void right(float r[3]) const;         // screen right, level (no roll)
    // from a game camera: its position, its `at` as yaw / pitch, no roll, its vertical field of view
    void from(const Camera& c);
    // as a game camera (rows: screen left, up, at, position; the view window from `fov` at `game`'s aspect); the rest
    // (LOD inputs, the game's screen matrix, near / far) is `game`'s, the near plane at most 0.1 m
    Camera camera(const Camera& game) const;
};

// the strip's table from the bindings: the first key of each action (two where the table has an alternative), the first
// button of each control as a glyph or a text chip
PhotoKeys photo_keys_from(const b3native::input::PortControls& b);

class PhotoMode {
public:
    static PhotoMode& instance();

    // game thread (native_play, b3r_set_paused): the race's pause menu is up. Off: photo mode ends.
    void set_game_paused(bool on);
    bool game_paused() const;
    // game thread (native_play: the pause menu's PHOTO MODE row): enter as P does (stamped in game time). False when it
    // cannot be entered now (not paused, no single-view race picture) or is on already.
    bool request_enter(const char* how);
    // render thread: a race picture (one view) is on screen and no page (PC SETTINGS) over it: it can be photographed
    void set_scene(bool on);
    // the replay viewer's free camera: while the game's replay plays (on), photo mode can be entered with the game
    // running (the replay goes on under it: the camera is the only thing that changes); off ends it unless paused
    void set_live_ok(bool on);
    // FREE CAMERA: enter (when it can be) or leave. True when it changed
    bool toggle_live(const char* how);
    // render thread, gameopts (MIRROR MODE): the race is drawn mirrored, so the camera's horizontal controls (look,
    // move sideways, roll) act reversed in the world and stay right on screen.
    void set_mirror(bool on) { std::lock_guard<std::mutex> l(mu_); mirror_ = on; }

    // A key (an SDL scancode) down / up from the window or a script. Returns true when photo mode took it (a key down
    // while on, or the key that turned it on); key ups are recorded and still passed on (the pad releases its keys).
    bool key(std::uint16_t scancode, bool down, bool repeat = false, unsigned mods = 0);
    // window thread: one SDL event (keys, the mouse while on). True when taken.
    bool handle(const SDL_Event& e);
    // window thread, once per frame: the gamepads (L3 + R3 enters / leaves; the camera's controls while on). `now_s`:
    // the time in seconds (tests; < 0: the steady clock), for the motion button's press length
    void pad(const PhotoPad& p, double now_s = -1);
    // the keys of photo mode's actions (the PortAction::Photo* ones, and PhotoMode's own key to enter and leave); the
    // defaults are the keys of the text above. Any thread; a change applies from the next key or step.
    void set_bindings(const b3native::input::PortControls& b);

    bool active() const;
    // the game sees a neutral pad: photo mode on, or a pad button that left it still held
    bool holds_input() const;

    // render thread: advance the camera by dt seconds (the first call after entering starts it from `game`)
    void advance(float dt, const Camera& game);
    // render thread: the free camera as a game camera (false when off or not started)
    bool camera(const Camera& game, Camera& out) const;
    // Game time (see above). Game thread (b3r_submit): the newest poll handed to the renderer.
    void set_game_poll(std::uint32_t poll);
    // render thread, before the game can reach photo mode: stamp and keep the events from now on
    void enable_game_time();
    // render thread: replay the events up to `poll` (never backwards). `game_cam(p, cam)`: the game's camera at poll p
    // (the free camera starts there when photo mode is entered, or R pressed, at p)
    void advance_to(std::uint32_t poll, const std::function<bool(std::uint32_t, Camera&)>& game_cam);
    // render thread: the poll the replay has reached
    std::uint32_t game_time_poll() const;
    // any thread: the newest poll handed to the renderer (set_game_poll; hdkey stamps a script's HD TEXTURES key with
    // it)
    std::uint32_t game_poll() const;
    // render thread: the free camera at `poll` as a game camera (false when photo mode is off there, not started, or
    // the replay is not at `poll`)
    bool camera_at(std::uint32_t poll, const Camera& game, Camera& out) const;

    // render thread: the depth of field of the window's photo frame from camera `cam` (`car`: the player's car's
    // position or nullptr); off: `out` stays off. And of the game-time shot at `poll` (as camera_at).
    void dof(const Camera& cam, const float* car, const float* view_proj, b3gfx::FrameParams::Dof& out);
    bool dof_at(std::uint32_t poll, const Camera& cam, const float* car, const float* view_proj, b3gfx::FrameParams::Dof& out) const;
    PhotoDof dof_state() const;
    // the motion blur of the window's photo frame / of the game-time shot at `poll`, as dof() / dof_at()
    void motion(const Camera& cam, const std::vector<Vehicle>& cars, b3gfx::FrameParams::Motion& out) const;
    bool motion_at(std::uint32_t poll, const Camera& cam, const std::vector<Vehicle>& cars, b3gfx::FrameParams::Motion& out) const;
    PhotoMotion motion_state() const;

    // render thread: the photo UI (photohud.h: the readouts at the top right, the controls strip at the bottom), as H /
    // Y has it set; never part of a screenshot (drawn after it).
    void draw_help(b3gfx::Device& dev, int w, int h, float dt, PromptDevice device, int hud_size, std::vector<b3gfx::DrawItem>& out);
    PhotoUi ui() const;
    const PhotoKeys& keys() const { return keys_; }
    // the controls as plain text for the keyboard or the pad (logs, tests), with the field of view in degrees and the
    // depth of field's status (`subject` as PhotoDof::params gives it)
    static std::vector<std::string> help_lines(bool pad_prompts, int fov_deg, const PhotoDof& dof = PhotoDof{}, int subject = 0,
                                               const PhotoMotion& motion = PhotoMotion{});

private:
    PhotoMode() = default;
    bool can_enter_locked() const;
    void enter_locked(const char* how);
    void leave_locked(const char* how);
    void cycle_ui_locked();

    mutable std::mutex mu_;
    bool mirror_ = false;   // set_mirror
    bool paused_ = false, scene_ = false, active_ = false, started_ = false;
    bool live_ok_ = false;   // replaycams
    PhotoUi ui_ = PhotoUi::kFull;
    bool ui_fresh_ = false;      // photo mode was entered: the UI slides in again (draw_help)
    PhotoKeys keys_;
    b3native::input::PortControls bind_ = b3native::input::default_port();
    bool pad_latch_ = false;     // the pad button that left photo mode is still held
    bool pad_both_ = true;       // the toggle chord was down at the last pad() (an edge enters / leaves)
    bool l3_solo_ = false;       // the target button is held and the toggle chord has not been pressed with it
    bool r3_solo_ = false;       // the motion button likewise (released alone: the next mode) -- a click
    double r3_since_ = 0;        // when it went down (seconds)
    static constexpr double kClickS = 0.3;
    static constexpr float kClickStick = 0.3f;
    PhotoDof dof_;               // the window's depth of field (key(), pad(), advance())
    PhotoMotion motion_;         // the window's motion blur (key(), pad())
    int subject_ = 0;            // what it last focused on (dof()), for the help box
    PhotoPad pad_, pad_prev_;
    std::array<bool, 512> held_{};
    float mouse_dx_ = 0, mouse_dy_ = 0, wheel_ = 0;
    bool reset_ = false;
    PhotoCam cam_;
    std::uint64_t serial_ = 0;   // entries (logs)
    // game time
    struct Event {
        enum Kind : std::uint8_t { kEnter, kLeave, kKey, kReset };
        std::uint32_t poll;   // the first poll it applies to
        Kind kind;
        std::uint16_t scancode;
        bool down;
    };
    void record_locked(Event::Kind kind, std::uint16_t scancode = 0, bool down = false);
    bool game_time_ = false;
    std::uint32_t game_poll_ = 0;
    std::deque<Event> events_;
    struct Replay {
        bool active = false, started = false;
        std::uint32_t poll = 0, start_poll = 0;
        std::array<bool, 512> held{};
        PhotoCam cam;
        PhotoDof dof;
        PhotoMotion motion;   // photoblur
    } replay_;
    PhotoHud hud_;   // render thread
};

}  // namespace b3replay

#endif
