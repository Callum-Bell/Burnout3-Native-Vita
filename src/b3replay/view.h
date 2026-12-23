// b3replay view: the draw path shared by the offline replay (b3replay <capture>) and the live renderer (b3replay
// --live, docs/native-renderer.md)
#ifndef B3REPLAY_VIEW_H
#define B3REPLAY_VIEW_H

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <cmath>
#include <unordered_set>
#include <utility>
#include <memory>
#include <string>
#include <tuple>
#include <array>
#include <functional>
#include <future>
#include <set>
#include <unordered_map>
#include <vector>

#include "a11y.h"
#include "xboxglow.h"   // tunnel_lights_env
#include "b3asset/carpaint.h"
#include "b3report/sysinfo.h"   // b3port::ProcessMemory (the HD prepare's log)
#include "b3asset/crash.h"
#include "b3gfx/b3gfx.h"
#include "capture.h"
#include "coronas.h"
#include "rain.h"     // the falling rain
#include "effects.h"
#include "menumouse.h"
#include "prepworker.h"
#include "prompts.h"
#include "hudmods.h"   // the race HUD's opt-in additions (RPM METER, BOOST BAR SHAKE)
#include "trackrays.h"
#include "../b3view/carscene.h"
#include "../b3view/crashscene.h"
#include "../b3view/scene.h"
#include "../b3view/sun.h"
#include "fastroute.h"

namespace b3replay {

namespace ghost { struct Lap; }   // ghost.h

// ---- asset matching -------------------------------------------------------------------------------------------------

// The route under <game>/TRACKS whose STATIC.DAT has `size` and `units`, scored by the camera samples (median distance
// to the current unit's centre; the closest wins, ties by path). Empty if none.
std::string find_route(const std::string& game, std::uint32_t size, int units, const std::vector<const Tick*>& samples);
// The samples find_route scores for ticks [first, last] of `ticks` (at most ~400, evenly spaced).
template <class Ticks>
std::vector<const Tick*> route_samples(const Ticks& ticks, std::size_t first, std::size_t last) {
    std::vector<const Tick*> out;
    const std::size_t step = std::max<std::size_t>(1, (last - first) / 400);
    for (std::size_t i = first; i <= last; i += step) out.push_back(&ticks[i]);
    return out;
}

// `head` = the file's first 0x1000 bytes (match_car); `bytes` = the whole file, read at the scan on the PC and on first
// use on the Vita (a 192 MB heap: every car on the disc preloaded ran it out).
struct CarFile {
    std::string path;
    mutable std::vector<std::uint8_t> bytes;
    std::vector<std::uint8_t> head;
    mutable bool partial = false;
    mutable std::uint32_t used = 0;    // car_file_epoch() at its last full() (live.cpp race_exit drops old bytes)
    mutable bool dropped = false;      // its bytes dropped at a race exit (full() clears it)
    std::vector<std::uint8_t>& full() const;
};
const std::vector<std::uint8_t>& car_bytes(const CarFile& cf);
std::atomic<std::uint32_t>& car_file_epoch();   // one more at each race exit (live.cpp)
std::vector<CarFile> scan_cars(const std::string& game);
}  // namespace b3replay
namespace b3native { struct ExtraScan; }
namespace b3replay {
// the extra cars folders as the game reads them (tools/native/extra_series.h extra_scan_all)
b3native::ExtraScan extra_cars_now();
// Car files whose header bytes 0x00..0x4C equal the captured vehicle data's and whose later header words do too,
// relocated by one load offset (carmatch.h: the taxis share the first 0x4C); -1 if none (`candidates`: how many).
int match_car(const std::vector<CarFile>& cars, const ModelHead& head, int* candidates);

// ---- interpolation --------------------------------------------------------------------------------------------------

Mat34 lerp(const Mat34& a, const Mat34& b, float t);       // rotation by slerp, row lengths and translation linearly
Vehicle lerp(const Vehicle& a, const Vehicle& b, float t);
void lerp_into(Vehicle& o, const Vehicle& a, const Vehicle& b, float t);
void lerp_motion_into(Vehicle& o, const Vehicle& a, const Vehicle& b, float t);   // // natperf R2: lerp into o

// What one displayed frame shows: the tick's track state, its vehicles and camera, blended towards the next tick.
struct Frame {
    Camera tick_cam;             // the tick's game camera as captured (not interpolated)
    // orbitcam.h: how far each view (0: cam) is turned from the game's camera, 0 (the game's) .. 1 (kOrbitMarkerFade or
    // more): the game's world-anchored markers drawn where the game projected them shrink away by it
    float orbit_away[2] = {0.0f, 0.0f};
    std::size_t tick = 0;
    float alpha = 0;
    std::uint8_t race_time = 0;  // 0 the TIME OF DAY row's, 1 day, 2 night; weather: 3 rain, 4 night rain (drawn only)
    bool mirror = false;         // MIRROR MODE's race, the 3D drawn mirrored
    Camera cam;
    std::vector<Vehicle> vehicles;
    int slot_unit[17], slot_kind[17];
    std::uint16_t vis[17] = {};
    std::int8_t backdrops[8];
    int env_unit[17] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};   // reflect-tunnel: Tick::env_unit / env_car / env_track
    std::uint32_t env_car = 0;
    int env_track = -1;
    // props (capture version 2): the tick's mode switch and hidden placements, the dynamic props interpolated
    int props_off = -1;
    std::vector<std::uint16_t> hidden;   // sorted
    int current_unit = -1;               // the camera unit (+0x1C4 block): RenderWater's water choice
    int water_on = -1;                   // D_00665F1D (-1 unknown)
    std::vector<Prop> props;
    CrashState crash;                    // the tick's crash ramps and pickups (static; not interpolated)
    // effects (capture version 3): shadow switches, the trail emitters, the clock at the displayed time
    FrameEffects fx;
    // animated track materials: the tick's update-list state as captured (anim_valid), a continuous scroll (period 0)
    // blended to the displayed time; without the capture block View::anim_states recomputes it from anim_now
    bool anim_valid = false;
    std::vector<AnimMaterial> anim;
    float anim_now = 0;
    // HUD / 2D: the tick's Gt2d frame, held (not interpolated) until the next tick's
    std::shared_ptr<const HudFrame> hud;
    std::shared_ptr<const HostCarousel> carousel;   // the carousel slots whose model is not their picture's
    std::uint32_t fe_car = 0;            // the front end's car is drawn (Tick::fe_car)
    int fe_player = -1;                  // whose car it is (Tick::fe_player)
    int fe_viewer = -1;                  // the CAR VIEWER's car and background colour (Tick::fe_viewer), -1 not
    // fe2: the tick's static-track fingerprint (Tick::route_size / route_units): the front end's showroom
    std::uint32_t route_size = 0;
    int route_units = 0;
    // the sun corona: the tick's camera-record inputs and world clock (the flicker; not interpolated)
    SunCam sun;
    float sun_now = 0;
    RadialBlurIn blur;                   // the tick's radial blur parameters (held, not interpolated)
    PostIn post;                         // the bloom, the directional blur, the blur choice (held)
    // a 2-player split-screen tick: player 2's camera (viewport +0x130; `cam` is player 1's), interpolated
    bool split = false;
    Camera cam2, tick_cam2;
    // the tick's player 2 inputs (Tick::view2: streamed track 1's units, backdrops, camera unit and barriers), which
    // View::split_frame swaps in for view 2; set only in split frames
    View2In view2;
    // ghost.h: the tick's Time Attack lap and the lap's time at the displayed instant (the game's timer, CB3Score
    // +0x2C8, blended between ticks; 0 at the tick the lap began); lap_index -1: no lap running
    bool time_attack = false;
    int lap_index = -1;
    float lap_time = -1;
    // DT-CUT2 #1 (B3NATIVE_FRAME_INPLACE, live.cpp LiveScene::race_frame): nonzero = built by the race slots' path,
    // that build's generation (its reuse key)
    std::uint64_t reuse_gen = 0;
};

// A window of consecutive ticks, by absolute index [first, last]: the offline capture's segment or the live feed's
// recent ticks.
class Timeline {
public:
    virtual ~Timeline() = default;
    virtual std::size_t first() const = 0;
    virtual std::size_t last() const = 0;
    virtual const Tick& at(std::size_t i) const = 0;
};

// How far the camera interpolation looks for the ticks where the camera value changed (2-tick frames move it every
// second tick; a camera unchanged for longer is held, not blended towards a far change).
constexpr int kCameraKeyReach = 8;

// The frame at tick i (first <= i <= last) blended by frac in [0, 1) towards tick i + 1; vehicles matched by guest
// address and model, the camera between the ticks where its value changed (cuts not blended)
Frame frame_at(const Timeline& tl, std::size_t i, double frac, bool interpolate, std::size_t reach = kCameraKeyReach, bool live = false,
               bool motion_only = false);
// DT-CUT2 #4 (B3NATIVE_FRAME_INTO=1|2, live.cpp LiveScene::race_frame): frame_at's frame built into `out` (any earlier
// content)
void frame_at_into(const Timeline& tl, std::size_t i, double frac, bool interpolate, std::size_t reach, bool live, bool motion_only, Frame& out);
// DT-CUT2 #1 (B3NATIVE_FRAME_INPLACE=1|2): `f` built by frame_at / frame_at_into / this from the same tick object
// tl.at(i)
void frame_at_inplace(const Timeline& tl, std::size_t i, double frac, bool interpolate, std::size_t reach, bool live, Frame& f);
// #1 / #4 =2: the whole Frame field by field (floats bitwise, members of padded structs one by one, shared pointers by
// address; reuse_gen not); false: `why` (optional) names the first differing field ("vehicles[3].wheel")
bool frame_same(const Frame& a, const Frame& b, std::string* why = nullptr);

// traffic-popin: traffic cars come and go gradually instead of at once (renderer only; the game's choice of what exists
// and where is untouched).
//   appear:   0 -> 1 over kTrafficAppearSeconds of game time from the tick the car came within the radius
//   distance: 1 -> 0 (smoothstep) over the last kTrafficFadeBand metres before the 275 m cut
//   vanish:   a traffic car the game removes inside the radius
constexpr float kTrafficDrawRadius = 275.0f;
constexpr float kTrafficFadeBand = 75.0f;
constexpr float kTrafficAppearSeconds = 0.6f;
constexpr float kTrafficVanishSeconds = 0.6f;
// Vehicle::since for vehicle k of tick i: the world clock of the first tick of its unbroken run within the radius
// (present, not kFar, no jump of more than 20 m between ticks: a slot reused for another car)
float traffic_since(const Timeline& tl, std::size_t i, std::size_t k, std::size_t* appear_tick = nullptr);
// The same for every vehicle of tick i (worked out once per tick and kept: frames repeat ticks; valid until the next
// call). split2: view 1 = player 2's view of a split screen (its own radius, Vehicle::cull2: Vehicle::since2).
const std::vector<float>& traffic_since_tick(const Timeline& tl, std::size_t i, int view = 0);
// The traffic cars removed within the radius during the last kTrafficVanishSeconds before tick i (vanish above), as
// they are drawn at world clock `now`: appended to `out`.
void traffic_vanishing(const Timeline& tl, std::size_t i, float now, std::vector<Vehicle>& out);
// B3NATIVE_VANISH_RESERVE=1|2, default 0; exact: the same cars in the same order: frame_at reserves the tick's cars
// plus traffic_vanishing_count
int traffic_vanish_reserve();
std::size_t traffic_vanishing_count(const Timeline& tl, std::size_t i);
// The fade (opacity) of vehicle v drawn at world clock `now` with the game camera at `cam_pos` (the factors above).
float traffic_fade(const Vehicle& v, float now, const float cam_pos[3], bool band = true);   // band false: without the 275 m band
// B3_TRAFFIC_PROBE=1 (live feeds) / b3replay --traffic-scan: one line per traffic car that comes within the radius at
// tick i (how: spawn / range / jump; its distance and screen position), per tick while it fades in
struct TrafficProbeStats {
    long appear[3] = {}, appear_on_screen[3] = {};   // spawn, range, jump
    long gone_despawn = 0, gone_despawn_on_screen = 0, gone_range = 0;
    long dist_hist[6] = {};                          // on-screen appearances by distance
};
void traffic_probe(const Timeline& tl, std::size_t i, TrafficProbeStats* stats = nullptr);

// what the displayed frame's 3D was drawn with, so world-anchored HUD markers can be projected again camfixes: the
// chased car of camera `c` among `vehicles` as View::apply_fov takes it
std::uint32_t chase_target(const Camera& c, const std::vector<Vehicle>& vehicles, std::uint32_t car_id, float& best, float& best_rear);

struct HudProjection {
    float view_proj[16] = {};                   // the 3D pass's view-projection (b3gfx column-major, clip y up)
    const std::vector<Vehicle>* vehicles = nullptr;   // the frame's (interpolated) vehicles
};

// ---- the route's scenes and the draw list ---------------------------------------------------------------------------

// a route's files and its two decoded models (View::prepare_track), before the GPU half (View::load_prepared)
struct TrackPrep {
    std::string route;
    std::vector<std::uint8_t> st, sm;   // STATIC.DAT, STREAMED.DAT
    b3asset::Model mh, ml;              // the high units (+ instances, backdrops, props) and the LOD units
    // B3_ROUTE_PIECES, default 1: the high model's textures hold no pixels (each is decoded again from STATIC.DAT at
    // `rasters[i]` just before its upload and freed after it)
    bool pieces = false;
    std::vector<std::size_t> rasters;
    std::vector<std::array<float, 3>> water_units;
    bool ok = false;
    std::string why;
    // the rest of load_track's files, read and decoded here (load_prepared only uploads them)
    b3asset::Enviro enviro;             // ENVIRO.DAT (b3view::read_route_enviro)
    bool enviro_ok = false;
    std::vector<std::uint8_t> global_txd;   // <game>/DATA/GLOBAL.TXD (empty: not read)
    bool global_ok = false;
    b3asset::DecodedRaster blur_mask;   // its "radialblurmask"
    bool blur_ok = false;
    b3asset::DecodedRaster car_slots[5];   // b3view::decode_car_globals
    int car_slots_n = 0;
    std::string car_why;
    std::vector<std::uint8_t> bgd;      // GAMEDATA.BGD
    bool bgd_ok = false;
    b3view::Sun::Flare flare;           // the lens-flare table (SLUS_210.50)
    double ms = 0;                      // the time it took (ms)
    double heap_peak_mb = 0;            // the heap in use at the decode's fullest step (malloc's statistics; 0: none)
    // fastroute.h: the high model's textures converted on the workers (by texture index; no `tex`: left to
    // load_prepared's fill)
    std::vector<b3view::ReadyTexture> ready;
    double ms_read = 0, ms_hi = 0, ms_lo = 0, ms_rest = 0, ms_wait = 0;
    // fastroute1's route cache (routecache.h): 0 none, 1 not in it (decoded), 2 read from it, 3 decoded and written, 4
    // decoded, not written (cache_why); the key and the file's read (ms_cache), the file's size
    int cache = 0;
    std::string cache_why;
    double ms_cache = 0, cache_mb = 0;
    // the blur mask's, the car slots' (1..4) and the crash objects' (b3view::crash_texture_name's order) textures' CPU
    // halves, made on a worker
    b3gfx::Device::PreparedTex blur_ready, slot_ready[5];
    std::vector<b3gfx::Device::PreparedTex> crash_ready;
};

// CAR REFLECTIONS' start value, 2 Enhanced; $B3_CAR_REFLECTIONS = off | original | enhanced overrides it (the golden
// record's reference look, tools/golden/baseline.sh; apply_view keeps it over the settings' value)
inline int car_reflect_default() {
    const char* e = std::getenv("B3_CAR_REFLECTIONS");
    return !e ? 2 : !std::strcmp(e, "off") ? 0 : !std::strcmp(e, "original") ? 1 : 2;
}

// reflect-tunnel: the car env map's track part (docs/car-shading.md) on by default
inline int car_env_override() {
    const char* e = std::getenv("B3_CAR_ENV");
    return !e ? -1 : !std::strcmp(e, "sky") ? 0 : !std::strcmp(e, "world") ? 1 : -1;
}

// the bloom's level, 1 Soft (the default of the PC SETTINGS) or 2 Standard (the game's own strength, drawn the way its
// GS does)
inline int bloom_level_env(int fallback) {
    const char* e = std::getenv("B3_BLOOM_LEVEL");
    return !e ? fallback : !std::strcmp(e, "soft") ? 1 : !std::strcmp(e, "standard") ? 2 : fallback;
}

// docs/remaster-features.md b3asset/carpaint.h: a local player's own paint, drawn only.
struct CarPaint {
    bool custom = false;
    std::uint32_t rgb = 0xC31E1E, rgb2 = 0x202020;
    bool second = false;
    bool decals = true;
    int finish = 0;
    // the other layers (0xRRGGBB as on screen), each used only while its switch is on: the decals' colour (the logos,
    // numbers and stripes), the wheels' (the rims; the tyres stay dark), the boost glow's (coronas.h)
    bool decal_custom = false, wheel_custom = false, flame_custom = false;
    std::uint32_t decal_rgb = 0xF0F0F0, wheel_rgb = 0xA5A5B4, flame_rgb = 0xFF7800;
    bool on() const { return custom || !decals || finish != 0 || decal_custom || wheel_custom; }
    bool operator==(const CarPaint&) const = default;
};
// The environment's paint for player `p` (0 / 1), over `base`: $B3_PAINT = RRGGBB (player 1; $B3_PAINT_P2 player 2) a
// custom colour, `game` the game's; $B3_PAINT_SECOND = RRGGBB the second colour; $B3_DECALS = 0 decals off, 1 on
CarPaint car_paint_env(int p, CarPaint base = {});
// Night mode (remaster-features; drawn only, off by default): GRAPHICS > TIME OF DAY: Night (pcsettings apply_view), or
// $B3_NIGHT=1 (wins over the setting; 0 forces day).
struct NightLook {
    bool on = false;
    bool moon = true;                                // MOON: the disc, its halo and its light
    float world[3] = {0.31f, 0.36f, 0.55f};          // the world's multiplier (after the desaturation)
    float sat = 0.42f, gamma = 1.18f, pivot = 0.5f;  // the grade: the saturation kept
    float sky[3] = {0.035f, 0.045f, 0.09f};          // the original sky's share in the night sky
    float zenith[3] = {0.004f, 0.007f, 0.022f};      // the night sky's gradient (frame units)
    float horizon[3] = {0.026f, 0.036f, 0.066f};
    float stars = 0.5f;
    float moon_disc[3] = {0.72f, 0.73f, 0.76f};       // the disc (frame units: bright enough for the bloom)
    float moon_size = 0.021f;                        // its angular radius (rad)
    float halo = 0.24f;
    float cloud = 0.6f;                              // the clouds lit by the moon
    float moonlight[3] = {0.55f, 0.66f, 0.88f};      // the moon's light: silver-blue (frame units)
    float car[3] = {0.95f, 0.45f, 0.8f};             // cars: SH scale, env scale, moon key gain
    float facing = 0.55f;                            // track: moonlit faces
    float flat = 0.5f;                               // track: the baked daylight's contrast flattened
    // the street lamps' coronas (nightfix, View::night_lamp_coronas): colour gain (GS units on the lamp's tint), half
    // size (m), the least half size as a share of the view's half width ($B3_NIGHT_LAMP_CORONA; gain 0: none)
    float lamp_corona[3] = {230.0f, 2.2f, 0.012f};
    float relief = 1.6f;                             // the track's relief by the moon when SURFACE DETAIL is off
    float lamp[3] = {1.0f, 0.93f, 0.80f};
    float shape[4] = {0.26f, 80.0f, 2.0f, 1.6f};     // light.frag: tan of the half angle, range, pool gain, throw gain
    // the projected beam (beam.frag): the spill's inner / outer half angle (deg), falloff d0 (m), the spill's gain,
    // fade start / end (m), dip (deg), lamp height above the ground (m)
    float spot[11] = {12.0f, 34.0f, 16.0f, 2.2f, 45.0f, 75.0f, 2.0f, 0.6f, 3.0f, 9.0f, 5.0f};   // spill to 34 deg (more spread)
    // how many cars get a projected beam: 8 (HIGH, ULTRA), 4 (MEDIUM), 0 = the ground quads (LOW, PS2 ORIGINAL);
    // pcsettings from the preset, $B3_NIGHT_LIGHTS wins
    int lights = 8;
    // tunnels: enclosed = smoothstep(0.6, 0.9, the roof rays' cover) x smoothstep(0.75, 0.95, the 60-degree ring's)
    float tunnel[6] = {0.15f, 0.35f, 0.5f, 0.8f, 60.0f, 140.0f};
    // the tunnels' light fixtures (DrawItem::night_emissive): gain over the pre-grade colour, texel luminance ramp
    // ($B3_NIGHT_FIXTURE; $B3_NIGHT_FIXTURES = "name,name,..." replaces the route's name list, to find the names)
    float fixture[3] = {1.0f, 0.6f, 0.8f};
    // street lights: how many lamps light the road (32 HIGH / ULTRA, 8 MEDIUM, 0 LOW / PS2: from `lights`)
    int street = -1;                                  // -1: from `lights`
    float street_shape[7] = {45.0f, 72.0f, 7.0f, 4.0f, 14.0f, 24.0f, 12.0f};
};
// the rain's look. By day the night grade's pass with day values (b3gfx Night::lit false): the world greyer and a
// little darker, its baked sun stripes softened
struct WeatherLook {
    float world[3] = {0.80f, 0.82f, 0.86f};
    float sat = 0.62f;
    float sky[3] = {0.30f, 0.31f, 0.33f};            // the original sky's share
    float zenith[3] = {0.19f, 0.20f, 0.22f};         // the overcast overhead
    float horizon[3] = {0.27f, 0.28f, 0.30f};        // and at the horizon (the fog's colour)
    float car[3] = {0.85f, 0.55f, 0.0f};             // the cars: SH scale, env scale, no key light (no sun)
    float flat = 0.35f;                              // the baked sun's contrast flattened (Night::flat)
    float sky_grey = 0.75f;                          // by day: the sky dome and backdrops this far to their own grey
    float wet = 1.0f;                                // the wet road (FrameParams::Surface::wet)
    float reflect[3] = {0.28f, 0.29f, 0.31f};        // by day: the wet road's sky (the full-screen specular's colour)
    float night_reflect[3] = {0.05f, 0.05f, 0.055f}; // at night: the town's light on the clouds, mirrored
    float fog_near = 1.8f;                           // the fog as at this times the distance
    float fog_max = 0.8f;                            // at least this much fog far away
    float night_sky[3] = {0.040f, 0.038f, 0.042f};   // night rain: the clouds lit by the town
    float night_horizon[3] = {0.060f, 0.055f, 0.055f};
    float night_moonlight = 0.35f;                   // the moonlight's share
};
inline bool night_env_set() { const char* e = std::getenv("B3_NIGHT"); return e && *e; }
// $B3_WEATHER = rain / 1 (on) or dry / 0 (off) wins over the WEATHER row
inline bool weather_env_set() { const char* e = std::getenv("B3_WEATHER"); return e && *e; }
inline bool weather_env_rain() { const char* e = std::getenv("B3_WEATHER"); return e && (*e == '1' || *e == 'r'); }
inline NightLook night_env() {
    NightLook n;
    const char* e = std::getenv("B3_NIGHT");
    n.on = e && *e && std::strcmp(e, "0") != 0;
    if (const char* m = std::getenv("B3_MOON"); m && *m) n.moon = std::strcmp(m, "0") != 0;
    const auto read = [](const char* name, float* v, int count) {
        const char* s = std::getenv(name);
        for (int k = 0; s && *s && k < count; ++k) {
            char* end = nullptr;
            const float x = std::strtof(s, &end);
            if (end == s) break;
            v[k] = x;
            s = *end == ',' ? end + 1 : end;
        }
    };
    read("B3_NIGHT_WORLD", n.world, 3);
    read("B3_NIGHT_SKY", n.sky, 3);
    read("B3_NIGHT_LAMP", n.lamp, 3);
    read("B3_NIGHT_BEAM", n.shape, 4);
    float g[2] = {n.sat, n.gamma};
    read("B3_NIGHT_GRADE", g, 2);
    n.sat = g[0];
    n.gamma = g[1] >= 0.1f ? g[1] : 0.1f;   // at least 0.1, NaN too
    read("B3_NIGHT_MOON", n.moonlight, 3);
    read("B3_NIGHT_STARS", &n.stars, 1);
    read("B3_NIGHT_SPOT", n.spot, 11);
    read("B3_NIGHT_TUNNEL", n.tunnel, 6);
    read("B3_NIGHT_FIXTURE", n.fixture, 3);
    if (const char* l = std::getenv("B3_NIGHT_STREET"); l && *l) n.street = std::clamp(std::atoi(l), 0, 32);
    read("B3_NIGHT_STREET_SHAPE", n.street_shape, 7);
    read("B3_NIGHT_FLAT", &n.flat, 1);
    read("B3_NIGHT_LAMP_CORONA", n.lamp_corona, 3);
    if (const char* l = std::getenv("B3_NIGHT_LIGHTS"); l && *l) n.lights = std::clamp(std::atoi(l), 0, 8);
    return n;
}
// The moon's direction for a route whose ENVIRO sun is `to_sun`: the sun's bearing (the baked shadows then fall away
// from the moon), its height kept between 10 and 20 degrees so the moon shows in the chase camera's view.
void moon_direction(const float to_sun[3], float out[3]);
// a texture upload a HUD build made without the device leaves to the render thread.
struct HudTexJob {
    int kind = 0;
    std::uint32_t key = 0;
    std::shared_ptr<const HudPicture> pic;
    std::vector<std::uint8_t> px;
    int w = 0, h = 0;
    std::uint64_t ns = 0;   // kind 1: fill_blur's time on the worker
};

