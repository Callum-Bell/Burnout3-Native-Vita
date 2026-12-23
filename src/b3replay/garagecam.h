// garagecam.h -- the garage camera (remaster-features): on the front end's car pages (SELECT CAR, YOUR GARAGE, any page
// CB3World::RenderFrontEnd draws a car on: Tick::fe_car) the right stick, or a left-button drag on the car
#ifndef B3REPLAY_GARAGECAM_H
#define B3REPLAY_GARAGECAM_H

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>

#include "capture.h"

namespace b3replay {

// The pure part (test_garagecam)
struct GarageOrbit {
    static constexpr float kIdleSeconds = 1.0f;      // the stick at rest this long: the game's spin comes back
    static constexpr float kResumeSeconds = 0.6f;    // eased in over this
    static constexpr float kDeadZone = 0.18f;        // the stick's (as the launcher's showroom turntable)
    static constexpr float kYawRate = 2.2f;          // rad/s at full stick
    static constexpr float kPitchRate = 1.0f;        // rad/s at full stick
    static constexpr float kDragYaw = 3.6f;          // rad per window width dragged
    static constexpr float kDragPitch = 1.6f;        // rad per window height dragged
    static constexpr float kPitchUp = 0.40f;         // the elevation at most this above the game's
    static constexpr float kPitchDown = 0.0f;        // and this below it (none: the room's cones)
    static constexpr float kMinElevation = 0.03f;    // never lower than this over the horizontal (rad)
    static constexpr float kMaxElevation = 0.80f;    // nor higher than this
    static constexpr float kMaxEyeAboveCar = 2.4f;   // the eye at most this over the car's origin (m; under the beams)
    static constexpr float kCut = 0.35f;             // a game turn larger than this in one tick is a cut, not the spin
    // The drift guard (padpaint): a worn stick resting just past the dead zone must not hold the view for ever.
    static constexpr float kFirm = 0.6f;
    static constexpr float kMoveDelta = 0.05f;

    bool engaged = false;   // input seen in this run of car ticks
    float yaw = 0;          // the view's turn from the game's camera about the vertical (rad, -pi..pi)
    float pitch = 0;        // its elevation above the game's (rad)
    float idle = 0;         // seconds since the last input
    float resume = 1;       // 0: the view held (the game's spin taken out), 1: the game's spin fully back
    bool have_prev = false;
    float prev_angle = 0;   // the game camera's angle round the car at the last tick
    float ref_x = 0, ref_y = 0;   // the drift guard: the stick where it last moved
    float still = 0;              // seconds since it moved (kMoveDelta)

    // The stick's value past the dead zone, rescaled to 0..1 (sign kept)
    static float dead(float v);
    // Whether this tick's stick counts as input (the drift guard above; dead zone and all), and the guard stepped
    bool stick_counts(float dt, float stick_x, float stick_y);
    // One tick of dt seconds: the stick (-1..1, y down positive, dead zone not yet applied), the drag since the last
    // tick (window fractions), the game camera's angle round the car (camera_angle), its elevation there
    void step(float dt, float stick_x, float stick_y, float drag_x, float drag_y, float game_angle, float game_elevation,
              float right = 1.0f, float max_elevation = kMaxElevation);
    void reset() { *this = GarageOrbit{}; }
};

// The view's pivot for camera `c` and the car's matrix `car`: on the vertical through the car's position, at the height
// where the camera's view ray passes it. False when the camera looks straight up / down or sits on that vertical.
bool orbit_pivot(const Camera& c, const Mat34& car, float pivot[3]);
// The game camera's angle round the car relative to the car's heading (its bearing from the car about the vertical, as
// orbit_camera's yaw turns it, less the car's), its elevation over the pivot (radians)
float camera_angle(const Camera& c, const Mat34& car);
float camera_elevation(const Camera& c, const float pivot[3]);
float yaw_right(const Camera& c, const float pivot[3]);
// The elevation over `pivot` at which camera `c`'s eye (kept at its distance from the pivot) is kMaxEyeAboveCar over
// the car's origin `car_y`
float eye_cap_elevation(const Camera& c, const float pivot[3], float car_y);
// `c` turned about `pivot`: `yaw` about the vertical (R_y: x' = x cos + z sin, z' = z cos - x sin), then `pitch` about
// the horizontal across the view (positive: up).
void orbit_camera(Camera& c, const float pivot[3], float yaw, float pitch);
// The offsets between two ticks' (yaw by its shorter way round)
void orbit_lerp(const float a[2], const float b[2], float frac, float out[2]);

class GarageCam {
public:
    static GarageCam& instance();

    // PC SETTINGS > GARAGE CAMERA (default On); off: no input taken, the views the game's
    void set_enabled(bool on) { enabled_.store(on); }
    bool enabled() const { return enabled_.load(); }
    // render thread, each frame: the PC SETTINGS page or photo mode has the input (the stick is not ours then)
    void set_blocked(bool on) { blocked_.store(on); }
    // window thread: player 1's pads' right stick (-1..1, y down positive; the larger deflection of the pads)
    void set_window_stick(float x, float y);
    // game thread: the scripted test pad's right stick (nativepad.h kTestPadCode + 34..37)
    void set_test_stick(float x, float y);
    // render thread (the menu mouse, on a car page): a drag by (dx, dy) window fractions
    void add_drag(float dx, float dy);
    // game thread (b3r_submit): the input as it is now applies from `poll` on
    void note_poll(std::uint32_t poll);
    // render thread (LiveFeed::push, every tick in order): the tick's offsets (Tick::fe_orbit); not a car tick: the
    // orbit ends
    void on_tick(Tick& t);
    // render thread: a car page is on screen (the menu mouse drags instead of clicking there)
    bool car_page() const { return car_page_.load(); }

private:
    GarageCam() = default;
    struct Input {
        std::uint32_t poll = 0;
        float x = 0, y = 0, dx = 0, dy = 0;
    };
    std::mutex mu_;
    std::atomic<bool> enabled_{true}, blocked_{false}, car_page_{false};
    float win_x_ = 0, win_y_ = 0, test_x_ = 0, test_y_ = 0, drag_x_ = 0, drag_y_ = 0;   // (under mu_)
    Input last_;                 // the last stamped (under mu_)
    std::deque<Input> inputs_;   // stamped, not yet taken by the render thread (under mu_)
    // render thread
    GarageOrbit orbit_;
    Input now_;
    std::uint32_t prev_vblank_ = 0;
    bool log_ = false, log_checked_ = false;
    int log_every_ = 0;
};

}  // namespace b3replay

#endif