struct View {
    NightLook night = night_env();              // night mode (remaster-features), set in post_frame / draw_list
    // whether frame `f` is drawn at night: the race's own choice on a track page (Frame::race_time,
    // tools/native/race_time.h: 1 day, 2 night), else night.on (TIME OF DAY, $B3_NIGHT). Drawn only.
    bool night_on(const Frame& f) const { return f.race_time ? f.race_time == 2 || f.race_time == 4 : night.on; }
    // whether frame `f` is drawn in the rain: the race's CONDITIONS (3 rain, 4 night rain; 1 / 2 dry), else WEATHER
    // (`rain`; held back: $B3_WEATHER only). Drawn only.
    bool rain = weather_env_rain();
    WeatherLook weather_look;
    void rain_frame(const Frame& f, float aspect, b3gfx::FrameParams& fp) const;   // the rain's grade (post_frame)
    void rain_sky_tint(const Frame& f, b3gfx::DrawItem& it) const;   // the rain's sky (draw_list)
    float follow_speed(const Frame& f, float dir[3]) const;          // the followed race car's speed (its wheels) and heading
    void rain_audio_frame(const Frame& f, const b3gfx::FrameParams& fp) const;   // the rain's sound (NativeAudio)
    float rain_audio_volume() const;   // RAIN VOLUME as the sound takes it ($B3_RAIN_VOLUME wins)
    float rain_volume = 1.0f;   // RAIN VOLUME (pcsettings: held back with weather, so 100 %)
    mutable float rain_clock_now = -1.0f;                            // (the race's clock seen last, and when: the pause)
    // the camera under a roof (a bridge, an overpass, a tunnel): 0..1, smoothed (~0.3 s in, ~0.5 s out, so a bridge's
    // shadow or a lattice does not flicker it); per view (split screen swaps it)
    struct RainCover { float v = 0; float now = 0; bool valid = false; };
    mutable RainCover rain_cover;
    float rain_cover_frame(const Frame& f) const;
    mutable float rain_log_last[3] = {-1.0f, -1.0f, -1.0f};   // (B3_RAIN_AUDIO_LOG: the last printed on / cover / enclosed)
    mutable b3live::FastClock::time_point rain_clock_wall{};
    void lens_drops_frame(const Frame& f, b3gfx::FrameParams& fp, float enclosed, float aspect) const;   // the lens drops (rain_frame)
    bool lens_drops_on = [] { const char* e = std::getenv("B3_RAIN_DROPS"); return !(e && *e == '0'); }();   // $B3_RAIN_DROPS=0: none
    bool rain_on(const Frame& f) const { return f.race_time ? f.race_time >= 3 : rain; }
    // frame f's brake levels (Vehicle::brake) from the timeline it was built from (frame_at(tl, i, frac)), only where
    // the lights are on (night, rain); called with apply_fov after frame_at where a race is drawn
    void frame_lights(const Timeline& tl, std::size_t i, double frac, Frame& f) const;
    bool night_at_load() const { return load_race_time ? load_race_time == 2 || load_race_time == 4 : night.on; }
    bool rain_at_load() const { return load_race_time ? load_race_time >= 3 : rain; }
    // the falling rain (rain.h; per view: split screen swaps it with player 2's) and its roofs (rain_sheltered)
    mutable Rain rain_layer;
    RainLook rain_look;
    mutable std::unordered_map<std::uint64_t, bool> rain_roof;
    bool rain_sheltered(const float p[3]) const;
    bool rain_dry_built = false;
    void rain_dry_build();   // DrawItem::dry per track draw (at the load in the rain, else on the first rain frame)
    // the lights' streaks on the wet road (rain.h wet_reflection; per view) and the ground under a light (rain_ground)
    mutable QuadLayer wet_layer;
    mutable Spray spray_layer;   // the spray from the wheels (rain.h; per view)
    // draw_list's quads of a frame (the lamps' heads, the light streaks, the rain, the spray): kept, so their capacity
    // is reused (no allocation per frame); the layers build them afresh each frame
    std::vector<CoronaQuad> scratch_lamps, scratch_wet, scratch_rain, scratch_mist;
    SprayLook spray_look;
    mutable std::unordered_map<std::uint64_t, float> rain_floor;
    bool rain_ground(const float p[3], float& y) const;
    std::uint8_t load_race_time = 0;   // the race's choice when its route loads (the tunnel cover grid is built then)
    // surface (remaster-features): GRAPHICS > SURFACE DETAIL / AMBIENT OCCLUSION (pcsettings); $B3_SURFACE* win
    bool surface_detail = false, ambient_occlusion = false;
    // SUN SHADOWS (remaster-features): GRAPHICS > SUN SHADOWS (pcsettings: the map's side and kernel from
    // ANTI-ALIASING); $B3_SUN_SHADOWS=0 / 1 wins over the row, $B3_SUN_SHADOW_SIZE / _FILTER / _STRENGTH (tuning) over
    // the rest
    bool sun_shadows = false;
    bool prop_shadows = false;   // props and instances cast too, while sun_shadows is on
    int sun_shadow_size = 2048, sun_shadow_filter = 0;
    float road_light = 0.75f;   // the route's open-road vertex light (load_prepared: road_light_level)
    // The frame's shadow box (FrameParams::SunShadow without the strength) towards `to_light`, around the view's car
    // (Frame::env_car, else the race car the camera follows); false: none (off, the light under 5 degrees, no car)
    bool sun_shadow_box(const Frame& f, const float to_light[3], b3gfx::FrameParams::SunShadow& out) const;
    int bloom_level = bloom_level_env(2);       // 1 soft, 2 standard (apply_view)
    std::string game;
    int car_lod = -1;                           // -1: the game's choice (game_lod), else forced
    bool deform = true;                         // damage deformation (--no-deform for comparisons)
    bool glass_damage = true;                   // GLASS DAMAGE off draws every car's glass intact (state 0)
    int car_reflect = car_reflect_default();                        // PC SETTINGS > CAR REFLECTIONS
    void apply_car_reflections(std::vector<b3gfx::DrawItem>& out, std::size_t first, float strength) const;
    // the game camera's view window scaled by fov_scale, the eye moved along its view direction so the chased car keeps
    // its size (fov_correction; docs/specs/settings-page.md)
    float fov_scale = 1.0f;
    bool fov_correction = true;
    // the chase camera's distance to the chased car x chase_distance and its eye raised chase_height (world units,
    // metres) along the camera's up
    float chase_distance = 1.0f;
    float chase_height = 0.0f;
    // the chased car is the view's own player car (`car_id`; view 0: kPlayerRaceCar), never another car that happens to
    // be ahead
    void apply_fov(Camera& c, const std::vector<Vehicle>& vehicles, std::uint32_t car_id = kPlayerRaceCar) const;
    // the game's time of the frame apply_fov is given next, in polls (fractional between ticks; the live view sets it).
    mutable double chase_clock = -1.0;
    static constexpr double kChaseEase = 10.0;
    struct ChaseEase {
        float w = 0.0f;                  // the offsets' weight now (0..1)
        double t = -1.0;                 // chase_clock at the last frame
        float at[3] = {};                // the view axis at the last frame
        float move = 0.0f, back = 0.0f, up = 0.0f, d = 0.0f;   // the full offsets last applied (w 1), the aim's distance
    };
    mutable ChaseEase chase_ease;
    std::vector<CarFile> cars;                  // scan_cars(game), once
    // B3VITA_CARSCAN_ASYNC=1, live.cpp LiveScene: scan_cars on a worker from the scene's start; `cars` stays empty
    // until cars_join() moves its result in.
    std::shared_ptr<std::future<std::vector<CarFile>>> cars_job;
    void cars_join();
    std::map<ModelHead, int> head_file;         // model header -> index into cars (-1 unmatched)
    std::set<std::uint64_t> payload_logged;     // vehicles (x2, + released) whose payload draw was logged once
    std::string route;                          // the loaded route folder ("" = none)
    std::uint32_t route_size = 0;
    int route_units = 0;
    b3view::Scene hi, lo;                       // the route's high and LOD units (+ instances, backdrops, props on hi)
    b3view::Scene sky;                          // ENVIRO.DAT: sky draws, sun, fog, specular (render3's model)
    std::map<int, std::vector<int>> hi_unit, hi_inst, lo_unit;  // unit -> item indices
    std::map<int, std::vector<int>> backdrop;   // STATIC +0x24 index -> items
    std::map<int, std::vector<int>> barrier;    // STATIC +0x28 index -> items (func_0021C010's barriers)
    std::vector<int> always;                    // props (water: below)
    // Water (RenderBeforeVehicles / RenderWater 0x21D550): per STATIC +0x2C / +0x30 object its items; per unit the
    // camera unit's high block +0x6E / +0x6F (object indices, -1 none) and +0x70 (water level), from STREAMED.DAT
    b3view::WaterTable water;                   // per STATIC +0x2C / +0x30 object its hi items
    std::map<int, std::vector<int>> prop_items; // STATIC +0x48 placement -> its hi items (hidden / moved per tick)
    std::map<int, int> item_prop;               // hi item -> placement
    // Cars (docs/native-renderer.md): the game's car model, per (file, paint, LOD block)
    std::map<std::tuple<int, int, int>, std::unique_ptr<b3view::CarModel>> car_models;
    // the CPU-side bytes this View holds (B3NATIVE_MEM_LOG's line): the route's models (geometry, texture pixels), the
    // car files read, the car models' own model copies
    struct Mem { std::size_t route_geom = 0, route_tex = 0, car_files = 0, car_file_bytes = 0, car_models = 0, car_model_bytes = 0; };
    // a route decode's buffers while it runs (prepare_track, any thread) and until load_prepared has them on the
    // device: the files (STATIC + STREAMED), the two models' geometry and texture pixels.
    struct DecodeMem { std::atomic<std::size_t> files{0}, geom{0}, tex{0}; };
    static DecodeMem& decode_mem();
    Mem mem() const;
    // dlworld fix 1 (B3_CAR_PREFETCH=<n>, default 2; 0 off): car models loaded ahead of their first draw, so a
    // vehicle's first frame or LOD change never reads the file and builds / uploads its model inside dl_world.
    int car_prefetch = [] { const char* e = std::getenv("B3_CAR_PREFETCH"); return e && *e ? std::atoi(e) : 2; }();
    std::size_t car_heads_seen = 0;
    bool car_prefetch_all = false;              // load the whole queue this frame (a new head list)
    std::set<std::pair<int, int>> car_pairs_seen;   // (file, paint) queued already
    std::vector<std::tuple<int, int, int>> car_queue;   // (file, paint, lod) to load
    bool car_loading_ahead = false;
    std::uint64_t car_loads_ahead = 0, car_loads_demand = 0;   // statistics
    void prefetch_cars(const std::vector<ModelHead>& heads, const std::vector<Vehicle>& vehicles);
    void prefetch_load(b3gfx::Device& dev);
    // B3_CAR_PAINT_SHARE, default 1; 0 off: a paint is only a CLUT of the file's atlas (read_car's palette changes
    // nothing else)
    bool car_paint_share = [] { const char* e = std::getenv("B3_CAR_PAINT_SHARE"); return !(e && *e == '0'); }();
    std::uint64_t car_paint_variants = 0;
    int paint_variant(int file, int paint);
    // the route's traffic set. A traffic type's head reaches the feed with its first vehicle, which the game spawns in
    // view (it fades in), so no per-frame prefetch can be ahead of its first draw.
    std::set<std::tuple<int, int, int>> car_set;   // (file, paint, block) listed for the loaded route
    std::string car_set_path;                      // its file ("" none)
    bool car_set_open = false;                     // car_set_path set for the loaded route
    // The same models in the same queue order.
    double car_set_slice_ms = 0;
    bool car_set_stepping = false;
    std::chrono::steady_clock::time_point car_set_t0{};
    std::uint64_t car_set_ahead0 = 0, car_set_var0 = 0, car_set_used0 = 0, car_set_steps = 0;
    std::size_t car_set_listed = 0, car_set_unknown = 0;
    bool car_set_step(b3gfx::Device& dev, double budget_ms);   // true: the queue done (or nothing slicing)
    // the pass's car model loads / thumbnail pictures / showroom env bakes (live.cpp's pass lines; ns)
    std::uint64_t pass_car_ns = 0, pass_car_n = 0, pass_thumb_ns = 0, pass_bake_ns = 0;
    void car_set_load(b3gfx::Device& dev, const std::vector<ModelHead>& heads, const std::vector<Vehicle>& vehicles,
                      fastroute::Load* fast = nullptr);
    // the car set's file of a route ("" none: B3_CAR_SET off)
    static std::string car_set_file(const std::string& route);
    // B3NATIVE_FAST_ROUTE not 0, no HD pack, no B3_MODEL_CPU=1 (the workers free the pixels)
    static bool fast_ok();
    // the car set's models' CPU halves queued on `L`'s workers (any thread: reads only the car files' paths and the
    // set's file), into L.cars / L.car_files
    static void fast_car_set(fastroute::Load& L, std::vector<std::string> paths, std::string set_file, bool paint_share);
    // the CPU halves of car_queue's models not ready yet, on `L`'s workers now (this thread waits, helping)
    void fast_car_queue(fastroute::Load& L);
    // car models' CPU halves the workers made, by car_models' key: car_model takes its own; the rest is dropped after
    // the car set's loads
    std::map<fastroute::CarKey, fastroute::CarReady> car_ready_;
    std::uint64_t car_ready_used_ = 0;
    // load_prepared's phases (ms: the high scene, the LOD scene, the rest) and car_set_load's (the workers' wait for
    // the queue's CPU halves, the loads)
    double lp_ms[8] = {};   // [5..7]: the rest's sky + blur mask + sun, car globals + crash objects
    void car_set_note(int file, int paint, int block);
    // the local players' paint ([0] player 1 and the front end's car, [1] player 2), and per car file its paint map and
    // the map's texture (made once, when a player's car first needs it; ok false: the car has one paint)
    CarPaint car_paint[2] = {car_paint_env(0), car_paint_env(1)};
    // the map is made on a worker (async_paint: the live window; the car is drawn in the game's paint until it is
    // ready, no frame waits ~30 ms for it) or at once (the offline tools)
    struct PaintMap {
        bool ok = false, pending = false;
        b3asset::CarPaintMap map;
        b3gfx::TextureId tex = b3gfx::kNone;
        std::future<std::pair<bool, std::string>> job;   // pending: fills `map`; (made, why not)
        double ms = 0;
    };
    std::map<int, PaintMap> paint_maps;
    bool async_paint = false;
    bool paint_frontend = false;                // frontend_frame: the front end's car is being drawn
    // that car (Tick::fe_car) and whose paint it takes: the car select page's player (Tick::fe_player; any other page
    // player 1's); every other race car on a front-end page keeps the game's paint
    std::uint32_t paint_fe_car = 0;
    int paint_fe_player = 0, paint_fe_logged = -2;
    const PaintMap* paint_map(b3gfx::Device& dev, int file);
    b3view::CarGlobals car_globals;             // texture slots 1-4 (GLOBAL.TXD), env sky and sun (ENVIRO.DAT)
    // Crash-mode game data (docs/native-renderer.md): the route's GAMEDATA.BGD stages as draws
    b3view::CrashScene crash_scene;
    int fallback_stage = -1;                    // captures without the game data: the stage found by start_stage
    bool crash_objects = true;                  // --no-crash: leave the ramps and pickups out (comparisons)
    bool finish_lines = true;
    bool free_view = false;                     // the frame is a free camera's (sky cap fade, own bloom)
    // draw_list's per-stage CPU times (static, vehicles, effects, game data, popcorn, coronas, sparks), ns summed while
    // prof_on (b3replay --profile)
    bool prof_on = false;
    std::array<std::uint64_t, 7> prof_ns{};
    static std::uint64_t prof_clock() { return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(b3live::FastClock::now().time_since_epoch()).count()); }                   // --no-finish: leave the start / finish lines out
    bool animate = true;                        // --no-anim: animated materials stay at frame 0 without scroll
    // Effects stage: shadows (and skid marks) after the cars; off with `show_effects` = false
    Effects effects;
    bool show_effects = true;
    EffectStats fx_stats;                       // of the last draw_list
    // Coronas: car lights, traffic lights and the boost glow after the fog pass; off with `show_coronas` = false or
    // with the effects (`show_effects`; the game's RenderPostFogEffects shares D_00665F2C with the skid marks)
    Coronas coronas;
    bool show_coronas = true;
    // B3_PERF_CORONAS=2 (pcsettings.cpp) keeps the race cars' coronas
    bool coronas_cars_only = false;
    // Contact effects and particles: scrapes, sparks, popcorn; off with `show_particles` = false (--no-particles, K) or
    // with the effects (`show_effects`, F)
    bool show_particles = true;
    CoronaArrays corona_arrays;                 // of the last draw_list
    CoronaStats corona_stats;
    const Camera* corona_view = nullptr;        // set: coronas for this camera (a free view)
    float render_aspect = 0;                    // the render's width / height (Hor+ widens the coronas' window test)
    // Sun corona and lens flare: CB3SunRenderer's sprites with the GPU sky test; off with `show_sun` (--no-sun / G);
    // `sun_occlusion` = false (--no-sun-test / O) draws them without the test (the tunnel glare)
    b3view::Sun sun;
    bool show_sun = true, sun_occlusion = true;
    // The post passes: the zoom blur CB3World::Render picks per tick (the directional one, or the boost radial blur of
    // water1) and the bloom; on by default (--no-blur / N, --no-bloom / T).
    bool show_blur = true, show_bloom = true, post_game = false, radial_undecided = false;
    // the radial blur's strength, a factor on its amount.
    float radial_scale = 0.5f;
    mutable double bloom_last = -1;             // the displayed time (in ticks) the bloom's kept picture was last advanced to
    b3gfx::TextureId blur_mask = b3gfx::kNone;
    // FX-1: the map blur's mask in the front end (no race loaded: blur_mask unset), made once from GLOBAL.TXD on the first
    // BLUR2D marker with B3VITA_GXM_MAPBLUR=1 (hud_list); 1 tried
    b3gfx::TextureId blur2d_mask = b3gfx::kNone;
    int blur2d_mask_tried = 0;
    // HUD / 2D stage: the Gt2d draws of the frame's tick over the 3D picture
    int skip_water = 0;                         // --skip-water[=2c|30], live2: 1 all, 2 STATIC +0x2C, 3 +0x30
    std::set<int> skip_units, skip_backdrops;   // --skip-units / --skip-backdrops: leave these out
    bool show_hud = true;                       // --no-hud / U
    bool hud_wide = true;                       // --hud-layout wide (default) | 43 / Y: edge anchoring at wide aspects
    bool hud_sharp = true;                      // --hud-filter sharp (default) | game / J: crisp magnified font edges
    // SmallFont's sharp alpha threshold (B3_SMALLFONT_LEVEL); menu-font: 0.3 -> 0.2 (strokes 1.4 -> 1.6 texels) and a
    // floor in output pixels (view.cpp)
    float small_font_level = 0.2f;
    static constexpr float kSmallFontMinStrokePx = 3.5f;
    // the button prompts' device (prompts.h; set per frame by the live window from NativePad and SETTINGS > BUTTON
    // PROMPTS) and the key caps it shows
    PromptDevice prompt_device = PromptDevice::kPlayStation;
    PromptKeys prompt_keys{};
    PromptAtlas prompt_atlas;
    b3gfx::TextureId prompt_tex = b3gfx::kNone;
    PromptDevice hud_built_prompt = PromptDevice::kPlayStation;
    PromptKeys hud_built_prompt_keys{};
    // the game's fonts (the live window sets them per frame from the newest tick), for the title's "Press START button
    // to continue": its START drawn as the device's Start button (prompts.h title_start_swap)
    std::shared_ptr<const HostFonts> hud_fonts, hud_built_fonts;
    std::map<std::uint64_t, b3gfx::TextureId> hud_textures;   // by HudTexture key (uploaded on first use)
    // the car pages' thumbnails in the player's paint (drawn from the cars: render_car_picture), by (HudTexture key,
    // the paint's signature)
    struct PictureJob {
        int ids[2] = {0, 0};          // Device::picture_begin's, 0: taken (or none)
        std::vector<std::uint8_t> px[2];
        bool failed = false;
        int w = 0, h = 0, file = -1;
        std::uint64_t begun_tick = 0; // hud_tick when begun (thumb_job_expired: given up)
        bool on() const { return ids[0] != 0 || ids[1] != 0; }
    };
    struct ThumbSlot {   // one texture per thumbnail, refilled
        std::uint64_t sig = 0;        // the paint its picture has (0: none yet)
        b3gfx::TextureId id = b3gfx::kNone;
        std::uint64_t drawn_tick = 0; // when its last picture was begun (hud_tick)
        PictureJob job;               // the picture on its way, for job_sig
        std::uint64_t job_sig = 0;
        std::uint64_t failed_sig = 0; // a picture for this paint was given up
    };
    // a thumbnail's car (cars index) by its name, and each car's framing fitted to the game's picture
    std::map<std::string, int> thumb_file_of;
    struct ThumbFit { bool done = false; float s = 1.0f, ox = 0.0f, oy = 0.0f; PictureJob job; };
    static constexpr std::uint64_t kThumbRefreshTicks = 3;   // a stale thumbnail's picture at most every 0.1 s
    std::uint64_t hud_tick = 0;      // the frame's tick (Frame::tick; set before hud_list)
    bool thumb_wait = false;         // every thumbnail drawn and waited for in its build (deterministic shots: all but
                                     // the live window, !async_paint)
    int thumb_budget = 0;            // pictures still to begin in this build (1 a build; thumb_wait: no limit)
    bool thumb_busy = false;         // a thumbnail waits for its picture: the HUD built again next frame
    std::set<int> thumb_files_used;  // the cars this build's thumbnails are drawn from
    std::vector<PictureJob> thumb_orphans;   // jobs of thumbnails no longer drawn, taken when done
    // car models loaded only for thumbnails (car_model called from car_picture_begin, never for the scene): given back
    // once no thumbnail of theirs is drawn or on its way
    std::set<std::tuple<int, int, int>> thumb_only_models;
    bool thumb_model_ = false;
    double thumb_build_ms = 0;       // paint3 diagnostics (B3_THUMB_LOG)
    std::map<int, ThumbFit> thumb_fit;
    std::map<std::uint64_t, ThumbSlot> hud_thumb_textures;
    std::vector<b3gfx::TextureId> hud_thumb_free;   // slots of thumbnails no longer drawn
    std::uint64_t hud_built_thumb = 0;
    // Accessibility (a11y.h; PC SETTINGS > GAME > ACCESSIBILITY): HUD COLOUR FILTER (0 off, 1 deuteranopia, 2
    // protanopia, 3 tritanopia) remaps the 2D's colours
    int hud_colour_filter = 0;
    bool reduce_flashes = false;
    std::map<std::pair<std::uint64_t, int>, b3gfx::TextureId> hud_textures_filtered;   // (HudTexture key, filter)
    std::map<std::uint64_t, float> hud_texture_light;   // a HUD texture's mean colour (the brightest channel, 0..1)
    b3gfx::TextureId prompt_tex_filtered = b3gfx::kNone;
    int prompt_tex_filter = 0;   // the filter prompt_tex_filtered was made with (0: none yet / atlas rebuilt)
    int hud_built_filter = 0;
    bool hud_built_flashes = false;
    // HUD SIZE (0 100 % .. 3 150 %, a11y.h hud_size_scale): the race HUD's components scaled about their EHUDAlign
    // anchors (hud_list, not the front end); 0: nothing of it runs
    int hud_size = 0, hud_built_size = 0;
    // hudmods.h: RPM METER and BOOST BAR SHAKE, made on a copy of the frame before it is laid out (both off: nothing of
    // it runs)
    HudModOptions hud_mod_options;
    HudMods hud_mods;
    // PC SETTINGS > CAR SERIES ON L1 / R1, input_keys.h ShoulderSeries: the device's L1 / R1 glyphs beside the car
    // select's series arrows (prompts.h series_glyphs; drawn only); off: nothing of it runs
    bool series_glyphs = false, hud_built_series = false;
    std::uint64_t series_glyph_frames = 0;   // frames drawn with them (the log)
    std::uint64_t flash_cuts = 0;   // draws capped so far (the log)
    std::uint64_t static_stills = 0;   // TV static frames drawn still (the log)
    a11y::FlashDraw hud_flash_draw(const HudFrame& hud, const HudDraw& d, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                                   std::string* name = nullptr);
    b3gfx::BufferId hud_vb = b3gfx::kNone, hud_ib = b3gfx::kNone;
    std::shared_ptr<const HudFrame> hud_built;  // the frame the cached items below were built from
    float hud_aspect = 0;
    bool hud_built_wide = false, hud_built_sharp = false, hud_built_frontend = false;
    int hud_built_fe_layout = -1;
    bool hud_built_movie_fill = false;
    int hud_built_h = 0, hud_built_w = 0;
    std::vector<b3gfx::DrawItem> hud_items;
    // hud_list's vertex / index scratch, kept from rebuild to rebuild (cleared, capacity kept: no allocation per tick);
    // the uploaded contents are the same as from fresh vectors
    std::vector<b3gfx::Vertex> hud_vs;
    std::vector<std::uint32_t> hud_is;
    // hud_list appends a run of consecutive items that differ only in their index ranges, and whose ranges follow each
    // other in the shared buffers
    bool hud_merge = true;
    // a run of hud_items (k and k + 1 consecutive) drawn as one (hud_merge's rule; exposed for tests)
    static bool hud_mergeable(const b3gfx::DrawItem& a, const b3gfx::DrawItem& b);
    // a host UI layer (hud.h HostUi: the PC settings page) over the 2D, in the 640 x 448 picture's 4:3 box centred in
    // the output (as the front end's layout)
    bool show_host_ui = true;
    // the HUD textures a "hudtex:<raster hex>" host-UI path names (the PC SETTINGS page's font quads); null: none
    const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>* host_ui_hud_textures = nullptr;
    // `slot` 1 is a second build of its own (its own buffers), for a layer drawn in the same frame as another (DRIVER
    // LABELS over the race with the race's other host-UI layers)
    void host_ui_list(b3gfx::Device& dev, const std::shared_ptr<const HostUi>& ui, float aspect, std::vector<b3gfx::DrawItem>& out,
                      int out_h, int out_w, int slot = 0);
    std::map<std::string, b3gfx::TextureId> host_ui_tex;   // by path ("" white); kNone: unreadable
    b3gfx::TextureId host_img_tex = b3gfx::kNone;   // the host's picture ("img:" path; one slot, refilled on a change)
    std::string host_img_name;                      // the "img:" path it holds
    struct HostUiBuild {   // a host-UI layer's build: its buffers and what it was built from
        b3gfx::BufferId vb = b3gfx::kNone, ib = b3gfx::kNone;
        std::shared_ptr<const HostUi> built;
        float aspect = 0;
        int h = 0, w = 0, filter = 0;
        std::vector<b3gfx::DrawItem> items;
    };
    HostUiBuild host_build[4];
    // fe2: the World Tour globe (HudFrame::globes) among the 2D draws; off with --no-globe
    bool show_globe = true;
    void globe_items(const HudGlobe& g, const std::function<b3gfx::TextureId(std::uint64_t)>& tex, float fw, float fh, int out_w,
                     int out_h, int width, int height, std::vector<b3gfx::Vertex>& vs, std::vector<std::uint32_t>& is,
                     std::vector<b3gfx::DrawItem>& items) const;
    // markers projected per displayed frame (--hud-markers frame, default | tick: as captured; key K)
    bool hud_reproject = true;
    // the frame's Frame::orbit_away (set by draw_list / split_frame / frontend_frame): a marker hud_list places where
    // the game projected it
    float orbit_away[2] = {0.0f, 0.0f};
    // trackrays.h: the route's walls for the orbit camera, built on a worker as the track loads; null before a track
    // (waits for the build the first time)
    const TrackRays* track_rays() const { return rays_job.get(); }
    std::shared_ptr<const TrackRays> track_rays_shared() const { return rays_job.shared(); }
    mutable TrackRaysJob rays_job;   // (declared after `hi`: its worker reads it; reset in clear and destroyed first)
    std::vector<int> hud_item_marker;           // per hud_items entry: its HudFrame::markers index, -1 none
    std::vector<int> hud_item_draw;             // per hud_items entry: its HudFrame::draws index, -1 none
    std::vector<std::array<float, 16>> hud_item_model;   // per entry: its 2D -> clip matrix as built
    std::vector<std::uint32_t> hud_item_count;  // per entry: its index count as built
    struct MarkerPlace { bool shown = true; float dx = 0, dy = 0, r = 1; float x = 0, y = 0; };
    std::vector<MarkerPlace> hud_marker_place;  // of the last hud_list call (per HudFrame::markers entry)
    // the last draw_list's frame was mirrored, so hud_list / split_hud place the world-anchored markers at their
    // mirrored points (each about its view's middle; the marker itself is not reversed)
    bool hud_mirror = false;
    // menu mouse, menumouse.h: the last hud_list build's draws as drawn, per draw (HudFrame::draws) its pieces (a
    // quad's 6 vertices, else a triangle's 3) in output fractions (0..1, y down) after the wide layout
    std::vector<std::vector<ScreenBox>> hud_draw_pieces;
    std::shared_ptr<const HudFrame> hud_pieces_frame;

    // fe2 (docs/native-renderer.md): the showroom behind the front end's car.
    struct Showroom {
        std::string route;                      // "" none; `tried` the fingerprint looked up (found or not)
        std::uint32_t size = 0;
        int units = 0;
        bool tried = false;
        b3view::Scene hi, sky;                  // the backdrops; ENVIRO.DAT's sky, sun, fog, specular
        std::vector<int> range[3];              // RenderAllBackdrops' three ranges: hi item indices, table order
        b3view::CarGlobals globals;             // texture slots 1-4 and the car env map from the showroom's ENVIRO.DAT
        b3view::Sun sun;
        Effects fx;                             // GLOBAL.TXD's blobbyshadow for RenderFrontEndShadow
        // the car's environment map with the showroom in it (bake_room_env): the game renders the sky and all three
        // backdrop ranges into its env-map cameras around the car (RenderFrontEnd, BuildCustomCameraData(idx))
        b3gfx::TextureId env = b3gfx::kNone;
        float env_centre[3] = {1e30f, 1e30f, 1e30f};
        // B3NATIVE_ROOM_BAKE_CACHE=1, default 0: the baked maps kept by their centre (at most 32, the oldest dropped)
        std::vector<std::pair<std::array<float, 3>, std::vector<std::uint8_t>>> env_kept;
        std::uint64_t env_bakes = 0, env_hits = 0;
    };
    Showroom room;
    bool show_room = true;                      // --no-showroom: the car on black, as menu1 drew it
    bool room_reflection = true;                // --no-reflection: RenderFrontEnd's first Draw
    bool room_shadow = true;                    // --no-fe-shadow: RenderFrontEndShadow 0x303750 left out
    // The showroom for a static-track fingerprint (loaded on first use, kept while the fingerprint stays); null if
    // none.
    Showroom* showroom(b3gfx::Device& dev, std::uint32_t size, int units);
    // B3NATIVE_ROOM_AHEAD=1 (default 0; live.cpp calls room_prefetch on front-end frames) -- the showroom's CPU half
    struct RoomCpu {
        std::uint32_t size = 0;
        int units = 0;
        std::string route, why;      // the route found ("" none) / why the decode failed
        b3asset::Model model;        // read_track's backdrops (to.streamed / instances / props off)
        std::uint8_t hdr[0x20] = {};   // STATIC.DAT [0, 0x20): the backdrop ranges' bytes
        bool ok = false;
        double ms_find = 0, ms_read = 0, ms_decode = 0, ms_tex = 0;
        // the model's textures' CPU half (Device::prepare_texture, as fastroute's workers make the route's), used once
        // by build_scene (create_prepared: the same textures as create_texture)
        std::vector<b3view::ReadyTexture> ready;
        // the rest of showroom()'s file reads and decodes, made on the worker too: ENVIRO.DAT (read_route_enviro),
        // GLOBAL.TXD (its bytes; decode_car_globals' four slots and their textures' CPU half)
        bool env_ok = false, globals_read = false, flare_read = false;
        b3asset::Enviro enviro;
        std::vector<std::uint8_t> global_txd;
        b3asset::DecodedRaster slots[5];
        int slots_n = -1;
        std::string slots_why;
        b3gfx::Device::PreparedTex slot_ready[5];
        bool slot_ready_ok = false;
        b3view::Sun::Flare flare;
        double ms_more = 0;
    };
    bool room_keep = false;      // live.cpp: B3NATIVE_ROOM_AHEAD (off: showroom() keeps no CPU half)
    void room_prefetch(const b3gfx::Device* dev, std::uint32_t size, int units);
    // Line "[b3live] PLAY-3 garage ahead: ...".
    void garage_prefetch(b3gfx::Device& dev, int file);
    struct GarageJob {
        int file = -1;
        std::future<std::shared_ptr<std::pair<std::vector<std::uint8_t>, fastroute::CarReady>>> fut;
    };
    std::vector<GarageJob> garage_jobs_;
    std::set<int> garage_seen_;      // files asked for already (kept: one job a file)
    int garage_last_ = -1;
    std::uint64_t garage_made_ = 0, garage_failed_ = 0;
    void room_prefetch_drop();   // (a race route's load: the memory back; a job still running is dropped when done)
private:
    std::shared_ptr<RoomCpu> room_cpu_;                       // the done prefetch (or a showroom()'s own, kept)
    std::future<std::shared_ptr<RoomCpu>> room_job_;          // the running one
    std::uint32_t room_job_size_ = 0;
    int room_job_units_ = 0;
    bool room_job_drop_ = false;
    std::uint64_t room_loads_ = 0;
    static std::shared_ptr<RoomCpu> room_cpu_make(const std::string& game, std::uint32_t size, int units, const b3gfx::Device* dev);
public:
    bool room_env = true;                       // --no-room-env: the car reflects the ENVIRO.DAT sky alone
    // The showroom's env map seen from `centre` (CB3GraphicsManager::BuildCustomCameraData's lEnvMapCentre: the car's
    // box middle in world space [L draft 0x223130]) in the env pass's dome mapping (car.frag env_sky)
    void bake_room_env(b3gfx::Device& dev, Showroom& sr, const float centre[3]);
    // RenderVehicle's draws for `vehicles` (the race path's car loop): LOD from `cam`, lit with `globals`; traffic
    // without full SH take the nearest of `lights`.
    void vehicle_draws(b3gfx::Device& dev, const Camera& cam, const std::vector<Vehicle>& vehicles, const std::vector<Vehicle>& lights,
                       const std::vector<ModelHead>& heads, bool game_cull, const float eye[3], const b3view::CarGlobals& globals,
                       std::vector<b3gfx::DrawItem>& out, bool hide_own = false, float tail = -1.0f, float crash_far = 0.0f);
    // (`tail` >= 0, night or rain, the rear lamps glow at that level up to full with each car's brake level)
    std::vector<float> vehicle_fades;   // traffic-popin: the frame's traffic_fade per vehicle (the shadows')
    b3view::CarParamsPool car_pool;     // vehicle_draws' / ghost_draws' CarParams, reused frame to frame
    float frame_now = 0;   // traffic-popin: the displayed frame's world clock
    // ghost.h; PC SETTINGS > GAME > MODES > GHOST: the Time Attack ghost, drawn after the cars while `ghost` is set and
    // the frame is a Time Attack lap (Frame::time_attack, lap_index >= 0)
    int ghost_mode = 0;
    const ghost::Lap* ghost = nullptr;
    int ghost_file = -1;
    void ghost_draws(b3gfx::Device& dev, const Frame& f, const float eye[3], std::vector<b3gfx::DrawItem>& out);

    // Releases every GPU resource and forgets the route and the car scenes.
    void clear(b3gfx::Device& dev);
    bool load_track(b3gfx::Device& dev, const std::string& route_dir, std::string* why);   // prepare_track + load_prepared
    // load_track in two halves, so that the files and the decode can run on a worker (LiveScene::preload) while the
    // render thread goes on drawing.
    static TrackPrep prepare_track(const std::string& route_dir, const std::string& game, fastroute::Load* fast = nullptr);
    bool load_prepared(b3gfx::Device& dev, TrackPrep&& p, std::string* why);
    // B3NATIVE_LOAD_PHASES, live.cpp: load_prepared in its phases, one a pass, the loading screen drawn between
    bool load_prepared_begin(b3gfx::Device& dev, TrackPrep&& p, std::string* why);
    int load_prepared_step(b3gfx::Device& dev, std::string* why);
    int load_prepared_phase(b3gfx::Device& dev, std::string* why);   // (load_prepared_step's body: the phase lp_phase_)
    struct LpJob;                     // (view.cpp) the decode and the phases' shared state
    std::shared_ptr<LpJob> lp_job_;   // null: no phases pending
    int lp_phase_ = 0;
    double lp_phase_max_ms = 0;       // the longest phase (ms) and its number
    int lp_phase_max = -1;
    // B3NATIVE_LOAD_TEXQ=<1|2>, default 0: with the phased GPU half (live.cpp sets lp_sliced), phase 1's route textures
    // that the decode's workers left
    bool lp_sliced = false;                       // live.cpp: this load runs one phase a pass
    std::shared_ptr<fastroute::Load> lp_fast;    // LOAD-PAUSE mode 2's workers (null: this thread)
    bool lp_again_ = false;                       // load_prepared_phase: run the same phase again on the next step
    int lp_texq_made = 0, lp_texq_workers = 0, lp_texq_here = 0, lp_texq_passes = 0;   // LOAD-PAUSE's counts (last load)
    double lp_texq_ms_here = 0, lp_texq_wall = 0, lp_texq_longest = 0;                // (ms)
    double lp_texq_peak_mb = 0; int lp_texq_peak_waiting = 0;   // PERF-LOAD: the workers' results held at most (MB, count)
    bool texq_step(b3gfx::Device& dev, LpJob& J);  // (view.cpp) one slice; true: every texture made
    static int load_texq_mode();                   // B3NATIVE_LOAD_TEXQ (0: off)
    // B3NATIVE_LOAD_SPLIT=1, default 0; meant with LOAD_TEXQ 2: with the phased GPU half (lp_sliced) each phase's big
    // pieces a pass of their own, the loading screen drawn between.
    static int load_split_mode();                   // B3NATIVE_LOAD_SPLIT (0: off)
    static double load_split_ms();                  // B3NATIVE_LOAD_SPLIT_MS (default 12)
    bool lp_split_on() const { return lp_sliced && load_split_mode() > 0; }
    const char* lp_step_name_ = nullptr;            // the piece the phase just ran (LOAD-SPLIT's steps line)
    struct LpStepStat { int phase = 0; const char* name = ""; double max_ms = 0, sum_ms = 0; int n = 0; };
    std::vector<LpStepStat> lp_step_stats;          // per piece (last load), in first-run order
    bool track_boxes_step(LpJob& J, double budget_ms);   // (view.cpp) build_track_boxes a slice a pass; true: done
    // B3NATIVE_LOAD_CARQ: the sliced car set's CPU halves on the route load's workers (kept here until its end)
    std::shared_ptr<fastroute::Load> car_set_fast;
    std::set<int> car_set_files_wait;   // the files whose jobs are queued and not taken yet
    double car_set_wait_ms = 0;         // the passes' time spent with the next model's job not done (ms of wall)
    std::uint64_t car_set_wait_passes = 0;
    std::chrono::steady_clock::time_point car_set_last{};   // the last slice's end
    // B3NATIVE_CARSET_HOLD, live.cpp sets it per pass: this pass's budget for waiting on a model's file job (LOAD-1's
    // halves) inside the slice instead of ending the pass.
    double car_set_hold_wait_ms = 0;
    double car_set_hold_waited_ms = 0;   // (H1's line: the waits' wall time)
    // B3NATIVE_CARSET_TAIL_HOLD=1: a queued model with no worker half (fastroute2's heap bound refused it, or
    // CARSET-GAME added it after the queue's jobs) is not made whole on this thread
    struct CarTailJob {
        std::atomic<bool> done{false};
        bool ok = false;
        std::tuple<int, int, int> key{-1, -1, -1};   // (file, paint variant, block)
        int kind = 0;                                // 1 atlas over a base, 2 the whole model
        fastroute::CarReady cr;
        double ms = 0;                               // the job's own time (wall, on the worker)
        std::chrono::steady_clock::time_point t0{};  // launched
    };
    std::vector<std::shared_ptr<CarTailJob>> car_tail_jobs_;   // in flight / not taken, launch order
    struct CarTailStats {
        std::uint64_t jobs = 0, ahead = 0, atlases = 0, models = 0, failed = 0, dropped = 0, wait_passes = 0;
        double job_ms = 0, job_max_ms = 0, wall_max_ms = 0;
    } car_tail_st_;
    static bool car_tail_on();
    int car_tail_kind(int file, int paint_variant, int block);   // 0: car_model needs no half here (one ready / none made)
    bool car_tail_wait(std::size_t k);                          // car_set_step, before car_model of car_queue[k]
    void car_tail_launch(int file, int paint_variant, int block, int kind);
    void car_tail_ahead(std::size_t k, int head_file, int head_block, int head_kind);   // the next model's job (one ahead)
    void fast_car_queue_async(fastroute::Load& L);
    // (fast_car_queue_async's one file: its job on L's workers, the file in car_set_files_wait until car_set_step takes
    // it)
    void fast_car_file_async(fastroute::Load& L, int file, std::vector<std::pair<int, int>> entries);
    // B3NATIVE_CAR_ASYNC=1, default 0: a car model made in the race (prefetch_load after the car set: CARSET-GAME's
    // "race model load", 50-180 ms each on the render thread, the 9-11 VBlank flips of first races) gets its CPU half
    std::shared_ptr<fastroute::Load> car_async_;
    std::set<int> car_async_wait_;                          // files whose jobs are queued and not taken yet
    std::set<std::tuple<int, int, int>> car_async_sent_;    // (file, paint, lod) handed to a job already
    struct CarAsyncStats {
        std::uint64_t jobs = 0, halves = 0, dropped = 0, made_ready = 0, made_full = 0, held_back = 0, passes = 0;
        std::uint64_t dropped_sent = 0, drawn_ready = 0, bases = 0;   // CARSET-GAME's dropped models (car_async_step 0.)
        double gpu_ms = 0, gpu_max_ms = 0, full_ms = 0, full_max_ms = 0;
    } car_async_st_;
    bool car_async_step(b3gfx::Device& dev);   // prefetch_load's race path (false: not engaged: the old path)
    void car_async_submit(int file, std::vector<std::pair<int, int>> entries);   // one file's job on the worker
    std::vector<std::tuple<int, int, int>> csg_dropped_keys_;   // (file, paint, lod) CARSET-GAME dropped at this load
    bool car_async_off_ = false;               // (car_set_load's own prefetch_load: the load's way)
    void car_async_line(const char* why);
    // B3NATIVE_CARSET_GAME=1, default 0; b3live/traffic_hint.h: the traffic files the game opened in this route's load
    // (its own traffic set, any route, the first race too) queued in the car set
    std::size_t csg_base_kept = 0;
    bool csg_brings_geometry(int file, int block) const;
    void car_set_game(b3gfx::Device& dev, bool async);
    std::uint64_t csg_gen = 0;
    std::size_t csg_seen = 0;
    std::vector<std::string> csg_names;                    // the route's files the game opened (the line)
    std::set<std::tuple<int, int, int>> csg_keys;          // (file, paint, lod) queued by car_set_game
    std::size_t csg_queued = 0, csg_new = 0, csg_dropped = 0, csg_unknown = 0;
    double csg_free_low_mb = -1;                           // the lowest user free seen at a load of these (MB)
    std::chrono::steady_clock::time_point csg_hold_t0{};   // the hold's start (queue empty, the game still loading)
    bool csg_holding = false;
    double csg_hold_ms = 0;
    // the race's model loads (prefetch_load: a vehicle's model made in the race, after the car set), logged (the first
    // 40 of a route: "[b3live] CARSET-GAME race model load ...") and counted
    std::uint64_t race_model_loads = 0;
    int car_file(const ModelHead& head);
    b3view::CarModel* car_model(b3gfx::Device& dev, int file, int paint, int lod);
    b3view::CarModel* car_model_load(b3gfx::Device& dev, int file, int paint, int lod);   // car_model's body
    bool car_models_has(int file, int paint, int lod);   // loaded already (false: car_model would load it)
    // The paint a vehicle's model is drawn in (vehicle_draws; vpreload the same): the game's v.paint, or a local
    // player's own paint (a custom colour over the reference paint's texture, another model in the cache)
    struct DrawPaint { const CarPaint* own = nullptr; const PaintMap* pm = nullptr; int paint = 0; };
    DrawPaint draw_paint(b3gfx::Device& dev, int file, const Vehicle& v);
    int hd_prefetched = 0;        // the vehicle files preload_vehicles had the HD pack convert ahead (0: none)
    double hd_prefetch_ms = 0;    // ... and the time it took
    bool hd_prefetch_cut = false; // ... stopped by the wait's end or the budget (the rest converts at first draw)
    b3port::ProcessMemory hd_prefetch_mem[2];   // ... the process's memory before and after it
    // fastforward.h: the models of `vehicles` (each in its drawn paint, LOD blocks 0-4) loaded now (the scene wait),
    // within `budget_ms` and while `go()`; nothing without vehicles (a load out of a race)
    int preload_vehicles(b3gfx::Device& dev, const std::vector<Vehicle>& vehicles, const std::vector<ModelHead>& heads,
                         double budget_ms, const std::function<bool()>& go, std::string& stop);
    void paint_car_items(std::vector<b3gfx::DrawItem>& out, std::size_t first, const b3view::CarModel& cm, const PaintMap& pm,
                         const CarPaint& own, int game_paint) const;   // the player's paint on a car's draws
    int thumb_file(const std::string& name);                         // a thumbnail's car file (cars index), -1 none
    // the thumbnails' view: yaw, pitch, vertical field of view (degrees; B3_THUMB_YAW / _PITCH / _FOV)
    float thumb_angles[3] = {[] { const char* e = std::getenv("B3_THUMB_YAW"); return float(e && *e ? std::atof(e) : -44.0); }(),
                             [] { const char* e = std::getenv("B3_THUMB_PITCH"); return float(e && *e ? std::atof(e) : 18.0); }(),
                             [] { const char* e = std::getenv("B3_THUMB_FOV"); return float(e && *e ? std::atof(e) : 30.0); }()};
    bool car_picture_begin(b3gfx::Device& dev, int file, int paint, const CarPaint* own, float s, float ox, float oy, int w, int h, PictureJob& job);
    int car_picture_take(b3gfx::Device& dev, PictureJob& job, bool wait, std::vector<std::uint8_t>& rgba);
    void thumb_search(b3gfx::Device& dev, const HudTexture& t, int file);
    void thumb_models_release(b3gfx::Device& dev);
    b3gfx::TextureId thumb_texture(b3gfx::Device& dev, const HudTexture& t, int file, int palette, const CarPaint* own, std::uint64_t key,
                                   std::uint64_t sig, std::vector<std::uint64_t>& used);   // view.cpp
    b3gfx::TextureId game_texture(b3gfx::Device& dev, std::uint64_t key, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures);
    // the tick's carousel slots whose model is not their picture's (set before hud_list; Frame::carousel)
    std::shared_ptr<const HostCarousel> hud_carousel, hud_built_carousel;
    // one car file's picture as the car pages' thumbnails show a car (a 3/4 front view from above, on nothing: RGBA
    // with coverage), in game paint `paint` and, with `own`, the player's paint layers
    bool render_car_picture(b3gfx::Device& dev, int file, int paint, const CarPaint* own, float s, float ox, float oy, int w, int h,
                            std::vector<std::uint8_t>& rgba);
    // `eye`: the render camera (car lighting view direction, env pass); LOD and panel order use the game's camera.
    void draw_list(b3gfx::Device& dev, const Frame& f, const std::vector<ModelHead>& heads, bool game_cull,
                   const float eye[3], std::vector<b3gfx::DrawItem>& out);
    // CB3GameData::Draw's crash ramps and pickups for the frame, appended to `out`.
    void crash_draws(const Frame& f, std::vector<b3gfx::DrawItem>& out) const;
    // The animated materials' state for the frame, one per hi.model.track_anims entry: the captured state when the
    // capture holds it, else CB3StaticTrack::Update replayed from the race start on the clock (b3asset::track_anim_at).
    std::vector<b3asset::TrackAnimState> anim_states(const Frame& f, bool* captured = nullptr) const;
    void anim_states(const Frame& f, std::vector<b3asset::TrackAnimState>& out, bool* captured) const;   // into `out`
    std::vector<b3asset::TrackAnimState> anim_scratch;   // draw_list's, kept (no allocation per frame)
    // Per-frame parameters of the car model (the env map's sun).
    void car_frame(b3gfx::FrameParams& fp) const;
    // The post passes of the frame: the sun corona and lens flare into fp.sun_* (for fp.eye / fp.view_proj, set first)
    // and the boost radial blur into fp.blur.
    void post_frame(const Frame& f, float display_aspect, b3gfx::FrameParams& fp) const;
    // the frame's headlight spots (FrameParams::Night::lamp: the players' cars first, then the nearest within 150 m
    // whose beam reaches the view, at most night.lights) and the tunnel signal
    void night_lamps(const Frame& f, b3gfx::FrameParams& fp) const;
    void night_tunnel_frame(const Frame& f, b3gfx::FrameParams& fp) const;
    // the tunnels' light fixtures. At load, the hi / lo items whose texture name is on the route's region list
    // (night_fixture_names) get DrawItem::night_emissive (read only at night).
    void night_fixtures_load();
    void night_texlog(const std::vector<b3gfx::DrawItem>& out, std::size_t first) const;
    struct NightTex { std::string name; float lum = 0, sat = 0, bright = 0; };
    std::map<b3gfx::TextureId, NightTex> night_texinfo;
    mutable std::set<std::string> night_texlogged;
    // the tunnel test's second signal (night_cover): the route's opaque unit triangles (hi) in a grid of 8 m cells over
    // x / z, built at the route's load when night is on (else on the first night frame)
    struct NightStreet { float pos[3], colour[3], height, extent = 0, base[2] = {0, 0}; bool arm = false; std::uint8_t kind = 0; };
    // the pool's size for a lamp this high (m): the shape's d0 and fade x height / the reference height
    // (street_shape[6]), kept within 0.75..2
    float night_street_scale(float height) const { return std::clamp(height / std::max(night.street_shape[6], 1.0f), 0.75f, 2.0f); }
    // (loaded at the route's load only when the race is at night or $B3_NIGHT is set, else on the first night frame: no
    // load time by day)
    mutable std::vector<NightStreet> night_streets;
    mutable bool night_streets_loaded = false;
    void night_street_load() const;
    void night_lamps_build(bool fittings_only, std::vector<NightStreet>& out) const;
    // TUNNEL LIGHTS: GRAPHICS > LIGHTING (pcsettings; $B3_TUNNEL_LIGHTS wins): 1 the fittings glow by day too (Glow), 2
    // as the Xbox draws them (Xbox; xboxglow: the fittings' alpha glow masks, self-lit).
    int tunnel_lights = [] { const char* e = std::getenv("B3_TUNNEL_LIGHTS"); return e && *e ? tunnel_lights_env(e) : 0; }();
    // the fittings for the day halos: built on a worker at the route's load when the route has any (whatever the
    // setting: it reaches the view after the load)
    mutable std::vector<NightStreet> day_fittings;
    mutable std::future<std::vector<NightStreet>> day_fittings_job;
    bool day_route = false;
    void day_fittings_reset();
    // the route's textures with a glow mask, by the drawn texture (two textures of one name on a route are told apart:
    // the GPU texture the draw samples)
    mutable std::map<b3gfx::TextureId, bool> glow_masks;
    void night_street_frame(const Frame& f, b3gfx::FrameParams& fp) const;
    void night_lamp_coronas(const Camera& cam, std::vector<CoronaQuad>& quads, bool day = false) const;   // the lamps' coronas
    // the front-lit billboards' floodlights (the '+' boards of the region's fixture table): per board plane 1-4
    // fixtures along its bottom edge, 1 m out on each side (the camera's side lights it), aimed at the board's middle
    struct NightBoard { float pos[3], axis[3], normal[3], size; };
    mutable std::vector<NightBoard> night_boards;
    void night_board_load() const;
    void night_board_frame(const Frame& f, b3gfx::FrameParams& fp) const;
    static std::array<std::uint8_t, 3> night_window_grid(const b3asset::Texture& tx);   // mean, columns, rows
    struct NightGlow { float pos[3], colour[3], half; };
    mutable std::vector<NightGlow> night_glows;
    void night_glow_load() const;
    struct NightCover {
        bool built = false;
        std::vector<float> tri;                                      // 9 floats per triangle
        std::vector<std::uint64_t> keys;                             // occupied cells, sorted
        std::vector<std::uint32_t> first;                            // keys.size() + 1 offsets into `ids`
        std::vector<std::uint32_t> ids;                              // triangle indices per cell
    };
    mutable NightCover night_cover_grid;
    void night_cover_build() const;
    float night_cover(const float pos[3], float* wide = nullptr) const;   // wide: the 60-degree ring's share (nightfix)
    void blur_frame(const Frame& f, b3gfx::FrameParams& fp) const;   // the zoom blur part of post_frame
    void bloom_frame(const Frame& f, b3gfx::FrameParams& fp) const;  // the bloom part of post_frame
    // The HUD frame's draws as 2D-stage items (b3gfx DrawItem::overlay) for an output of `aspect` = width / height
    bool hud_split_pass_ = false;   // hud_list runs for the split-screen own layout (prompts keep their quads)
    void hud_list(b3gfx::Device& dev, const std::shared_ptr<const HudFrame>& hud, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                  float aspect, std::vector<b3gfx::DrawItem>& out, int out_h, int out_w, const HudProjection* proj = nullptr,
                  bool frontend = false);
    // a 2-player split-screen frame (Frame::split) for Device::draw_views: player 1's view (cam) in the top half,
    // player 2's in the bottom half
    void split_frame(b3gfx::Device& dev, const Frame& f, const std::vector<ModelHead>& heads,
                     const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& hud_textures, bool game_cull, bool fog,
                     bool spec, int out_w, int out_h, float view_aspect, float hud_aspect,
                     std::vector<b3gfx::Device::ViewPass>& views, b3gfx::FrameParams& ofp, std::vector<b3gfx::DrawItem>& overlay);
    // (view_aspect: each view's width / height as rendered, 0 = the game camera's own (offline 640 x 448 shots);
    // hud_aspect: the output's width / height as displayed, as hud_list takes it) splitlayout1
    int split_layout = 0;
    // `items` (hud_list's items of a split frame's 2D, laid out at 4:3 over the whole output) moved into their views:
    // each draw by its anchor (split_hud_affine), markers projected through their view's camera
    void split_hud(const HudFrame& hud, const Frame& f, const std::vector<b3gfx::Device::ViewPass>& views, const float half_w[2],
                   int out_w, int out_h, std::vector<b3gfx::DrawItem>& items) const;
    // the tunnel signal's smoothing (per view: split screen swaps it with player 2's)
    struct NightTunnel { float enclosed = 0; float now = 0; bool valid = false; };
    mutable NightTunnel night_tunnel;
    struct View2State { Effects effects; Coronas coronas; double bloom_last = -1; EffectStats fx_stats; CoronaArrays corona_arrays; CoronaStats corona_stats; NightTunnel night_tunnel; Rain rain; QuadLayer wet; Spray spray; RainCover rain_cover; };
    View2State view2_state;
    void swap_view2() {
        std::swap(effects, view2_state.effects);
        std::swap(coronas, view2_state.coronas);
        std::swap(bloom_last, view2_state.bloom_last);
        std::swap(fx_stats, view2_state.fx_stats);
        std::swap(corona_arrays, view2_state.corona_arrays);
        std::swap(corona_stats, view2_state.corona_stats);
        std::swap(night_tunnel, view2_state.night_tunnel);
        std::swap(rain_layer, view2_state.rain);
        std::swap(wet_layer, view2_state.wet);
        std::swap(spray_layer, view2_state.spray);
        std::swap(rain_cover, view2_state.rain_cover);
    }
    // `frontend` (front-end frames, frontend_frame) lays the 2D out as the game's 4:3 picture centred, with no object
    // anchors
    void frontend_frame(b3gfx::Device& dev, const Frame& f, const std::vector<ModelHead>& heads,
                        const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, float aspect, int out_w, int out_h,
                        b3gfx::FrameParams& fp, std::vector<b3gfx::DrawItem>& out);
    // fe3: the side fill after the backdrop draw `d` (its item `base`), into the HUD's vertex / index lists FE-2: dev
    // null (the tick-prep worker)
    bool side_fill(b3gfx::Device* dev, const HudFrame& hud, const HudDraw& d, const float box[4], const b3gfx::DrawItem& base,
                   const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, float right, float ext,
                   std::vector<b3gfx::Vertex>& vs, std::vector<std::uint32_t>& is, std::vector<b3gfx::DrawItem>& items,
                   std::vector<int>& marker, std::vector<HudTexJob>* jobs);
    void side_fill_quads(const HudDraw& d, const float box[4], const b3gfx::DrawItem& base, b3gfx::TextureId tex, float right, float ext,
                         std::vector<b3gfx::Vertex>& vs, std::vector<std::uint32_t>& is, std::vector<b3gfx::DrawItem>& items,
                         std::vector<int>& marker);
    bool frontend_globals = false;              // car_globals loaded for front-end frames
    // front-end frames' 2D layout above 4:3: 2 panels (fe3, : per element class), 1 the centred 4:3 picture
    // (`--fe-layout 43`), 0 hud2's edge rules (`--fe-layout edges`)
    int fe_layout = 2;
    // every unit of the track at its high detail, not only the 17 the PS2 streams in (--track-units resident: the PS2's
    // set)
    bool whole_track = true;
    // the whole track's units with their bounds (built once per track: hi_unit / hi_inst items, world-space AABB),
    // culled against the game camera each frame natfps R4
    struct CullMemo { std::uint32_t gen = 0; std::int8_t r = 0; float slack = 0.0f, u = 0.0f; };
    struct UnitBox {
        float lo[3], hi[3]; std::vector<int> items; std::vector<float> ibox; int unit = -1; std::size_t n_static = 0;
        mutable CullMemo bmemo{};                // the box's own test
        mutable std::vector<CullMemo> imemo{};   // and its items' (ibox), sized on first use
    };
    std::vector<UnitBox> track_boxes;
    // gpu9 (B3_TRACK_LOD60; live.cpp sets it, default 2 in the 60 FPS present mode only, so the 30 FPS mode is exact)
    int lod60 = 0;
    float lod60_near = 0.0f, lod60_small = 4.0f;
    std::uint64_t lod60_units = 0, lod60_lo_units = 0, lod60_inst_cut = 0, lod60_tris_hi = 0, lod60_tris_lo = 0, lod60_calls = 0;
    // with lod60 on and the resident set (whole_track off: the 17 units the game holds, high or LOD, as the PS2 draws
    // them)
    bool res_cull_on = true;
    // B3_CAR_LOD60, live.cpp set_lod60: the race cars' and traffic's LOD switch distances (game_lod: 15 / 30 / 60 m,
    // traffic 20 / 80, times the viewport's scale) times car_lod60 in vehicle_draws
    float car_lod60 = 1.0f;
    // a "performance" picture for a steady 60 on the heavy tracks; drawn only, never game state; all default 0 / 1 =
    // off; live.cpp set_lod60 reads them; vita_settings.ini vita_detail 1 sets them on the Vita:
    //   B3_TRACK_LOD_FAR=<m>: a unit the game holds high whose box lies farther than this from the eye is drawn
    //   B3_TRACK_SMALL_HI=<px>: the small-instance cut (lod60_small's rule) also on the high units' props, at this size
    //   B3_PERF_TRAFFIC_FAR=<m>: traffic and wrecks farther than this from the eye not drawn
    //   B3_PERF_CARLOD=<x>: the car LOD distances x this (on top of car_lod60)
    float lod_far = 0.0f, small_hi = 0.0f, perf_traffic_far = 0.0f, perf_car_lod = 1.0f;
    mutable std::uint64_t perf_far_units_ = 0, perf_small_hi_cut_ = 0, perf_traffic_cut_ = 0, perf_carlod_low_ = 0, perf_lists_ = 0;   // (log counts)
    bool perf_lod_far(int u, const float eye[3], float crash_far = 0.0f) const;   // view.cpp: B3_TRACK_LOD_FAR's test for a high-held unit
    // with B3_PERF_CONE_DEG=<deg> (0 off: the distances above everywhere) what lies within that half-angle of the
    // view's forward axis (the frame's matrix w row) uses the "ahead" values
    //   B3_TRACK_LOD_FAR_AHEAD=<m> (0: never from LOD ahead), B3_PERF_TRAFFIC_FAR_AHEAD=<m> (0: the game's own 275 m),
    //   B3_PERF_SMALL_AHEAD=<px> (props ahead: this size instead; -1 the same as the sides), B3_PERF_CARLOD_AHEAD=<x>
    //   (cars ahead: this scale; 0 the same as the sides)
    float perf_cone_cos = 2.0f, lod_far_ahead = 0.0f, traffic_far_ahead = 0.0f, perf_small_ahead = -1.0f, perf_car_lod_ahead = 0.0f;
    // with B3_PERF_CORE_DEG=<deg> (0 off; inside the cone above) what lies within that narrower half-angle of the view
    // axis uses B3_TRACK_LOD_FAR_CORE=<m>
    float perf_core_cos = 2.0f, lod_far_core = -1.0f, traffic_far_core = -1.0f;
    mutable std::uint64_t perf_core_units_ = 0, perf_core_veh_ = 0;   // (log: units kept high / vehicles kept by the core values)
    // inside the cone nothing the game draws is removed
    bool perf_coronas_ahead = false;
    // cars loaded in late: headlights popped in close rather than further out; live.cpp reads them; drawn only, default
    // 0:
    //   B3_PERF_TRAFFIC_ONCOMING=1: a vehicle outside the cone facing the eye
    //   B3_CORONA_NOFADE=1: the vehicles' lights not dimmed by traffic_fade's 275 m band
    //   (trafficfade.cpp: B3_TRAFFIC_FADE_BAND=<m> the band, default 75; B3_TRAFFIC_APPEAR_S=<s> the appear fade, default 0.6)
    bool perf_traffic_oncoming = false, perf_coronas_traffic = false, corona_nofade = false;
    mutable std::uint64_t perf_oncoming_kept_ = 0, perf_corona_traffic_ = 0;
    // PERF-NEXT 2: Counted in the "PERF-NEXT traffic" line.
    //   B3_PERF_TRAFFIC_ONCOMING_FAR=<m> (2a): with B3_PERF_TRAFFIC_ONCOMING an oncoming side vehicle's body is drawn
    //   B3_PERF_TRAFFIC_SIDE_FAR=<m> (2b): moving traffic at the sides
    //   B3_PERF_PAYLOAD_FAR=<m> (2c): a moving traffic vehicle's payload objects
    //   B3_PERF_CARLOD_TRAFFIC=<x> (2d; 0 < x < 1): moving traffic at the sides takes this car LOD scale instead of
    //     B3_PERF_CARLOD (race cars, the player's and wrecks keep theirs; a car at its top LOD keeps it). Works alone.
    //   B3_PERF_CARLOD_TRAFFIC_AHEAD=<x> (RACE-FPS 2 fix 4; 0 < x < 1, default 0: off): moving traffic inside the cone takes
    //     this car LOD scale instead of B3_PERF_CARLOD_AHEAD (race cars, the player's and wrecks keep theirs; a car at its top
    //     LOD keeps it). Drawn only.
    float perf_oncoming_far = 0.0f, perf_side_far = 0.0f, perf_payload_far = 0.0f, perf_car_lod_traffic = 0.0f, perf_car_lod_traffic_ahead = 0.0f;
    mutable std::uint64_t perf_oncoming_capped_ = 0, perf_side_far_cut_ = 0, perf_payload_cut_ = 0, perf_payload_objs_cut_ = 0,
                          perf_carlod_traffic_low_ = 0, perf_carlod_traffic_ahead_low_ = 0;
    bool perf_next_traffic_on() const {
        return perf_oncoming_far > 0.0f || perf_side_far > 0.0f || perf_payload_far > 0.0f || perf_car_lod_traffic > 0.0f ||
               perf_car_lod_traffic_ahead > 0.0f;
    }
    mutable double perf_oncoming_m_ = 0.0;
    // B3NATIVE_CRASH_SIDE_FAR=<m>: while the frame's view car is crashed (Frame::blur.crashed, its +0x18EA: the crash
    // camera in a race; Crash Mode's crash too) and only with the PERF-AHEAD cone set
    float crash_side_far = 0.0f;
    mutable std::uint64_t perf_crash_veh_cut_ = 0, perf_crash_units_ = 0, perf_crash_frames_ = 0;
    float crash_far_for(bool crashed) const { return crash_side_far > 0.0f && crashed && perf_cone_cos <= 1.0f ? crash_side_far : 0.0f; }
    std::vector<float> light_fades_;   // corona_nofade's per-vehicle fades
    mutable std::vector<std::uint8_t> perf_prop_cut_;       // hi item -> cut by the size cut last time
    mutable std::map<int, std::uint8_t> perf_unit_game_;    // unit -> the game's kind last list (1 LOD, 2 high)
    mutable std::map<std::uint32_t, bool> perf_veh_far_;    // vehicle id -> beyond the game's radius / not listed last time
    mutable std::uint64_t perf_pop_track_game_ = 0, perf_pop_traffic_game_ = 0, perf_corona_cone_ = 0, perf_corona_frames_ = 0;
    mutable double perf_pop_traffic_game_m_ = 0.0;
    bool perf_pops_on() const { return lod_far > 0.0f || perf_traffic_far > 0.0f || small_hi > 0.0f || perf_cone_cos <= 1.0f; }
    void perf_unit_seen(int u, bool game_high, const float eye[3]) const;   // view.cpp: the game's own track pops
    void perf_prop_seen(const b3gfx::DrawItem& it, bool cut, const float c[3], const float eye[3]) const;   // view.cpp: prop pops
    void perf_fwd_line() const;   // view.cpp: the "PERF-FWD pops" line
    // the owner: "on corners you see things unload / reload back into view": the 35 deg cone is narrower than the
    // screen, so objects on screen cross it as the camera swings; every switch default 0, drawn only:
    //   B3_PERF_CONE_SCREEN=<deg> (0 off; with B3_PERF_CONE_DEG)
    //   B3_PERF_AHEAD_HOLD_MS=<ms> (0 off): an object once ahead stays ahead until it has been outside for this long
    //   B3_PERF_POP_EDGE=1 (log only): "PERF-POP edge" lines
    float perf_cone_screen = 0.0f;   // margin deg (0 off)
    int perf_hold_vb = 0;            // the hold in VBlanks (0 off)
    bool perf_pop_edge = false;
    // the coronas' PERF-FWD cone (view.cpp) took the camera's -r[2] as forward, but the camera looks along +r[2]
    // (live.cpp's chase camera r[2] = at; effects' flash quad at pos + at x znear)
    bool perf_corona_at = false;
    struct PerfFwd { float f[3] = {0, 0, 0}; bool ok = false; float cos_eff = 2.0f, V[16] = {}; std::uint32_t now = 0; bool now_ok = false, v_ok = false; };
    static PerfFwd& perf_fwd() { static thread_local PerfFwd p; return p; }   // (per thread: static parts run on helpers)
    // the box [lo, hi] not wholly beyond one plane of the thread's matrix (x, y within w; w > 0)
    static bool perf_box_on_screen(const float lo[3], const float hi[3]) {
        const PerfFwd& w = perf_fwd();
        if (!w.v_ok) return false;
        const float* m = w.V;
        int out[5] = {0, 0, 0, 0, 0};
        for (int c = 0; c < 8; ++c) {
            const float x = (c & 1) ? hi[0] : lo[0], y = (c & 2) ? hi[1] : lo[1], z = (c & 4) ? hi[2] : lo[2];
            const float cx = m[0] * x + m[4] * y + m[8] * z + m[12], cy = m[1] * x + m[5] * y + m[9] * z + m[13];
            const float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
            out[0] += cx < -cw; out[1] += cx > cw; out[2] += cy < -cw; out[3] += cy > cw; out[4] += cw <= 0.0f;
        }
        for (int k = 0; k < 5; ++k)
            if (out[k] == 8) return false;
        return true;
    }
    static bool perf_pt_on_screen(const float p[3], float r) {
        const float lo[3] = {p[0] - r, p[1] - r, p[2] - r}, hi[3] = {p[0] + r, p[1] + r, p[2] + r};
        return perf_box_on_screen(lo, hi);
    }
    // the matrix's half-FOV tangents (h, v) and the diagonal's angle in deg (false: no matrix)
    static bool perf_half_fov(const float* V, float& th, float& tv, float& diag_deg) {
        if (!V) return false;
        const float lw = std::sqrt(V[3] * V[3] + V[7] * V[7] + V[11] * V[11]);
        const float xs = std::sqrt(V[0] * V[0] + V[4] * V[4] + V[8] * V[8]), ys = std::sqrt(V[1] * V[1] + V[5] * V[5] + V[9] * V[9]);
        if (!(lw > 0.0f) || !(xs > 0.0f) || !(ys > 0.0f)) return false;
        th = lw / xs;
        tv = lw / ys;
        diag_deg = std::atan(std::sqrt(th * th + tv * tv)) * 57.2957795f;
        return true;
    }
    // the cone's cos with B3_PERF_CONE_SCREEN for a diagonal half-FOV (deg)
    float perf_screen_cos(float diag_deg) const {
        const float a = std::min(89.0f, diag_deg + perf_cone_screen);
        return std::min(perf_cone_cos, std::cos(a * 0.0174532925f));
    }
    mutable std::map<int, std::uint32_t> perf_unit_ahead_vb_;            // HOLD: unit -> the last VBlank it was ahead
    mutable std::map<std::uint32_t, std::uint32_t> perf_veh_ahead_vb_;   // HOLD: vehicle id -> the last VBlank it was ahead
    mutable std::vector<std::uint16_t> perf_prop_ahead_vb_;              // HOLD: hi item -> (VBlank | 1) & 0xFFFF last ahead (0 never)
    std::uint32_t perf_veh_now_vb_ = 0;                                  // HOLD: the main view's tick VBlank for vehicle_draws
    bool perf_veh_main_ = false;                                         // vehicle_draws: the main view's call (updates hold / edge)
    // HOLD: a prop's ahead (it: a hi item; c its centre)
    bool perf_prop_ahead(const b3gfx::DrawItem& it, const float c[3], const float eye[3]) const {
        const bool ah = perf_ahead(c, eye);
        if (perf_hold_vb <= 0 || hi.items.empty() || &it < hi.items.data()) return ah;
        const PerfFwd& w = perf_fwd();
        const std::size_t k = std::size_t(&it - hi.items.data());
        if (!w.now_ok || k >= perf_prop_ahead_vb_.size()) return ah;
        std::uint16_t& s = perf_prop_ahead_vb_[k];
        if (ah) {
            s = std::uint16_t(w.now | 1u);
            return true;
        }
        return s != 0 && std::uint32_t(std::uint16_t(std::uint16_t(w.now) - s)) < std::uint32_t(perf_hold_vb);
    }
    // EDGE (B3_PERF_POP_EDGE): per-object states and the counters (atomics: chunks run on any thread)
    struct PerfEdge { std::uint32_t last = 0, down = 0; std::int8_t state = -1; };
    mutable std::map<int, PerfEdge> perf_unit_edge_;
    mutable std::map<std::uint32_t, PerfEdge> perf_veh_cut_edge_, perf_veh_lod_edge_;
    mutable std::map<std::uint32_t, int> perf_veh_game_lod_;
    mutable std::vector<std::uint32_t> perf_prop_edge_;   // hi item: bits 0-14 last VBlank, 15 shown
    static std::atomic<std::uint64_t>* perf_edge_counts();   // view.cpp: [4 classes: units, props, traffic, carlod][up, down, flips]
    // an object's new state (full: true) at now: counted when on screen and changed since a decision within 8 VBlanks
    void perf_edge_note(PerfEdge& e, bool full, bool on_screen, std::uint32_t now, int cls) const {
        if (e.state >= 0 && now - e.last <= 8u && bool(e.state) != full && on_screen) {
            std::atomic<std::uint64_t>* c = perf_edge_counts() + cls * 3;
            if (full) {
                c[0].fetch_add(1, std::memory_order_relaxed);
                if (e.down != 0 && now - e.down <= 120u) c[2].fetch_add(1, std::memory_order_relaxed);
            } else {
                c[1].fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (e.state > 0 && !full) e.down = now | 1u;
        e.state = full ? 1 : 0;
        e.last = now;
    }
    void perf_prop_edge(const b3gfx::DrawItem& it, bool cut) const;   // view.cpp (props: on screen by construction)
    void perf_edge_line() const;                                      // view.cpp: the "PERF-POP edge" line
    mutable std::uint64_t perf_edge_cor_drop_ = 0, perf_edge_cor_frames_ = 0, perf_edge_fov_lines_ = 0;
    mutable std::uint32_t perf_edge_vb0_ = 0, perf_edge_vb1_ = 0;      // the first / last VBlank an edge decision saw
    mutable std::map<int, bool> perf_unit_lod_;             // unit -> drawn from LOD by lod_far last time
    mutable std::map<std::uint32_t, bool> perf_veh_cut_;    // vehicle id -> cut by the traffic distance last time
    mutable std::uint64_t perf_pop_track_ = 0, perf_pop_traffic_ = 0;
    mutable double perf_pop_traffic_m_ = 0.0;
    static constexpr float kPerfSeenCos = 0.9063078f;   // the pop counters' fixed 25 deg cone (cos 25)
    // the forward axis from a column-major view-projection (w = V3 x + V7 y + V11 z); now: the tick VBlank
    void perf_set_fwd(const float* V, std::uint32_t now = 0, bool now_ok = false) const {
        PerfFwd& w = perf_fwd();
        w.ok = false;
        w.v_ok = false;
        w.now = now;
        w.now_ok = now_ok;
        w.cos_eff = perf_cone_cos;
        if (!V) return;   // (the pop counters use the axis without a cone too)
        const float l = std::sqrt(V[3] * V[3] + V[7] * V[7] + V[11] * V[11]);
        if (!(l > 0.0f)) return;
        w.f[0] = V[3] / l; w.f[1] = V[7] / l; w.f[2] = V[11] / l;
        w.ok = true;
        std::memcpy(w.V, V, sizeof w.V);
        w.v_ok = true;
        float th, tv, dg;
        if (perf_cone_screen > 0.0f && perf_cone_cos <= 1.0f && perf_half_fov(V, th, tv, dg)) w.cos_eff = perf_screen_cos(dg);
    }
    bool perf_ahead(const float p[3], const float eye[3], float cs = -2.0f) const {   // p within the cone (cs: another cone's cos)
        const PerfFwd& w = perf_fwd();
        if (!w.ok) return false;
        const float d[3] = {p[0] - eye[0], p[1] - eye[1], p[2] - eye[2]};
        const float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        return l > 0.0f && d[0] * w.f[0] + d[1] * w.f[1] + d[2] * w.f[2] >= (cs > -1.5f ? cs : w.cos_eff) * l;   // (cos_eff: the cone, PERF-EDGE's screen)
    }
    // The game (func_00301D50 UpdateStreamPVS, in CB3World::Render before RenderBeforeVehicles) puts each PVS cell's
    // block in slot +0x7C: the high block when |x| <= 4 and resident, else the LOD block
    //   B3_LOD_SWAPLOG=1 (default 0): per static list the game's kind per unit
    //   B3_LOD_HOLD=<n> (default 0): a unit the game drew within B3_LOD_HOLD_TICKS
    //   B3_LOD_SWAPSHOT=<n> (default 0; the Vita): n frames saved
    int lod_hold = 0, lod_hold_ticks = 8, lod_swapshot = 0, lod_swapshot_events = 12;
    mutable int lod_shot_events_ = 0;
    bool lod_swaplog = false;
    void lod_shot(const char* what, int u, const Frame& f, float d) const;       // view.cpp
    static constexpr std::size_t kNoTick = ~std::size_t(0);
    struct LodSeen { std::size_t cur_tick = kNoTick, prev_tick = kNoTick, held_tick = kNoTick; std::uint8_t cur_kind = 0, prev_kind = 0; };
    mutable std::map<int, LodSeen> lod_seen_;
    mutable std::vector<int> lod_hold_scratch_;
    mutable std::size_t lod_list_tick_ = kNoTick, lod_list_prev_tick_ = kNoTick, lod_counted_tick_ = kNoTick;
    mutable std::uint64_t lod_lists_ = 0, lod_swaps_ = 0, lod_swaps_seen_ = 0, lod_swaps_gap_ = 0, lod_gap_ticks_ = 0, lod_gap_held_ = 0,
                          lod_env_only_ = 0, lod_absent_ = 0, lod_held_ = 0, lod_held_env_ = 0, lod_held_absent_ = 0, lod_logged_ = 0;
    int lod_state(int u, const Frame& f) const;                                   // view.cpp: 0 main block, 1 env slot only, 2 neither
    float lod_unit_dist(int u, const float eye[3], bool* seen) const;             // view.cpp
    void lod_list_begin(const Frame& f) const;                                    // view.cpp
    void lod_note(int u, bool high, const Frame& f, const float eye[3]) const;    // view.cpp
    void lod_holds(const Frame& f, const std::set<int>& done, std::vector<int>& out) const;   // view.cpp
    void lod_list_end(const Frame& f) const;                                      // view.cpp
    // view_gpu17.inc; both default 0, exact: what they leave out has no pixel in the frame: B3_CAR_FRUSTUM=1
    struct Gpu17;
    std::shared_ptr<Gpu17> g17_;
    Gpu17& g17();
    void g17_prepare(b3gfx::Device& dev, const Frame& f, const float eye[3]);
    void g17_apply(std::size_t s0, const float eye[3]);
    bool g17_car_out(const b3view::CarModel& cm, const b3view::CarPose& p);
    const float* g17_car_vp_ = nullptr;   // vehicle_draws' main-view call: the frame's matrix (else no car cull)
    // view_gpu20.inc; B3_PROP_FRUSTUM=1, default 0, exact: the props (STATIC +0x48 placements: static_part's `always`
    // list and draw_list's dynamic f.props) left out of the list when their world box lies beyond one plane
    int g20_on_ = -1;                       // (read once: g20_init)
    int g20_verify_ = 0;
    std::vector<float> g20_box_;            // per `always` index: its world box (lo > hi: none, always kept)
    std::vector<CullMemo> g20_memo_;        // and its L60 WP-1 memo
    std::vector<float> g20_lbox_;           // per hi item of prop_items: its model-space box (lo > hi: none)
    std::map<std::uint64_t, std::vector<float>> g20_verts_;   // VERIFY only: a draw range's model-space positions
    std::vector<int> g20_cut_now_;          // the static part's cut `always` indices (VERIFY)
    std::uint64_t g20_parts_ = 0, g20_seen_ = 0, g20_cut_ = 0, g20_tris_seen_ = 0, g20_tris_cut_ = 0;
    std::uint64_t g20_dlists_ = 0, g20_dseen_ = 0, g20_dcut_ = 0, g20_checked_ = 0, g20_bad_ = 0, g20_vparts_ = 0;
    void g20_init();
    void g20_build();   // (build_track_boxes: while the model's CPU copy is there)
    bool g20_dyn_out(int k, const float* model);   // draw_list's dynamic prop item k at its live matrix
    void g20_static_end(const float* V, const float* V2, float guard);   // static_part: the verify and the line
    std::map<int, UnitBox> lo_boxes;
    std::map<int, std::size_t> hi_box_at;
    std::uint64_t res_calls = 0, res_units = 0, res_lod_units = 0, res_units_cut = 0, res_items_cut = 0, res_inst_cut = 0,
                  res_tris_in = 0, res_tris_out = 0;
    // B3_TRACK_SMALL60_AT=<px>, live.cpp set_lod60; default 0 = lod60_small for every prop: the small-prop cut's size
    // for the alpha-tested props
    float lod60_small_at = 0.0f;
    std::uint64_t lod60_inst_cut_at = 0, res_inst_cut_at = 0;
    static bool item_alpha_tested(const b3gfx::DrawItem& it) {   // (b3gfx_gxm.cpp item_discards' test)
        if (it.shading == b3gfx::Shading::kSimple) return it.blend == b3gfx::Blend::kAlphaTest && it.alpha_ref > 0.0f;
        const unsigned t = it.gs_test;
        return (t & 1u) && ((t >> 12) & 3u) == 0 && ((t >> 1) & 7u) != 1;
    }
    float small_px(const b3gfx::DrawItem& it, bool& at) const {   // the prop's cut size (at: the alpha-tested one applies)
        at = lod60_small_at > lod60_small && item_alpha_tested(it);
        return at ? lod60_small_at : lod60_small;
    }
    // B3_TRACK_SMALL60_AT_SIDE=<px>: an alpha-tested prop (item_alpha_tested) that the small-prop cut looks at
    float lod60_small_at_side = 0.0f;
    // lim raised for a side alpha-tested prop at c (side: it was)
    float small_side(const b3gfx::DrawItem& it, const float c[3], const float eye[3], float lim, bool& side) const {
        side = false;
        if (!(lod60_small_at_side > lim) || perf_cone_cos > 1.0f || !perf_fwd().ok || !item_alpha_tested(it) || perf_ahead(c, eye)) return lim;
        side = true;
        return lod60_small_at_side;
    }
    static void small_side_count(bool side, float px, float lim_before);   // view.cpp: the counter
    // B3NATIVE_WORLD_BATCH, default 0; read at the route's load: the static world's draws batched.
    struct WorldBatch {
        bool ready = false;
        std::vector<char> hi_part, lo_part;   // per item: one of the units' static items (sorted per list)
        std::uint64_t n_items = 0, n_batched = 0, n_groups = 0, n_single = 0, n_units = 0, bytes = 0;
        double ms = 0.0;
    };
    WorldBatch wb_;
    std::uint64_t wb_lists_ = 0, wb_draws_ = 0, wb_members_ = 0;
    std::vector<int> wb_state_;                      // B3NATIVE_WORLD_BATCH_DIAG: per hi item its draw state
    std::uint64_t wb_diag_items_ = 0, wb_diag_states_ = 0;
    std::vector<std::pair<std::uint64_t, const b3gfx::DrawItem*>> wb_keyed_;
    std::vector<const b3gfx::DrawItem*> wb_rest_;
    void wb_reorder(b3view::Scene& sc, bool high);   // build_scene's reorder hook (B3NATIVE_WORLD_BATCH on)
    void wb_fill();                                  // ready, and the build's line
    void wb_sort(std::size_t s0);                    // list_src_[s0, end): the units' static items first
    // view_resb.inc, resb_core.h; B3NATIVE_RESB, default 0 = off; 1 the checked scheduler, 2 the free order, statics
    // free, instances by the per-frame rule
    struct Resb;
    std::shared_ptr<Resb> resb_;
    static int resb_mode();
    void resb_hooks(std::function<void(b3view::Scene&)>& hi_hook, std::function<void(b3view::Scene&)>& lo_hook);
    void resb_layout(b3view::Scene& sc, bool high);
    void resb_start();
    void resb_join();
    void resb_sort(std::size_t s0, bool whole);      // in place of wb_sort (which it calls when off)
    void resb_capture();
    void resb_census(b3gfx::Device& dev, const b3gfx::FrameParams& fp);
    void build_track_boxes();
    // set by the caller to the frame's own view-projection (FrameParams::view_proj, the matrix the scene is drawn with)
    // for one draw_list call
    const float* cull_view_proj = nullptr;
    std::uint64_t cull_units_cut = 0, cull_items_cut = 0;   // culled by cull_view_proj (statistics only)
    // B3_WORLD_MERGE, default 1: draw_list's own items, neighbours that hud_mergeable allows (the same state, the
    // indices following on) given to the list as one draw (hud_list's rule: the same pixels)
    bool world_merge = [] { const char* e = std::getenv("B3_WORLD_MERGE"); return !(e && *e == '0'); }();
    std::uint64_t world_merged = 0;   // items folded into their neighbour (statistics only)
    // B3_BATCH_STATS=1, statistics and a list-level check only; the list is unchanged: the GXM backend's instanced runs
    // (b3gfx/batch.h) over draw_list's own items, counted
    const bool batch_stats = std::getenv("B3_BATCH_STATS") != nullptr;
    struct BatchStats {
        std::uint64_t lists = 0, items = 0, candidates = 0, runs = 0, in_runs = 0, bad = 0;
        std::uint64_t car_pairs = 0, car_adj = 0, car_vtx_only = 0, car_vtx_only_adj = 0, car_d_base = 0, car_d_env = 0, car_d_frag = 0,
                      car_d_light = 0, car_d_zone = 0, car_d_blend = 0, car_d_envmode = 0;
        // car parts in runs of consecutive opaque car items (unblended on the device: ALPHA_1 FIX 128, no fade),
        // grouped by what one merged draw needs equal (same car / any car)
        std::uint64_t pal_car = 0, pal_opq = 0, pal_segs = 0, pal_groups = 0, pal_groups_x = 0, pal_adj = 0, pal_max = 0, pal_badj = 0, pal_dtex = 0, pal_denv = 0, pal_dzone = 0, pal_dother = 0;
    } bst_;
    void batch_check(const std::vector<b3gfx::DrawItem>& out, std::size_t out0);
    void batch_line() const;
    // the 60 FPS present mode, B3NATIVE_PRESENT=60: with static_reuse set by the caller, draw_list keeps the static
    // part of its list
    bool static_reuse = false;
    // live.cpp B3NATIVE_SIXTY_REPLAY: replay_fx_only -- draw_list makes only what a replayed in-between frame draws
    // itself
    bool replay_fx_only = false, replay_tag = false, cull_vp2_on = false;
    float cull_vp2[16] = {};
    // B3NATIVE_SIXTY_PATCH=1 (default on in a native build, off in the exact one): the tick frame keeps a copy of its
    // cars' draws (per vehicle: its draws, model file, paint, LOD)
    bool sixty_patch = [] {
        const char* e = std::getenv("B3NATIVE_SIXTY_PATCH");   // default off everywhere
        return e && *e && *e != '0';
    }();
    bool sixty_fxkeep = [] { const char* e = std::getenv("B3NATIVE_SIXTY_FXKEEP"); return e && *e && *e != '0'; }();
    // B3NATIVE_SIXTY_CARTAB=1, default on in a native build, off in the exact one, when on, takes precedence
    bool sixty_cartab = [] {
        const char* e = std::getenv("B3NATIVE_SIXTY_CARTAB");
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        return !(e && *e == '0');
#else
        return e && *e && *e != '0';
#endif
    }();
    // B3NATIVE_CARTAB_KEEP, default on with sixty_cartab; exact: the tick frame makes a car from the LAST tick's table
    // (car_draws_from_tab, as the in-between frames do) when it is the same vehicle slot, model object, LOD
    bool cartab_keep = [] { const char* e = std::getenv("B3NATIVE_CARTAB_KEEP"); return !(e && *e == '0'); }();
    int cartab_check = [] { const char* e = std::getenv("B3_CARTAB_CHECK"); return e && *e ? std::atoi(e) : 0; }();
    std::uint64_t cartab_checked = 0, cartab_bad = 0, cartab_n_ = 0, cartab_keep_checked = 0, cartab_keep_bad = 0;
    std::vector<b3gfx::DrawItem> cartab_ref_;
    // B3NATIVE_CAR_LEAN=1|2, default 0; view.cpp vehicle_draws, carscene.cpp car_draws_from_tab: the car lists' memory
    // traffic cut, the same draws. (a)
    int car_lean = [] { const char* e = std::getenv("B3NATIVE_CAR_LEAN"); const int v = e && *e ? std::atoi(e) : 0; return v == 1 || v == 2 ? v : 0; }();
    b3view::CarPose car_pose_;   // the reused pose
    std::vector<b3gfx::DrawItem> car_lean_ref_;
    std::uint64_t car_lean_passes_ = 0, car_lean_cars_ = 0, car_lean_checked_ = 0, car_lean_bad_ = 0;
    // the tick the last 60-mode tick frame drew (draw_list sets Effects::particle_between)
    std::size_t p60_tick_ = 0;
    bool p60_tick_valid_ = false;
    struct SixtyStats {
        std::uint64_t tick_frames = 0, patch_frames = 0, cars_patched = 0, cars_built = 0, fx_kept = 0;
        std::uint64_t why_built[5] = {};   // 0 not in the tick's list, 1 another LOD / model
        std::uint64_t keep_used = 0, keep_built = 0, keep_why[4] = {};   // tick frames' cars; why built
    } sixty_stats;
    void sixty_log() const;   // the patch's line
    float cull_guard = 1.02f;   // natfps R4's 2% (the lines' pixel width); the 60 mode widens it
    struct StaticCache {
        bool valid = false, game_cull = false, whole = false, free_view = false;
        std::size_t tick = 0;
        unsigned epoch = 0;
        std::vector<b3gfx::DrawItem> items;
        bool in_list = false;   // the items are the caller's list's first n (handed back by list_done)
        std::size_t n = 0;
        int lend = -1;                 // the head_pool_ entry holding the kept part (-1: `items`)
        std::uint64_t lend_gen = 0;    // (its generation: a new one each kept part lent)
    } static_cache;
    std::uint64_t static_reused = 0, static_built = 0;   // statistics
    // B3_STATIC_HANDBACK, default 1: the 60 mode's kept static part without its copies.
    bool list_handback = false;
    void list_done(std::vector<b3gfx::DrawItem>& list);
    bool static_handback = [] { const char* e = std::getenv("B3_STATIC_HANDBACK"); return !(e && *e == '0'); }();
    int handback_check = [] { const char* e = std::getenv("B3_STATIC_HANDBACK_CHECK"); return e ? std::max(0, std::atoi(e)) : 0; }();
    bool hb_now_ = false;   // this draw_list keeps by hand-back
    std::vector<b3gfx::DrawItem> hb_ref_;   // the check's copy
    std::uint64_t hb_keeps_ = 0, hb_backs_ = 0, hb_swaps_ = 0, hb_lost_ = 0, hb_checked_ = 0, hb_bad_ = 0;
    // dlworld fix 3 (B3_LIST_CACHE, default 1; 0 off): draw_list's static part (sky, track units, backdrops, the
    // always-drawn items, water) gathered as pointers to its source items
    bool list_cache = [] { const char* e = std::getenv("B3_LIST_CACHE"); return !(e && *e == '0'); }();
    int list_cache_check = [] { const char* e = std::getenv("B3_LIST_CACHE_CHECK"); return e && *e ? std::atoi(e) : 0; }();
    struct ListCache {
        bool valid = false, merge = false;
        unsigned epoch = 0;
        const void* hi_data = nullptr; const void* lo_data = nullptr; const void* sky_data = nullptr;
        std::size_t hi_n = 0, lo_n = 0;
        std::vector<const b3gfx::DrawItem*> src;   // the sources in list order
        std::vector<b3gfx::DrawItem> merged;
        std::vector<std::uint32_t> run_of, acc_before, head_pos, dyn;   // per source: its merged entry, the run's count before it
    } list_cache_;
    std::vector<const b3gfx::DrawItem*> list_src_;
    std::vector<b3gfx::DrawItem> list_water_, list_check_;
    std::vector<char> hi_dyn_, lo_dyn_;
    const void* hi_dyn_src_ = nullptr; const void* lo_dyn_src_ = nullptr;
    std::uint64_t list_hits = 0, list_misses = 0, list_checked = 0, list_bad = 0;   // statistics
    void static_emit(unsigned epoch, std::vector<b3gfx::DrawItem>& out, std::size_t out0);
    static bool items_same(const b3gfx::DrawItem& a, const b3gfx::DrawItem& b);
    // B3NATIVE_TICK_REUSE=1, default 0; view.cpp static_emit / tick_reuse_build: a list cache miss
    int tick_reuse = [] { const char* e = std::getenv("B3NATIVE_TICK_REUSE"); const int v = e && *e ? std::atoi(e) : 0; return v == 1 || v == 2 ? v : 0; }();
    struct TickReuse {
        std::vector<const b3gfx::DrawItem*> src;
        std::vector<b3gfx::DrawItem> merged;
        std::vector<std::uint32_t> run_of, acc_before, head_pos, dyn;
        std::vector<std::pair<const b3gfx::DrawItem*, std::uint32_t>> heads;   // the last list's run heads by address (sorted)
        std::uint64_t merges = 0;   // this build's merges (world_merged's share)
        std::uint64_t misses = 0, cold = 0, runs_reused = 0, runs_built = 0, items_reused = 0, items_built = 0, ns = 0, plain_ns = 0;
        std::uint64_t checked = 0, bad = 0;
    } tr_;
    // (oldm: the last list's merged entries, lc.merged or EMIT_EDIT's kept head; dst from d0: where the list is built
    // -- tr_.merged, or EMIT_EDIT's out; t: the run tables)
    void tick_reuse_build(const std::vector<const b3gfx::DrawItem*>& src, const b3gfx::DrawItem* oldm, std::vector<b3gfx::DrawItem>& dst,
                          std::size_t d0, TickReuse& t, const std::vector<char>* old_dyn_run = nullptr);
    void tick_reuse_log();
    // B3NATIVE_EMIT_EDIT=1|2, default 0; view.cpp static_emit: the static emit as an edit of the last list.
    int emit_edit = [] { const char* e = std::getenv("B3NATIVE_EMIT_EDIT"); const int v = e && *e ? std::atoi(e) : 0; return v == 1 || v == 2 ? v : 0; }();
    struct EmitEdit {
        const b3gfx::DrawItem* ptr = nullptr;   // the last emit into static_out_: its buffer, size, generation
        std::size_t n = 0;
        std::uint64_t gen = 0, next = 0;
        std::atomic<std::uint64_t> kept_gen{0};   // the split keep's: the emit generation the kept head holds
        TickReuse t;                               // =2: the edit's own tables and scratch list
        std::vector<char> old_dyn_run;
        std::uint64_t emits = 0, hits = 0, edits = 0, cold = 0, nohead = 0, checked = 0, bad = 0;
    } ee_;
    const std::vector<b3gfx::DrawItem>* ee_last() const;   // the kept head when it is the last emit's list (else null)
    void ee_forget() { ee_.kept_gen.store(0, std::memory_order_relaxed); }
    // DT-CUT's lines (S1 / S2 / C1; K in coronas.cpp). mask: 1 the emit edit (its emitting thread), 2 the coherent cull
    // and the plain rebuild check (the render thread at the join), 4 the car lean (vehicle_draws)
    void cut_log(bool force, unsigned mask = 7);
    void static_emit_old(unsigned epoch, std::vector<b3gfx::DrawItem>& out, std::size_t out0);   // (static_emit before S2)
    // S2's build of the list from the kept head `old` (null: none) into dst from d0 with the run tables in tt; commit:
    // the cache's tables and counters taken (1), else left as they are (=2's scratch build). 0 hit, 1 edit, 2 cold
    int ee_build(unsigned epoch, const std::vector<const b3gfx::DrawItem*>& src, std::vector<b3gfx::DrawItem>& dst, std::size_t d0,
                 const std::vector<b3gfx::DrawItem>* old, TickReuse& tt, bool commit);
    std::vector<b3gfx::DrawItem> ee_scratch_;
    std::uint64_t cut_prep_checked_ = 0, cut_prep_bad_ = 0;   // S1 / S2 =2: B3_PREP_CHECK's rebuilds of every part
    // reflect-tunnel: the car env map's track part. The game draws the sky, the sun and, into env-map cameras 1..3
#if defined(__vita__)
    bool car_env_world = car_env_override() == 1;   // the Vita: off (no Device::render_env there); B3_CAR_ENV=world
#else
    bool car_env_world = car_env_override() != 0;
#endif
    int env_slot = 0;                           // alternates: a split screen's two views each keep their own map
    std::vector<std::array<float, 6>> env_lo_boxes; // world box (lo xyz, hi xyz) per lo item
    void env_boxes_fill();   // env_lo_boxes from the lo model (view.cpp)
    std::uint32_t env_world_map(b3gfx::Device& dev, const Frame& f, const std::vector<ModelHead>& heads,
                                const b3view::CarGlobals* globals = nullptr);
    // docs/car-shading.md; Settings::reflect_*: env_far the map's far plane (100: the game's, and only the slots its
    // env cameras see; more: every streamed slot's LOD block within it)
    float env_far = 100.0f;
    bool env_props = false;
    bool env_cars = false;                      // the other vehicles within kEnvCarReach, at LOD 1, their own env
                                                // lookup off (no feedback)
    bool env_every_second = false;
    int env_face = 128;                         // REFLECTION RESOLUTION, the cube faces' size (128 / 256)
    static constexpr float kEnvPropReach = 60.0f, kEnvCarReach = 50.0f;
    std::vector<std::array<float, 6>> hi_local_boxes;   // per hi item its mesh's box in its own space (lo > hi: none)
    struct EnvKeep { std::uint32_t car = 0; std::uint32_t map = 0xFFFFFFFFu; unsigned calls = 0; };
    EnvKeep env_keep[2];                        // per view (env_slot's alternation is per call), the last map
    bool movie_fill = true;                     // fe3: the backdrop's blurred side fill (--movie-fill blur)
    // fe3: blurred copies for the side fill: per guest movie picture buffer (what it was made from), per still texture
    std::map<std::uint32_t, std::pair<std::shared_ptr<const HudPicture>, b3gfx::TextureId>> fill_movie;
    std::map<std::uint64_t, b3gfx::TextureId> fill_still;
    std::map<std::pair<std::uint64_t, int>, b3gfx::TextureId> fill_still_filtered;   // (texture, HUD COLOUR FILTER)
    std::map<std::uint64_t, float> roughness_cache;   // fe3: hud_texture_roughness per (texture, sampled range)
    bool show_frontend_car = true;              // --no-fe-car
    // movie pictures (HudVideo::picture) as dynamic textures per guest picture buffer; the placeholder for movie tiles
    // without a captured picture. show_movies false (key M, --no-movies): the placeholder always
    bool show_movies = true;
    std::map<std::uint32_t, b3gfx::TextureId> movie_tex;
    std::map<std::uint32_t, std::shared_ptr<const HudPicture>> movie_up;   // what each holds now
    b3gfx::TextureId movie_placeholder = b3gfx::kNone;
    // B3NATIVE_FE_PREP, default 1: the front end's 2D off the render thread.
    bool fe_prep = [] { const char* e = std::getenv("B3NATIVE_FE_PREP"); return !(e && *e == '0'); }();
    struct FeStats {
        std::uint64_t armed = 0, adopted = 0, jobs = 0, movie_jobs = 0, fill_jobs = 0, apply_ns = 0, apply_n = 0, warmed = 0;
        std::uint64_t blur_ns = 0, blur_n = 0;   // fill_blur on the worker
        std::uint64_t frames = 0, rt_builds = 0, rt_ns = 0;   // front-end hud_list calls, their builds on the render thread
        std::uint64_t checks = 0, check_bad = 0, check_tex_bad = 0, check_movies = 0;   // B3_PREP_CHECK on front-end builds
    } fe_stats;
    void fe_log() const;
    std::vector<HudTexJob> hud_tex_jobs_;   // the live set's texture jobs (r9B's build, an adopted one)
    // counts the render thread's changes to movie_tex / movie_up / fill_movie's pictures (a build's jobs, the render
    // thread's own builds): a build made ahead compared what the slots held when it was handed over
    std::uint64_t movie_epoch_ = 0;
    void hud_tex_apply(b3gfx::Device& dev);

    // r9B (prepworker.h): the tick-prep worker builds parts of the list while the render thread builds the rest, and
    // the render thread waits for each part before it uses it (a fork and a join inside the frame)
    bool static_prep = [] {
        const char* e = std::getenv("B3NATIVE_STATIC_PREP");
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        return !(e && *e == '0');
#else
        return e && *e && *e != '0';
#endif
    }();
    // B3_JOIN_SWAP, default 1: static_join puts the worker's static part in front of the frame's own items by moving
    // those (the props, cars, effects: ~300-700) behind it in the worker's vector and swapping the vectors
    bool join_swap = [] { const char* e = std::getenv("B3_JOIN_SWAP"); return !(e && *e == '0'); }();
    // B3_JOIN_CHECK=<n> (default 0): every n-th swap also builds the list the old way and compares item by item
    // (items_same, the CarParams by identity); "[b3live] WP-J join check: N lists compared, K differ" every 600 joins
    int join_check = [] { const char* e = std::getenv("B3_JOIN_CHECK"); return e && *e ? std::atoi(e) : 0; }();
    std::uint64_t join_n_ = 0, join_checked_ = 0, join_bad_ = 0;
    std::vector<b3gfx::DrawItem> join_ref_;
    // B3_JOIN_SPLIT, default 1: 0 = the caller's list_split ignored: the frame list as two spans, so the worker's
    // static part is never moved.
    bool list_split = false;
    bool join_split = [] { const char* e = std::getenv("B3_JOIN_SPLIT"); return !(e && *e == '0'); }();
    bool join_split_test = [] { const char* e = std::getenv("B3_JOIN_SPLIT_TEST"); return e && *e == '1'; }();
    const std::vector<b3gfx::DrawItem>& list_head() const {
        static const std::vector<b3gfx::DrawItem> none;
        return head_ ? *head_ : none;
    }
    // B3NATIVE_PIPE_HEAD_LEND=1, default 0; renderpipe.h lend_head: with static_reuse and the split join
    bool head_lend = [] { const char* e = std::getenv("B3NATIVE_PIPE_HEAD_LEND"); return e && *e == '1'; }();
    const std::shared_ptr<std::vector<b3gfx::DrawItem>>* lent_head() const {
        if (static_cache.lend < 0 || static_cache.lend >= kHeadPool || head_ == nullptr) return nullptr;
        const std::shared_ptr<std::vector<b3gfx::DrawItem>>& p = head_pool_[static_cache.lend];
        return p && head_ == p.get() ? &p : nullptr;
    }
    std::uint64_t lent_gen() const { return static_cache.lend_gen; }
    std::uint64_t split_joins = 0, split_reads = 0;   // statistics: tick frames joined by the split
    // work the caller starts when a tick arrives, before the frame that takes it (the HUD of the frame itself
    // hud_prep_arm).
    //   popcorn_arm(f): the frame's popcorn build started on its helper now (draw_list's own kick is then a no-op).
    //   static_arm(dev, f, game_cull, eye): the frame's static part
    void popcorn_arm(const Frame& f);
    // a build already pending is left as it is (popcorn_kick starts none then: no double start).
    void popcorn_kick_early(const Frame& f);
    struct PopEarlyStats { std::uint64_t calls = 0, started = 0, pending = 0, skipped = 0, none = 0; } pop_early;
    void pop_early_log(bool at_exit) const;
    bool static_arm(b3gfx::Device& dev, const Frame& f, bool game_cull, const float eye[3]);
    void arm_settle();
    // L60 WP-1 (1) (live.cpp B3NATIVE_STATIC_ARM, default 0): static_arm for the NEXT tick frame's Frame made ahead at
    // the paced in-between frame, taken by a later draw_list whose Frame is another object
    bool static_arm_ahead(b3gfx::Device& dev, const Frame& f, bool game_cull, const float eye[3]);
    bool arm_idle() const { return !armed_.on && !static_fut_.valid(); }
    bool value_armed() const { return armed_.on && armed_.by_value; }
    std::uint64_t arm_wait();   // the armed job finished (not taken); its wait in ns
    void value_arm_drop();      // a value arm waited for and dropped (the materials put back; the popcorn left alone)
    struct ValueArmStats { std::uint64_t armed = 0, taken = 0, dropped_key = 0, dropped_other = 0, refused = 0, restored = 0; } varm_stats;
    struct ArmStats { std::uint64_t pop = 0, stat = 0, stat_taken = 0, stat_dropped = 0, stat_refused = 0; } arm_stats;
    bool hud_prep = [] {
        const char* e = std::getenv("B3NATIVE_HUD_PREP");
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        return !(e && *e == '0');
#else
        return e && *e && *e != '0';
#endif
    }();
    int prep_check = [] { const char* e = std::getenv("B3_PREP_CHECK"); return e && *e ? std::atoi(e) : 0; }();
    void hud_prep_arm(const std::shared_ptr<const HudFrame>& hud, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                      float aspect, int out_h, int out_w, bool frontend = false);
    // B3NATIVE_HUD_AHEAD=1; default on with hud_prep: the next tick's HUD built ahead.
    bool hud_ahead = [] {
        const char* e = std::getenv("B3NATIVE_HUD_AHEAD");
        return !(e && *e == '0');
    }();
    void hud_prefetch(b3gfx::Device& dev, const std::shared_ptr<const HudFrame>& next,
                      const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, float aspect, int out_h, int out_w,
                      bool frontend = false);
    // B3NATIVE_HUD_TEX_PREP=1: a new 2D texture's CPU half off the render thread at a page change.
    bool hud_tex_prep = [] { const char* e = std::getenv("B3NATIVE_HUD_TEX_PREP"); return e && *e && *e != '0'; }();
    int hud_tex_prep_max = [] { const char* e = std::getenv("B3NATIVE_HUD_TEX_PREP_MAX"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    std::size_t hud_tex_prep_budget = [] {
        const char* e = std::getenv("B3NATIVE_HUD_TEX_PREP_MB");
        return std::size_t(e && *e ? std::max(0, std::atoi(e)) : 6) << 20;
    }();
    void hud_tex_prep_scan(b3gfx::Device& dev, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures);
    // B3NATIVE_HUD_TEX_RACE=1: the race's new HUD textures (the crash HUD's ~90-112 before crash 1, the race start's
    // 227,904 B) off the loop thread.
    bool hud_tex_race = [] { const char* e = std::getenv("B3NATIVE_HUD_TEX_RACE"); return e && *e && *e != '0'; }();
    void hud_tex_race_pass(bool race) { htp_race_ = hud_tex_race && race; }
    bool htp_on() const { return hud_tex_prep || htp_race_; }   // hud_tex_prep's path (the switch, or F2 in a race pass)
    // B3NATIVE_HUD_AHEAD_KEYS=1: hud_prep_arm drops the HUD build made ahead for "the texture map changed" only when a
    // key the HudFrame reads maps to another entry in the two maps (or is in one of them only)
    bool hud_ahead_keys = [] { const char* e = std::getenv("B3NATIVE_HUD_AHEAD_KEYS"); return e && *e && *e != '0'; }();
    // B3NATIVE_HUD_TEX_SPREAD=<k>, default 0: off: in a race pass (hud_prefetch, frontend false, no HUD build on the
    // worker)
    int hud_tex_spread = [] { const char* e = std::getenv("B3NATIVE_HUD_TEX_SPREAD"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    bool hud_tex_lead = [] {
        const char* e = std::getenv("B3NATIVE_HUD_TEX_LEAD");
        if (e && *e) return *e != '0';
        const char* s = std::getenv("B3NATIVE_HUD_TEX_SPREAD");
        return s && *s && std::atoi(s) > 0;
    }();
    // the tick the next tick frame is expected to show after a frame of `tick` (this tick + the last tick frames' step)
    std::size_t hud_ahead_target(std::size_t tick);
    // the HUD frame the build made ahead is (or is being) built from (the reprojected frame adopts only that one)
    bool hud_ahead_of(const std::shared_ptr<const HudFrame>& hud) const { return hud != nullptr && hud_spec_.hud == hud; }
    // B3NATIVE_HUD_UPLOAD_AHEAD, default 1: the build made ahead uploaded before its tick frame.
    bool hud_upload_ahead = [] { const char* e = std::getenv("B3NATIVE_HUD_UPLOAD_AHEAD"); return !(e && *e == '0'); }();
    bool hud_ahead_upload(b3gfx::Device& dev, bool wait = false);   // (wait: a proof aid's, the build waited for)
    // B3NATIVE_FE_UPLOAD_LATE, default 0: the front end's adopted 2D build copied into hud_vb / hud_ib after the next
    // tick's build is handed to the worker, not before.
    int fe_upload_late = [] { const char* e = std::getenv("B3NATIVE_FE_UPLOAD_LATE"); return e && *e ? std::atoi(e) : 0; }();
    void hud_upload_late_begin() { hud_late_ok_ = fe_upload_late > 0; }
    void hud_upload_late_end(b3gfx::Device& dev);
    static std::uint64_t hud_bytes_hash(const std::vector<b3gfx::Vertex>& vs, const std::vector<std::uint32_t>& is);
    struct PrepStats {
        std::uint64_t hud_jobs = 0, hud_fell_back = 0, hud_rebuilt = 0, static_jobs = 0, checks = 0, check_bad = 0;
        std::uint64_t hud_ns = 0, static_ns = 0, wait_ns = 0;   // the worker's build times, the render thread's waits
        std::uint64_t hud_why[8] = {};   // the builds left to the render thread, by hud_defer_fail_
        // the waits by reason (the static part's join, the HUD's join, a prefetch still running at the next arm)
        std::uint64_t wait_static_ns = 0, wait_hud_ns = 0, wait_ahead_ns = 0;
        std::uint64_t hud_vertices = 0, hud_builds_sized = 0;   // the HUD builds' vertex counts (worker, ahead and here)
        std::uint64_t rt_hud_builds = 0, rt_hud_ns = 0;          // HUD builds on the render thread (hud_list's own)
        std::uint64_t ahead_jobs = 0, ahead_ns = 0, ahead_adopted = 0, ahead_warmed = 0;
        std::uint64_t ahead_drop[5] = {};   // 0 another tick shown, 1 an input changed, 2 the texture map changed
        // builds uploaded ahead (and their time), calls that found the build not done, adoptions that swapped
        std::uint64_t up_ahead = 0, up_ahead_ns = 0, up_notready = 0, up_swapped = 0, up_checked = 0, up_bad = 0;
    } prep_stats;
    bool hud_stale(const std::shared_ptr<const HudFrame>& hud, float aspect, int out_h, int out_w, bool frontend) const;
    // a HUD build's output set (hud_items ... hud_item_count, the pieces) and the inputs it was built from
    struct HudSpec {
        std::vector<b3gfx::DrawItem> items;
        std::vector<int> marker, draw;
        std::vector<std::vector<ScreenBox>> pieces;
        std::shared_ptr<const HudFrame> pieces_frame;
        std::vector<b3gfx::Vertex> vs;
        std::vector<std::uint32_t> is;
        std::vector<std::array<float, 16>> model;
        std::vector<std::uint32_t> count;
        int defer_fail = 0;
        bool ok = false, pending = false;
        bool uploaded = false;       // vs / is copied into the spare buffer pair (hud_ahead_upload)
        std::uint64_t up_hash = 0;   // (B3_PREP_CHECK: their bytes' hash then)
        std::uint64_t ns = 0;
        // the inputs (hud_stale's), taken on the render thread when the job was handed over
        std::shared_ptr<const HudFrame> hud;
        std::map<std::uint64_t, std::shared_ptr<const HudTexture>> textures;   // the feed's map, copied (the feed may grow it meanwhile)
        float aspect = 0;
        int out_h = 0, out_w = 0, fe_layout = -1, filter = 0, size = 0;
        bool wide = false, sharp = false, movie_fill = false, flashes = false, series = false;
        bool frontend = false;             // hud_list's `frontend` (the front end's layout)
        std::uint64_t movie_epoch = 0;     // View::movie_epoch_ when handed over (adopted only while unchanged)
        std::vector<HudTexJob> tex_jobs;   // the build's texture uploads (run when it is taken)
        PromptDevice prompt = PromptDevice::kPlayStation;
        PromptKeys keys{};
        std::shared_ptr<const HostFonts> fonts;
    };
    // hud_list's rebuild of the cached items; dev null (the worker): no device call -- one needed sets hud_defer_fail_
    // and returns with hud_built cleared, and the upload is left to hud_prep_join (hud_upload_pending_).
    void hud_rebuild(b3gfx::Device* dev, const std::shared_ptr<const HudFrame>& hud, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                     float aspect, int out_h, int out_w, bool frontend, HudSpec* spec = nullptr);
    // B3NATIVE_STATIC_EMIT_HERE: `emit` false: the part's sources (list_src_) only; static_join emits RACE-60
    // (B3NATIVE_STATIC_EMIT_AUTO=1): `emit` false with `emit_claim`
    void static_part(const Frame& f, bool game_cull, const float eye[3], unsigned epoch, std::vector<b3gfx::DrawItem>& out, std::size_t out0,
                     bool emit = true, std::atomic<int>* emit_claim = nullptr);
    void static_split_tail(std::uint64_t emit_ns, std::uint64_t hits0);   // RES-M's emit share + line (view.cpp)
    void prep_log(bool force = false);   // r9B: the tick prep line
private:
    PrepWorker* prep_worker();
    // B3NATIVE_PREP_HUD_WORKER=1, default 0: the HUD's worker jobs -- the frame's build (hud_prep_submit)
    int prep_hud_worker = [] { const char* e = std::getenv("B3NATIVE_PREP_HUD_WORKER"); return e && *e ? std::atoi(e) : 0; }();
    PrepWorker* hud_worker();
    void hud_prep_submit();
    void hud_prep_join(b3gfx::Device& dev);
    void hud_upload(b3gfx::Device& dev);   // hud_vs / hud_is into hud_vb / hud_ib, and the items given their ids
    void static_keep(const Frame& f, bool game_cull, unsigned epoch, std::vector<b3gfx::DrawItem>::const_iterator first,
                     std::vector<b3gfx::DrawItem>::const_iterator last);
    void static_join(const Frame& f, bool game_cull, const float eye[3], unsigned epoch, std::vector<b3gfx::DrawItem>& out, std::size_t out0);
    void split_check(const std::vector<b3gfx::DrawItem>& out);   // WP-LIST step 6 (B3_JOIN_CHECK)
    struct HudPrepReq {
        bool armed = false;
        std::shared_ptr<const HudFrame> hud;
        const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>* textures = nullptr;
        float aspect = 0;
        int out_h = 0, out_w = 0;
        bool frontend = false;
    } hud_req_;
    std::future<void> hud_fut_, static_fut_;
    // B3NATIVE_STATIC_STEAL=1, default 0; B3NATIVE_TICK60_STAGES=1 the log line: the static part's worker job is
    // claimed by one atomic exchange
    struct StaticSteal {
        std::atomic<int> state{0};   // 0 queued, 1 the worker's, 2 the render thread's
        std::function<void()> job;
        std::uint64_t t_sub = 0, t_start = 0, t_end = 0, cpu = 0;
        bool prio_ran = false;   // run at B3NATIVE_STATIC_PRIO_AT
        // the worker's core at the job's start (stored after the raise / narrow block, release: prio_ran is seen with
        // it; -1 not started / unknown) and at its end.
        std::atomic<int> core{-1};
        std::atomic<int> pull{0};
        int core_end = -1, rest_prio = 0, pre_mask = 0;
        std::uint64_t t_pull = 0, clk_pull = 0, clk_end = 0;
        PrepWorker* pw = nullptr;
        // claimed by the render thread outside a wait: 1 the in-between pass's hand-off idle (STATIC_ARM_IDLE), 2
        // inside the HUD-ahead wait (STATIC_ARM_STEAL)
        int claimed = 0;
    };
    std::shared_ptr<StaticSteal> static_st_;
    std::future<void> static_submit(PrepWorker* pw, std::function<void()> job);
    void static_steal_try();   // before every static_fut_ get / wait
    bool prep_pull_try(StaticSteal& st, int k);   // before a wait on a started job (k 0 static, 1 HUD, 2 HUD ahead)
    // B3NATIVE_HUD_STEAL=1 / B3NATIVE_HUD_PRIO_AT=<64..191>, both default 0: the HUD's worker jobs (the frame's build
    // hud_fut_, the next tick's build ahead spec_fut_) claimed as the static part's (StaticSteal)
    std::shared_ptr<StaticSteal> hud_st_, spec_st_;
    std::future<void> steal_submit(PrepWorker* pw, std::function<void()> job, int prio, std::shared_ptr<StaticSteal>& slot);
    bool hud_steal_try(std::shared_ptr<StaticSteal>& slot, std::future<void>& fut);   // true: run here
    // B3NATIVE_STATIC_EMIT_HERE=1: the worker's job stops before static_emit; the render thread emits at the join
    // (static_join; sp_emit_ set by the submit).
    bool sp_emit_ = false;
    // B3NATIVE_STATIC_EMIT_AUTO=1, default 0; with STATIC_EMIT_HERE 1: the emit's claim for the job in flight (null:
    // off or no job).
    std::shared_ptr<std::atomic<int>> sp_claim_;
    struct {   // its line's totals (static_join; the render thread only)
        std::uint64_t worker = 0, loop = 0, emit_ns = 0, wait_ns = 0;
        bool armed = false;
    } sp_auto_;
    std::uint64_t sp_ss_t3_ = 0;   // (the job's end, for the emit's share)
public:
    bool static_steal = [] { const char* e = std::getenv("B3NATIVE_STATIC_STEAL"); return !(e && *e == '0'); }();   // default 1 (hashes agree)
    struct Tick60Stats {
        std::uint64_t joins = 0, stolen = 0, ran = 0;           // waits on a job (all sites); stolen; run by the worker
        std::uint64_t own_ns = 0, wait_ns = 0;                  // the tick join: submit to join (the render thread's own work)
        std::uint64_t queue_ns = 0, run_ns = 0, cpu_ns = 0;     // worker jobs: submit to start, start to end, its thread CPU
        std::uint64_t steal_ns = 0, steal_late_ns = 0;          // stolen jobs: their run here, submit to the steal
        std::uint64_t tick_joins = 0;
        // B3NATIVE_TICK60_STAGES=1: draw_list by part, per kind (0 tick frames: the static part built; 1 in-between:
        // the kept part reused); the parts as t60_part_names (view.cpp); dl_cpu: the render thread's CPU in it
        std::uint64_t part_ns[2][10] = {}, part_n[2] = {}, dl_ns[2] = {}, dl_cpu[2] = {};
        // B3NATIVE_TICK60_SLOW_MS=<ms>, with TICK60_STAGES; default 0 off: the same parts over the tick frames whose
        // draw_list took at least <ms> wall (the dips' tick lists apart from the window's average)
        std::uint64_t slow_ns[10] = {}, slow_n = 0, slow_dl = 0, slow_cpu = 0;
        std::uint64_t prio_jobs = 0;                            // static jobs run at B3NATIVE_STATIC_PRIO_AT
        std::uint64_t pm_builds = 0, pm_checked = 0, pm_bad = 0;   // B3NATIVE_STATIC_PROPMEMO
        // HUD jobs' waits / stolen (0 the frame's build, 1 the build ahead), the stolen run here, all waits;
        // static_emit at the join (B3NATIVE_STATIC_EMIT_HERE)
        std::uint64_t hud_waits[2] = {}, hud_stolen[2] = {}, hud_steal_ns[2] = {}, hud_wait_ns[2] = {}, hud_prio[2] = {}, hud_ran[2] = {};
        std::uint64_t emit_here = 0, emit_ns = 0;
        std::uint64_t emit_cpu_ns = 0, emit_cpu_n = 0;          // the render thread's CPU in the join's emit
        std::uint64_t wakes = 0;                                // jobs submitted through PrepWorker::submit_at
    } t60;
    void tick60_log();
    void sj_log(bool at_exit);   // DT-SJ's R1 / R2 / R3 lines (view.cpp)
    bool t60_parts = [] { const char* e = std::getenv("B3NATIVE_TICK60_STAGES"); return e && *e == '1'; }();
    std::uint64_t t60_slow_ns = [] { const char* e = std::getenv("B3NATIVE_TICK60_SLOW_MS"); return e && *e ? std::uint64_t(std::max(0.0, std::atof(e)) * 1e6) : 0ull; }();
    // B3NATIVE_STATIC_PRIO_AT=<64..191>, default 0 off; Vita only: the tick-prep worker runs every static part's job at
    // this priority (its own priority back after the job; the HUD jobs keep theirs). 158 puts it first there.
    int static_prio_at = [] { const char* e = std::getenv("B3NATIVE_STATIC_PRIO_AT"); const int v = e && *e ? std::atoi(e) : 158; return v >= 64 && v <= 191 ? v : 0; }();   // default 158; =0 off
    // B3NATIVE_STATIC_PROPMEMO=1, default 0; 2 = on + every answer checked against the map: static_part's props loop
    // reads each `always` item's placement from a vector made once per load
    int static_propmemo = [] { const char* e = std::getenv("B3NATIVE_STATIC_PROPMEMO"); return e ? std::atoi(e) : 0; }();
    bool hud_steal = [] { const char* e = std::getenv("B3NATIVE_HUD_STEAL"); return !(e && *e == '0'); }();   // TICK-60 r3 (default 1)
    int hud_prio_at = [] { const char* e = std::getenv("B3NATIVE_HUD_PRIO_AT"); const int v = e && *e ? std::atoi(e) : 158; return v >= 64 && v <= 191 ? v : 0; }();   // TICK-60 r3 (default 158; 0 off)
    // B3NATIVE_PREP_WAKE=1, default 0; Vita only: steal_submit raises the tick-prep worker to the job's priority
    // (STATIC_PRIO_AT / HUD_PRIO_AT, 158)
    bool prep_wake = [] { const char* e = std::getenv("B3NATIVE_PREP_WAKE"); return e && *e == '1'; }();
    // B3NATIVE_PREP_RAISE_SAFE=1|2, default 0; Vita only: with core 1 in the tick-prep worker's mask
    // (B3NATIVE_PREP_CORE 013) a static / HUD job is never raised to STATIC_PRIO_AT / HUD_PRIO_AT (158) on core 1
    int prep_raise_safe = [] { const char* e = std::getenv("B3NATIVE_PREP_RAISE_SAFE"); return e && *e ? std::atoi(e) : 0; }();
    // B3NATIVE_STATIC_CHUNK=1, default 0; B3NATIVE_STATIC_CHUNK_N=<3..32>, default 6: the static part's job
    // (static_out_) in chunks -- the resident units in slot groups, the always-drawn props in index ranges
    int static_chunk = [] { const char* e = std::getenv("B3NATIVE_STATIC_CHUNK"); return e && *e == '1' ? 1 : 0; }();
    int static_chunk_n = [] { const char* e = std::getenv("B3NATIVE_STATIC_CHUNK_N"); return e && *e ? std::clamp(std::atoi(e), 3, 32) : 6; }();
    struct StaticChunks;                 // (view.cpp)
    std::shared_ptr<StaticChunks> sc_;   // made by static_submit (the render thread) before the first job
    struct {   // the line's totals (the render thread only; tick60_log)
        std::uint64_t jobs = 0, chunks = 0, render_chunks = 0, stolen_jobs = 0, stolen_chunks = 0, helped = 0, none = 0, render_tails = 0,
                      help_ns = 0, checked = 0, check_bad = 0;
    } sc_stats_;
    bool sc_last_chunked_ = false;       // the last job waited for was chunked (B3_PREP_CHECK's count)
    void static_part_chunked(const Frame& f, bool game_cull, const float eye[3], unsigned epoch, std::vector<b3gfx::DrawItem>& out, std::size_t out0,
                             bool emit, std::atomic<int>* emit_claim);
    int static_chunk_work(StaticChunks& c);       // claims and runs chunks until none is left (the chunks it ran)
    void static_chunk_run(StaticChunks& c, int k);
    void static_chunk_tail(StaticChunks& c);      // the sums, the units' sort, the logs, water, the emit
    void static_chunk_count(bool stolen);         // a job's counts, once (static_steal_try)
    bool static_emit_here = [] { const char* e = std::getenv("B3NATIVE_STATIC_EMIT_HERE"); return !(e && *e == '0'); }();   // TICK-60 r3 (default 1)
    bool static_emit_auto = [] { const char* e = std::getenv("B3NATIVE_STATIC_EMIT_AUTO"); return e && *e == '1'; }();   // sp_claim_; default 0
    // Downtown's static join is bound by CPU availability, not work (the job ~2 ms CPU, 4-5 ms wall on cores 90-95 %
    // busy; 22-36 % never start before the join).
    int prep_pull = [] { const char* e = std::getenv("B3NATIVE_PREP_PULL"); return e && *e ? std::atoi(e) : 0; }();
    // B3NATIVE_STATIC_ARM_IDLE=1|2, default 0; with live.cpp's B3NATIVE_STATIC_ARM 1: the next tick's static part armed
    // on the in-between pass and still queued
    int static_arm_idle = [] { const char* e = std::getenv("B3NATIVE_STATIC_ARM_IDLE"); return e && *e ? std::atoi(e) : 0; }();
    std::uint64_t arm_idle_min_ns = [] { const char* e = std::getenv("B3NATIVE_STATIC_ARM_IDLE_MS"); return e && *e ? std::uint64_t(std::max(0.0, std::atof(e)) * 1e6) : 0ull; }();
    int static_arm_steal = [] { const char* e = std::getenv("B3NATIVE_STATIC_ARM_STEAL"); return e && *e ? std::atoi(e) : 0; }();
    std::uint64_t arm_steal_min_ns = [] { const char* e = std::getenv("B3NATIVE_STATIC_ARM_STEAL_MIN_MS"); return std::uint64_t(std::max(0.0, e && *e ? std::atof(e) : 2.5) * 1e6); }();
    // the render thread runs the armed static part now when it is still queued (1 R2, 2 R3; false: none, started,
    // chunked)
    bool static_claim_run(int why);
    bool static_queued() const { return armed_.on && static_st_ && static_st_->state.load() == 0; }
    // M (B3NATIVE_TICK60_PERTICK=<file>|1, default off; live.cpp): one record a race render pass, appended to the file
    // every 1200 passes and at the end (1: ux0:data/burnout3/logs/t60pt.txt; vita/tools/t60pair.py).
    bool t60pt_on = [] { const char* e = std::getenv("B3NATIVE_TICK60_PERTICK"); return e && *e && *e != '0'; }();
    enum : std::uint32_t {
        kPtJoin = 1, kPtArmed = 2, kPtStolen = 4, kPtRan = 8, kPtPulled = 16, kPtIdle = 32, kPtArmSteal = 64, kPtEmitJoin = 128,
        kPtEmitWorker = 256, kPtListHit = 512 /* (the emit at the join only) */, kPtSpec = 1024, kPtSpecStolen = 2048, kPtSpecPulled = 4096, kPtIdleRunHere = 8192,
        kPtArmStealHere = 16384,
    };
    struct T60Pass {
        std::uint32_t flags = 0;
        std::uint64_t join_ns = 0, wait_ns = 0, emit_ns = 0, emit_cpu_ns = 0, steal_ns = 0, queue_ns = 0, run_ns = 0, run_cpu_ns = 0, own_ns = 0;
        std::uint64_t spec_ns = 0, claim_ns = 0, pull_left_ns = 0, pull_left_cpu_ns = 0;
        int st_core0 = -1, st_core1 = -1, sp_core0 = -1, sp_core1 = -1;
        // draw_list's parts (t60_at stamps 0..10: head, props, cars, effects, crash, popcorn, coronas, sparks, the
        // static join, after; wall) and its CPU (the render thread's), this pass's draw_list(s) with out0 0
        std::uint64_t part_ns[10] = {}, dl_cpu_ns = 0;
    } t60p;
    struct {   // DT-SJ's lines (tick60_log; the render thread only)
        std::uint64_t pulls[3] = {}, pull_refused = 0, pull_end1 = 0, pull_left_ns = 0, pull_left_cpu_ns = 0, pull_clk_n = 0;
        std::uint64_t idle_runs = 0, idle_ns = 0, steal_runs = 0, steal_ns = 0, claim_refused = 0, steal_skip_core1 = 0, steal_skip_short = 0;
        std::uint64_t checked = 0, check_bad = 0;
    } sj_stats_;
    std::uint64_t ahead_ema_ns_ = 0;   // the HUD-ahead build's run wall on the worker (EMA 1/8)
    int sj_claimed_ = 0;               // the part static_join joins was claimed by R2 (1) / R3 (2)
    bool sj_pulled_ = false;           // ... its job was pulled
    void pull_done(const StaticSteal& st, T60Pass& p);   // a pulled job's rest into the line's totals and p
    std::atomic<std::uint64_t> pm_builds_run_{0};   // B3NATIVE_STATIC_PROPMEMO: always_prop_ builds this run
    std::vector<int> always_prop_;   // per `always` entry: item_prop's placement
private:
    // the split join's head (list_head), the frame's mode, the check's pending reference
    std::vector<b3gfx::DrawItem>* head_ = nullptr;
    // the pool (made at the first lent keep), the next generation, statistics
    static constexpr int kHeadPool = 3;
    std::shared_ptr<std::vector<b3gfx::DrawItem>> head_pool_[kHeadPool];
    std::uint64_t lend_gen_next_ = 0, lend_n_ = 0, lend_fallback_ = 0, lend_unlent_ = 0;
    bool lend_keep();     // the worker's static_out_ into a free pool entry (false: none free)
    void lend_unlend();   // the lent kept part copied into static_cache.items (a frame without the split)
    bool split_now_ = false, split_cross_ = false, split_check_ = false;
    std::size_t split_ref_merge0_ = 0;
    // what static_part / static_emit read of the caller's settings, taken when the part is started (static_arm's job
    // runs past the caller's next changes)
    const float* sp_V_ = nullptr;
    float sp_vp_[16] = {};
    float sp_guard_ = 1.02f;
    float sp_vp2_[16] = {};          // cull_vp2 as taken (sp_V2_ nullptr: none)
    const float* sp_V2_ = nullptr;
    bool sp_reuse_ = false;
    void sp_take();   // from cull_view_proj (copied), cull_guard, static_reuse
    // L60 WP-1 (2) (B3NATIVE_STATIC_COHERENT=1, default 0; view.cpp static_part): the coherent static cull.
    // |dQ_xyz|_1 * |corner - eye_ref|_inf + |dc| (the plane vectors' change, exact in double), plus each side's float
    struct Coherent {
        bool on = false, check = false;
        int every = 8;
        std::uint32_t gen = 0;
        bool ref = false;
        int parts_since = 0;
        double q0[5][3] = {}, c0[5] = {}, s0 = 0;
        double e0[3] = {};
        float g0 = 0;
        unsigned epoch0 = 0;
        // this part's
        bool use = false, build = false;
        double A = 0, B = 0, K = 0, E0 = 0;
        std::uint64_t part_tests = 0, part_hits = 0;
        // totals
        std::uint64_t parts = 0, tests = 0, hits = 0, built = 0, rebuilds = 0, checked = 0, bad = 0, ns = 0;
        // B3NATIVE_STATIC_COHERENT=1|2 with _RING n, default 32; 0 = the old "every N" references: every part is a
        // reference of its own, kept in a ring of `ring` cameras
        int mode = 0, ring = 0;
        struct Ref { std::uint32_t gen = 0; double q0[5][3] = {}, c0[5] = {}, s0 = 0, e0[3] = {}, E0 = 0; float g0 = 0; unsigned epoch0 = 0;
                     double A = 0, B = 0, K = 0; bool live = false; };
        std::vector<Ref> refs;   // [ring], gen % ring
        std::uint32_t cur = 0;   // this part's gen (its entry: refs[cur % ring])
        std::uint64_t ring_built = 0, ring_hits = 0, ring_dup = 0;   // memos made at their own part / answered from an older one / a high unit's second box test
    } coh_;
    bool coh_plain_ = false;
    bool coh_begin(const float* V, const float eye[3], float g, unsigned epoch, bool chunked = false);   // a part's setup (false: plain tests)
    void coh_end(std::uint64_t ns);
    // the armed static part (static_arm)
    struct StaticArm {
        bool on = false, game_cull = false, reuse = false, whole = false, free_view = false, has_vp = false;
        const Frame* f = nullptr;
        float eye[3] = {};
        float vp[16] = {};
        float guard = 0.0f;
        unsigned epoch = 0;
        bool has_vp2 = false;
        float vp2[16] = {};
        bool by_value = false;  // matched by the frame's static inputs (StaticKey), not its address
        int claimed = 0;        // the part run by the render thread outside a wait (static_claim_run's why)
    } armed_;
    // L60 WP-1 (1) (B3NATIVE_STATIC_ARM, live.cpp): what static_part / static_emit and the materials' step read of a
    // Frame and of the scene, as the arm saw them
    struct StaticKey {
        std::size_t tick = 0;
        int slot_unit[17] = {}, slot_kind[17] = {};
        std::uint16_t vis[17] = {};
        std::int8_t backdrops[8] = {};
        int props_off = -1, current_unit = -1, water_on = -1;
        bool rain = false;
        std::vector<std::uint16_t> hidden;
        std::vector<b3asset::TrackAnimState> anim;   // the materials' states the arm stepped (its anim_scratch)
        bool has_gvp = false;                        // whole_track && !game_cull: the game camera's wide matrix
        float gvp[16] = {};
        const void* hi_data = nullptr; const void* lo_data = nullptr; const void* sky_data = nullptr;
        std::size_t hi_n = 0, lo_n = 0, sky_n = 0;
    } armed_key_;
    std::vector<b3asset::TrackAnimState> anim_before_, anim_key_scratch_;   // the states applied before the arm
    bool anim_before_ok_ = false;
    void static_key_fill(StaticKey& k, const Frame& f, bool game_cull) const;
    bool static_key_match(const Frame& f, bool game_cull);
    void arm_value_dropped();   // a value arm dropped: the materials as they were before it (exact for a reusing frame)
    bool armed_match(const b3gfx::Device& dev, const Frame& f, bool game_cull, const float eye[3]) const;
    void arm_log() const;
    // the tick frame's car draws (and with sixty_fxkeep its popcorn / particle draws)
    struct TickCar {
        std::size_t vi = 0;   // its index in the frame's vehicles
        std::uint32_t id = 0, data = 0;
        int file = -1, paint = -1, lod = -1;
        std::size_t b = 0, e = 0;   // its draws in TickCars::items
        int tab = -1;               // its table in TickCars::tabs
    };
    struct TickCars {
        bool valid = false;
        std::size_t tick = 0;
        unsigned epoch = 0;
        std::vector<TickCar> cars;
        std::vector<b3gfx::DrawItem> items, fx;
        std::vector<b3view::CarTab> tabs;   // the first ntabs in use (kept: their vectors' storage reused tick to tick)
        std::size_t ntabs = 0;
        bool fx_valid = false;
        int reflect = 1;   // car_reflect when kept (CAR REFLECTIONS changed: built again)
    } tick_cars_;
    // the last tick's cars and tables (moved here when a tick frame starts; a table taken is moved back)
    std::vector<TickCar> prev_cars_;
    std::vector<b3view::CarTab> prev_tabs_;
    bool prev_valid_ = false;
    int cars_mode_ = 0;
    // the next tick's HUD build, its job, the tick step it was aimed with
    HudSpec hud_spec_;
    std::future<void> spec_fut_;
    std::size_t ahead_last_tick_ = 0, ahead_step_ = 1;
    bool hud_adopted_ = false;   // this frame's HUD came from hud_spec_ (B3_PREP_CHECK checks it in hud_prep_join)
    bool lag_relief_pass_ = false;   // hud_list called by frontend_frame (its own build: fastforward.h LagReliefScope)
    void hud_spec_wait(bool count);   // the prefetch's job finished (count: its wait is prep_wait)
    bool hud_texture_warm(b3gfx::Device& dev, std::uint64_t key, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures);
public:
    // live.cpp, B3NATIVE_HUD_WARM_LOAD=1, default 0: on the loading screen after a route's load end (the car set's
    // ROUTE_HASH line printed)
    int hud_warm_keys(b3gfx::Device& dev, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                      const std::unordered_set<std::uint64_t>& want, int max);
    // every texture hud_tex_make made, its time on the loop thread and the render pipe's synced-call waits in it
    // (b3live kLpSync: fed with B3VITA_LONGFRAME_SPLIT=1, else 0)
    struct HudMakeStats { std::uint64_t n = 0, ns = 0, sync_ns = 0, bytes = 0; } hud_make_stats;
private:
    // a key's CPU half on the worker. state: 0 queued, 1 the worker's, 2 done (out set; null: the device made none), 3
    // taken back before it started (the worker's copy skips it).
    struct HudTexPrep {
        std::atomic<int> state{0};
        b3gfx::Device::PreparedTex out;
        std::shared_ptr<const HudTexture> src;
        std::size_t bytes = 0;      // the source's texels (the budget's count)
        std::uint64_t ns = 0;       // prepare_texture's time on the worker
        std::future<void> fut;
    };
    struct HudTexPrepTable {
        std::map<std::uint64_t, std::shared_ptr<HudTexPrep>> map;
        std::size_t bytes = 0;
        // every entry dropped: one not started taken back (never runs: no device call after this), one running waited
        // for
        void drop() {
            for (auto& [key, p] : map) {
                int e = 0;
                if (!p->state.compare_exchange_strong(e, 3) && e == 1 && p->fut.valid()) p->fut.wait();
            }
            map.clear();
            bytes = 0;
        }
        HudTexPrepTable() = default;
        HudTexPrepTable(const HudTexPrepTable&) = delete;
        HudTexPrepTable& operator=(const HudTexPrepTable&) = delete;
        ~HudTexPrepTable() { drop(); }
    };
    struct HudTexPrepStats {
        std::uint64_t scans = 0, queued = 0, over_budget = 0;      // hud_tex_prep_scan
        std::uint64_t taken = 0, take_ns = 0, prep_ns = 0;         // made with create_prepared
        std::uint64_t waited = 0, wait_ns = 0;                     // ... of which the worker was still running it
        std::uint64_t stolen = 0, stale = 0, none = 0, unprepared = 0;   // made with create_texture: not started / another source / null / no entry
        std::uint64_t deferred = 0, capped = 0;                    // hud_prefetch's build ahead left to a later call
        std::uint64_t race_queued = 0, race_here = 0;              // create_prepared_queued (of which prepared here)
    } htp_stats_;
    bool htp_race_ = false;   // this pass is a race pass with B3NATIVE_HUD_TEX_RACE 1 (hud_tex_race_pass)
    const void* htp_seen_map_ = nullptr;   // hud_tex_prep_scan: the map and size it last walked
    std::size_t htp_seen_size_ = 0;
    // arms that found the map changed, of them kept / dropped; B3_PREP_CHECK on the kept
    struct HudKeysStats {
        std::uint64_t changed = 0, kept = 0, dropped = 0, checked = 0, bad = 0;
    } hks_;
    bool hud_keys_kept_ = false;   // the adopted build was kept by hud_ahead_keys (its B3_PREP_CHECK counted apart)
    // the race's new keys, by key: the tick it came in / was first drawn
    static constexpr std::size_t kHtsNone = ~std::size_t{0}, kHtsBase = ~std::size_t{0} - 1;
    struct HudTexSpread {
        const void* map = nullptr;   // the map and size last walked
        std::size_t size = 0;
        const HudFrame* last_next = nullptr;   // the HudFrame last walked for its keys
        struct Key { std::size_t in = kHtsNone, use = kHtsNone; const HudTexture* made_from = nullptr; };
        std::unordered_map<std::uint64_t, Key> keys;
        std::vector<std::uint64_t> queue;   // the spread's keys, in the order they came in
        std::size_t head = 0;
        std::vector<long long> leads;   // first draw tick - map tick (<= 0: drawn no later than it came in)
        std::uint64_t lead_bytes = 0;
        std::uint64_t passes = 0, walks = 0, resets = 0, race_keys = 0, made = 0, already = 0, held = 0, gone = 0, replaced = 0;
    } hts_;
    void hud_tex_spread_pass(b3gfx::Device& dev, const HudFrame* next, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures);
    void hud_tex_spread_log() const;
    void hud_ahead_keys_log() const;
    // hud_textures' maker (hud_tex_prep off: create_texture of the decoded level, as each call site made it)
    b3gfx::TextureId hud_tex_make(b3gfx::Device& dev, std::uint64_t key, const HudTexture& t);
    b3gfx::TextureId hud_tex_make_raw(b3gfx::Device& dev, std::uint64_t key, const HudTexture& t);
    // hud_prefetch's warm-up with hud_tex_prep: false: the build ahead left to a later call (a texture on the worker,
    // the cap)
    bool hud_tex_prep_warm(b3gfx::Device& dev, const HudFrame& next, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures);
    int hud_defer_fail_ = 0;   // why (PrepStats::hud_why): 1 the prompts' atlas, 2 a globe texture, 3 the atlas'
                               // filtered copy, 4 a movie, 5 a filtered texture, 6 a new HUD texture, 7 a side fill
    bool hud_upload_pending_ = false;
    bool hud_upload_swapped_ = false;   // the adopted build is in the pairs just swapped (no upload, the ids only)
    // inside the window loop's bracket; a copy left for hud_upload_late_end; its device; the check's state at the
    // defer; the counts
    bool hud_late_ok_ = false, hud_late_pending_ = false;
    b3gfx::Device* hud_late_dev_ = nullptr;
    std::uint64_t hud_late_hash_ = 0, hud_late_t0_ = 0;
    std::size_t hud_late_nv_ = 0, hud_late_ni_ = 0;
    b3gfx::BufferId hud_late_vb_ = b3gfx::kNone, hud_late_ib_ = b3gfx::kNone;
    struct HudLateStats {
        std::uint64_t deferred = 0, flushed = 0, moot = 0, rescued = 0, eager = 0, checks = 0, check_bad = 0;
        std::uint64_t flush_ns = 0, gap_ns = 0;
    } hud_late_stats_;
    void hud_late_flush(b3gfx::Device& dev, bool rescue);
    b3gfx::BufferId hud_vb_alt_ = b3gfx::kNone, hud_ib_alt_ = b3gfx::kNone;   // the spare pair
    std::uint64_t hud_job_ns_ = 0, static_job_ns_ = 0;   // written by the worker, read after the join
    // B3NATIVE_HUD_SECT, default 1; 0 off: hud_rebuild's time by section, summed over the builds that finish (the
    // worker's and the render thread's: atomics)
    struct HudSect {
        std::atomic<std::uint64_t> builds{0}, ns[4] = {}, draws{0}, verts{0}, slow{0};
        // thread CPU time (all, anchors / plan / groups, draws) and the draws' parts
        std::atomic<std::uint64_t> cpu_all{0}, cpu_plan{0}, cpu_draws{0}, part[8] = {};
    } hud_sect_;
    static std::uint64_t hud_thread_cpu_ns();
    std::atomic<std::uint64_t> hud_loop_checks_{0}, hud_loop_checked_{0}, hud_loop_bad_{0};   // WP-U B3_HUD_LOOP_CHECK
    void hud_sect_note(const std::uint64_t t[5], const std::uint64_t cpu[5], const std::uint64_t part[8], std::size_t draws, std::size_t verts,
                       std::size_t items);
    // B3NATIVE_HUD_CACHE, default 0; locked-60 plan: the retained HUD / menu 2D -- one cache for the race HUD and the
    // front end's 2D
    struct HudVxCtx {   // the vertex loop's inputs besides the draw (memset, then filled: compared with memcmp)
        float ext, right, height, dlo, dhi, shift, sx, sy, fw, fh, pivot_x, pivot_y, scale, flash;
        float fe_move, fe_end_x, fe_end_dx, fe_lo, fe_hi, fe_dx, fe_dx_hi;
        std::int32_t side, filter;
        std::uint32_t per;
        std::uint8_t lay_fe, trax_fe, trax, vertexwise, repeat, size_on, flash_alpha, filter_on, fast_ok, pieces, fe_span, fe_fill,
            fe_tile, fe_fade, pad_[2];
    };
    struct HudCacheSlot {
        bool vote_ok = false, ext_ok = false, vx_ok = false;
        std::uint8_t vote_bits = 0;
        bool edge_any = false;
        float x0 = 0, x1 = 0, y0 = 0, y1 = 0;
        HudVxCtx ctx{};
        std::uint32_t voff = 0, vn = 0;
        std::vector<ScreenBox> pieces;
    };
    struct HudCacheParams {   // hud_rebuild's inputs besides the frame and the textures (a whole build's key)
        float aspect = 0, small_font = 0;
        int out_h = 0, out_w = 0, fe_layout = -1, filter = 0, size = 0, atlas_for = 0, atlas_w = 0, atlas_h = 0, tex_filter = 0;
        bool frontend = false, wide = false, sharp = false, movie_fill = false, flashes = false, series = false, globe = false, movies = false,
             split_pass = false, fe_prep = false;
        PromptDevice prompt = PromptDevice::kPlayStation, atlas_device = PromptDevice::kPlayStation;
        PromptKeys keys{}, atlas_keys{};
        const HostFonts* fonts = nullptr;
        b3gfx::TextureId ptex = b3gfx::kNone, ptex_filtered = b3gfx::kNone;
        bool operator==(const HudCacheParams& o) const;
    };
    struct HudCacheRun {   // one build's use of the cache
        bool use = false;    // take hits (1); false: the probe (2) or the full build of a CHECK
        bool count = true;   // counted in hud_cache_stats_ (not a CHECK's second build)
        bool whole = false;  // taken whole
        bool stored = false; // the cache updated from this build
    };
    struct HudCache {
        std::shared_ptr<const HudFrame> frame;   // the last stored build's frame (the slots' draws)
        std::shared_ptr<const HostFonts> fonts;  // (held while params.fonts names it)
        std::vector<HudCacheSlot> slots, next;
        std::vector<b3gfx::Vertex> vs;           // the last stored build's vertices (slot voff / vn)
        // the whole build: its outputs before the upload, its params and textures
        bool whole_ok = false;
        HudCacheParams params;
        std::vector<std::pair<std::uint64_t, std::shared_ptr<const HudTexture>>> textures;
        std::vector<b3gfx::DrawItem> items;
        std::vector<int> marker, draw;
        std::vector<std::vector<ScreenBox>> pieces;
        std::vector<std::uint32_t> is;
    } hud_cache_;
    std::mutex hud_cache_mu_;
    struct HudCacheStats {   // [0] race, [1] front end
        std::uint64_t builds[2] = {}, draws[2] = {}, draws_equal[2] = {}, ext_hits[2] = {}, vx_runs[2] = {}, vx_hits[2] = {}, verts[2] = {},
                      verts_hit[2] = {}, vote_hits[2] = {}, whole_equal[2] = {}, whole_taken[2] = {}, whole_blocked[2] = {}, cpu_ns[2] = {},
                      checks = 0, check_bad = 0;
    } hud_cache_stats_;   // (under hud_cache_mu_)
    std::atomic<std::uint64_t> hud_cache_busy_{0};   // builds that found the cache taken
    void hud_rebuild_body(b3gfx::Device* dev, const std::shared_ptr<const HudFrame>& hud,
                          const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, float aspect, int out_h, int out_w,
                          bool frontend, HudSpec* spec, HudCacheRun* run);
    void hud_built_mark(const std::shared_ptr<const HudFrame>& hud, float aspect, int out_h, int out_w, bool frontend);
    HudCacheParams hud_cache_params(float aspect, int out_h, int out_w, bool frontend, const HostFonts* fonts) const;
    void hud_cache_note(bool frontend);   // the line every 300 builds
public:
    void hud_cache_drop();   // the cache emptied (the device's resources released: texture ids gone)
private:
    std::vector<b3gfx::DrawItem> static_out_, prep_check_items_;
    std::vector<b3gfx::Vertex> prep_check_vs_;
    std::vector<std::uint32_t> prep_check_is_;
    std::unique_ptr<PrepWorker> prep_worker_;   // last: destroyed first
    std::unique_ptr<PrepWorker> prep_hud_worker_;   // after prep_worker_, before htp_ (as it)
    // after the worker, so destroyed before it: its queued prepare jobs taken back (none calls the device after the
    // View), a running one waited for
    HudTexPrepTable htp_;
public:
};

// FrameParams for a front-end frame: no 3D, cleared black, the game's present blit (2D drawn into the half-intensity
// frame, doubled on present, as in a race).
void frontend_params(b3gfx::FrameParams& fp);

// Crash-mode stage of a capture without the game data block [L]: the stage whose start positions hold the segment's
// race cars at its first tick (each within 1 m of a different start point, the player's car included)
int start_stage(const std::vector<b3asset::GameStage>& stages, const Tick& first, int* fits = nullptr);
// The stage index for the directory id a crash2 capture names (CB3GameData +0x558), -1 if none.
int stage_by_id(const std::vector<b3asset::GameStage>& stages, std::uint64_t id);
// GtMath's CGtQuat::ConvertToMatrix right row (include/b3/GtMathPs2Quat.h of the decomp, [C] decode of 0x446C9C): q x
// sqrt(2), then (1 - yy - zz, xy + wz, xz - wy).
void quat_right(const float q[4], float out[3]);

// The game camera as a reverse-Z view-projection (eye = pos, forward = at, up = up; Hor+ from `aspect`).
void game_view_proj(const Camera& c, float aspect, float out[16]);

}  // namespace b3replay

#endif
