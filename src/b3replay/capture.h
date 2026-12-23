// b3replay capture reader: decodes a scene capture written by the scene hook (src/gameview/scene_capture.cpp,
// B3PORT_SCENE_OUT) into one Tick per retail poll (= one 60 Hz simulation tick).
#ifndef B3REPLAY_CAPTURE_H
#define B3REPLAY_CAPTURE_H

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "b3asset/coronashade.h"
#include "hud.h"
#include "feedmark.h"   // the decoder's phase marks / B3_FEED_SPLIT counters
#include "b3mod/overlay_record.h"   // the code mods' overlay record (header only)

namespace b3replay {

// A CGtMatrix3x4 / RwMatrix: rows right, up, at, pos (row-vector convention: p' = x R + y U + z A + P).
struct Mat34 {
    float r[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 0}};
};
Mat34 mul(const Mat34& a, const Mat34& b);  // row-vector product: apply a, then b
Mat34 inverse_affine(const Mat34& m);
void to_colmajor(const Mat34& m, float out[16]);

enum class VehicleKind : std::uint8_t { kRaceCar, kTraffic, kCrashed };

// A vehicle data's corona tables (docs/native-renderer.md), shared while its bytes do not change
struct CoronaTables {
    struct Light {                                       // +0x00 position, +0x10 facing (vehicle space)
        float pos[3] = {}, dir[3] = {};
        bool operator==(const Light&) const = default;
    };
    struct Exhaust {
        float pos[3] = {}, dir[3] = {};                  // +0x00 / +0x10 (vehicle space)
        float u = 0, v = 0;                              // +0x24 / +0x28: weights of body zones a and b
        std::uint8_t a = 0, b = 0;                       // +0x2C / +0x2D: the zones
        bool operator==(const Exhaust&) const = default;
    };
    std::vector<Light> group[7];
    std::vector<Exhaust> exhaust;
    bool operator==(const CoronaTables&) const = default;
};

struct Vehicle {
    std::uint32_t id = 0;        // guest address of the object: identity across ticks
    std::uint32_t data = 0;      // guest address of its CB3VehicleData (model identity, see Capture::models)
    VehicleKind kind = VehicleKind::kRaceCar;
    std::uint8_t paint = 0;      // EssentialParams +0x59 (palette index)
    std::int8_t player = -1;     // a local player's race car (CB3PlayerCar::Construct: +0x1914 = 0, +0x27C0 = the
                                 // player, 0 / 1), else -1 (AI, network cars, traffic)
    std::uint8_t lit = 0;        // +0x58 & 0xFC (light bits)
    // DRIVER LABELS, driverlabels.h: a race car's driver name, +0x1974 (UTF-16, 16 units: the world's Prepare copies
    // the profile's, the AI's from the string table 0x311 + its index, a network player's [C B3World
    // 0x19A950]; the capture's race car grab [+0x18E0, +0x19A0) holds it); empty for others
    std::u16string name;
    Mat34 main;                  // EssentialParams +0x00 (wheels and payload use it)
    Mat34 body;                  // the body / panels' matrix: tilt rotations (+0x44..+0x50) x main
    bool parts = false;          // VehicleParams captured (race cars, crashed vehicles)
    int nwheel = 0, nbit = 0;    // from the vehicle data (+0x0D / +0x0C)
    Mat34 wheel[6], bit[7];      // VehicleParams +0x000 / +0x180, already in world space (state applied)
    std::int8_t wheel_state[6] = {}, bit_state[7] = {};
    bool deformed = false;       // VehicleParams +0x101B: the body draws through RenderDeformedObject with 8 zones
    // Damage deformation: the zone matrices RenderDeformedObject 0x21F790 appends to the VU1 header (974 + 4 k) [C
    // RenderVehicle 0x21E6F0 draft: body +0x500 x 8 while +0x101B, panel p +0x900 + 0x80 p x 2 while +0x101C[p]]
    bool zones_valid = false;    // the capture holds [0x500, 0xC80) at this tick
    Mat34 zone[8];               // body zones, part space (rows x, y, z, translation)
    bool bit_deformed[7] = {};   // VehicleParams +0x101C + p
    Mat34 bit_zone[7][2];
    std::int8_t frustum = -1;    // EssentialParams +0x5B: the game's frustum result for the whole vehicle
    float radius = 0;            // vehicle data +0x14: its bounding radius [L Draw__16CB3TrafficSystem]
    int model = -1;              // index into Capture::heads: the vehicle data header at this tick (model identity; an
                                 // address can hold another car in a later race)
    // Car shading inputs (docs/car-shading.md):
    float sh[9] = {};            // EssentialParams +0x5C: SH irradiance
    int sh_count = 0;            // how many of them the capture holds
    std::uint8_t glass = 0;      // VehicleParams +0x1014: SetGlassState argument
    float damage = 0;            // VehicleParams +0x370: shininess 1 - 0.6 x this while deformed
    bool exploded = false;       // VehicleParams +0x1015 bit 0x10 [C RenderVehicle]
    float explode_time = 0;      // gWorld timer +0x20 - VehicleParams +0x100C (the W lane of +0x1000) [C RenderVehicle]
    float wheel_speed[6] = {};   // VehicleParams +0x4E8: |v| > 25 / > 50 picks the wheel list B1 / B2 [C RenderVehicle]
    // the payload objects (a truck's boat, logs, cars) RenderVehicle draws while vehicle data +0x16C0 is set [C
    // draft 0x21E6F0]
    static constexpr int kMaxPayload = 32;   // (the flatbed, PVEH/HEVY/CAR27.BTV: 8 variants of up to 19)
    int npay = 0;
    int pay_variant = -1;        // traffic: the variant drawn (diagnostics)
    bool pay_released = false;   // the pieces are body parts (thrown off a crashed vehicle)
    std::int8_t pay_list[kMaxPayload] = {};
    Mat34 pay[kMaxPayload];
    // Traffic (CB3TrafficVehicle): CB3TrafficSystem::Draw 0x3078F0 builds its VehicleParams per frame [L draft, field
    // offsets C from the asm]: wheels (spin x steer) x file frame, wheel speeds = speed / the file's wheel radius
    float speed = 0;             // +0xC4 (EssentialParams +0x54): Draw's +0x4E8[w] = this / vehicle data +0x18
    float spin = 0, steer = 0;   // +0x128 / +0x130: rotations about kXAxisVector / kYAxisVector (0x4C4950 / 0x4C4960)
    float spin_axis[3] = {1, 0, 0}, steer_axis[3] = {0, 1, 0};
    std::uint8_t flags = 0;      // +0x174: bit 0 active, bit 2 crashing (drawn beyond 275 m, without the unit test)
    std::uint8_t flags2 = 0;     // +0x17A: bit 1 = the camera is inside the vehicle (Draw then skips it)
    int unit = -1;               // traffic +0xCA / crashed EssentialParams +0x5A
    float cull_pos[3] = {};      // where Draw measures the camera distance from
    bool lifted = false;         // crashed: +0x2402 (drawn whatever the frustum result says) [L draft]
    bool listed = true;          // traffic: in the player race car's list that Draw walks (traffic system +0x35C24)
    std::uint8_t listings = 1;   // how often it is in that list: an index can be there twice (races poll 5476)
    // Draw's decision for traffic and crashed vehicles (game_draws; race cars always 0): 0 drawn, else why not
    enum Cull : std::uint8_t { kDrawn, kFar, kNotListed, kUnitHidden, kOutside, kCameraInside, kOverCap } cull = kDrawn;
    // the same for player 2's view in a split screen, CB3TrafficSystem::Draw(1): player 2's list (race car index
    // gWorld+0x12AD50+0x27D0+0x19AC), track 1's units, player 2's camera (kDrawn outside split screen)
    bool listed2 = true;
    Cull cull2 = kDrawn;
    std::uint8_t listings2 = 1;  // how often it is in player 2's list (Vehicle::listings for view 2)
    // view 1's own per-vehicle results in a split screen. Draw(lePlayer) and RenderRaceCars(view) write them per view
    bool v1_known = false;
    std::int8_t v1_unit = -1, v1_frustum = -1;
    std::uint8_t v1_flags2 = 0, v1_extra = 0;
    // RenderRaceCars(1)'s own-car test for view 2 (+0x27C0 == 1, player 2's IsPlayerVisible; cam1's rule)
    bool own_hidden2 = false;
    // traffic-popin (view.h traffic_since): renderer only, set by frame_at -- the world clock (Tick::now) of the tick
    // from which this traffic car has been within the 275 m draw radius without a break
    float since = -1.0f;
    float brake = 0;   // the brake light's level, 0..1
    float gone = -1.0f;          // traffic-popin: a removed traffic car's last tick's clock
    // since / gone for player 2's view of a split screen (its own 275 m radius, Vehicle::cull2); a fading-out copy
    // removed within one view's radius only has the other view's gone at -1 (hidden there)
    float since2 = -1.0f, gone2 = -1.0f;
    // photo mode's motion blur, photomode.h PhotoMotion: renderer only, set by LiveFeed as each tick is kept -- the
    // vehicle's world velocity (m/s, of `main`'s position) over the last ticks in which it moved.
    float motion[3] = {0, 0, 0};
    bool motion_known = false;
    // docs/native-renderer.md: race cars, RenderRaceCars 0x199A20's first test: the view's own car (+0x1914 == 0,
    // +0x27C0 == the view) is left out while its camera manager's IsPlayerVisible is false
    bool own_hidden = false;
    // Shadow inputs (capture version 3; docs/native-renderer.md): what CB3ShadowMgr::RenderShadows 0x3033F0 passes to
    // RenderAmbientShadow 0x303170 [C drafts]
    struct Shadow {
        bool cast = false;       // RenderShadows draws it: race car +0x1914 != 0 or the player visible; traffic in the
                                 // view's list, +0x174 bit 2 / +0x17A bit 1 clear, frustum +0x5B != 0
        Mat34 ess;               // EssentialParams +0x00
        float normal[3] = {0, 1, 0};  // ground normal: race car +0x510 / crashed +0x1870 xyz
        float dist = 0;          // distance to the ground: +0x510 / +0x1870 w
        float darkness = 0;      // EssentialParams +0x60 (x krShadowDarkness, at most 1)
        float radius = 0;        // vehicle data +0x18 (wheel radius)
        float sup[3] = {}, inf[3] = {};  // vehicle data +0xE80 / +0xE90 (the shadow box)
        float front_z = 0, rear_z = 0;   // vehicle data +0xBB0 + 0x40 k, z of wheel 1 and wheel n-2 (the wheel base)
        bool cast2 = false;      // RenderShadows(1)'s decision (player 2's IsPlayerVisible and list, view 2's results)
    } shadow;
    // Corona inputs: what CB3EffectsManager::RenderLightCoronas 0x256690 and func_00257230 (boost glow) read [C asm].
    struct Corona {
        bool valid = false;      // the capture holds the corona inputs
        bool submit = false;
        std::uint8_t lights = 0; // EssentialParams +0x58, every bit (RenderLightCoronas runs when nonzero)
        float tail = -1.0f, brake = 0;   // the rear lights' levels (tail < 0: the game's bits)
        bool rear_red = false;   // race car +0x18F0: lbRearIndicatorsAreRed
        bool red_boost = false;  // race car +0x18F1: car id one of the 5 at 0x4B6180 -> "coronaboostred" (array 2)
        float boost = 0;         // CB3BoostEffectParams (+0x118C) +0x14: func_0030AAE0's intensity t (race cars)
        Mat34 zone[8];           // race car +0x580 (VehicleParams +0x500)
        float sort = 0;          // RenderRaceCars' sort key (descending: far cars draw first)
        bool submit2 = false;    // the same decisions for view 2 (Draw(1), RenderRaceCars(1, 1))
        float sort2 = 0;
    } corona;
    std::shared_ptr<const CoronaTables> corona_tables;   // its vehicle data's tables (nullptr: not captured)
};

// One corona slot as the game writes it (32 bytes): position xyz, w = the fade distance (400 lights, 800 / 400 / 200
// boost)
struct CoronaSlot { float pos[4] = {}, col[4] = {}; };

// Constants the corona code reads (static data: captured once, kept in Capture) [C addresses].
struct CoronaConsts {
    bool valid = false;
    float light[6][3] = {};      // D_004BBFE0, F0, D_004BC000, 10, 20, 30 (RenderLightCoronas' colours)
    float tl[5][3] = {};         // D_004C4980, 90, A0 (traffic-light colours), B0, C0 (offsets) (static init 0x4D6D00)
    float boost[2][3] = {};      // D_004C4A10 (array 1), D_004C4A20 (array 2, red cars) (static init 0x4D6DF0)
    float boost_size[2] = {};    // D_004E0E94 (0.6), D_004E09E4 (0.72)
    float boost_min = 0;         // D_004E0C6C (0.01): func_00257230 returns unless the size is above it
    float boost_k[5] = {};       // D_004E0F44 (0.56), F48 (0.28), F4C (0.14), F50 (0.08), F54 (0.18)
    int capacity[3] = {126, 72, 72};    // _gaCoronaParams 0x4BC900
    std::string texture[3];      // its names ("coronaglow", "coronaboost", "coronaboostred")
};

// Tick-level corona inputs.
struct CoronaInputs {
    bool valid = false;
    std::shared_ptr<const CoronaConsts> k;   // Capture::corona_k
    bool cars_on = true;         // D_00665F26 (graphics manager +0x66): CB3RaceCar::Draw returns when 0
    bool traffic_on = false;     // CB3TrafficSystem::Draw runs: its track data (+0x0) set and D_00665F25
    float cam_point[3] = {};     // effects manager +0x1F810: the camera position - 2 x its at axis (func_002622A0)
    std::uint32_t seed = 0;      // effects manager +0x1F820 (EndUpdate 0x2623F0): func_00257230's vrinit seed
    std::uint32_t scales[4] = {};   // D_01D9D190 (gEffectsRandomiserScales) at the poll: after the frame's rotations
    // traffic lights (CB3TrafficSystem::Draw 0x3078F0 [L draft]): per light its state (+0x14) and corona indices
    struct TrafficLight { std::uint8_t state = 0, count = 0, idx[4] = {}; };
    std::vector<TrafficLight> tlights;
    std::shared_ptr<const std::vector<CoronaTables::Light>> tl_coronas;   // track traffic data +0xAC (+0xB0 of them)
    std::vector<std::uint32_t> assigned;   // traffic system +0x36320: bit set = a light owns that corona (31 per word)
    bool tl_flat = false;        // traffic system +0x363BA: nonzero = no side offsets
    // camera record 0 as UploadCodeAndStaticData 0x306E80 uploads it (VU1 1015..1023; the VU check)
    bool vu_cam_valid = false;
    b3asset::CoronaCamera vu_cam;
    // B3PORT_SCENE_CORONA_CHECK captures: what the game wrote (player 0, the half EndCoronaSubmit closed)
    bool check = false;
    int half[3] = {-1, -1, -1};  // array +0x2E[0]: flips at every BeginUpdate
    std::vector<CoronaSlot> game[3];
};


// A skid-mark emitter (CB3TrailEmitter, capture version 3): its point data as CB3TrailRenderer::Render 0x2F3600 sends
// it to VU1 0x4771B0 (emitter +0x8: 16 x V4-32 point xyz / time w, then 16 x 3 s8 at +0x100).
struct TrailEmitter {
    std::uint32_t id = 0;        // guest address of the emitter
    int type = 0;                // the list it is in (EB3TrailType 0..4)
    int count = 0;               // +0x10 s8 point count (drawn when >= 2)
    std::uint8_t flags = 0;      // +0x12
    float last = 0;              // +0x0 last time
    float pt[16][4] = {};
    std::int8_t dir[16][3] = {};
};

// Contact effects (docs/native-renderer.md): scrapes, sparks and popcorn, decoded from the grab_contact_effects block
// of scene_capture.cpp (no version change; ContactFx::*_valid tell whether the capture holds each part).
struct ScrapeEmitter {
    std::uint32_t id = 0;        // guest address
    int uv = 0;                  // +0x0 (a random value & 3, CB3ScrapeSystem::AddScrapeSegment 0x375840)
    std::uint16_t flags = 0;     // +0x10
    int count = 0;               // the drawn buffer's +0x0 (<= 16; drawn when >= 2)
    int pending = 0;             // the other buffer's (+0x440) count: segments added since that render
    float seg[16][2][4] = {};    // position, side
    bool operator==(const ScrapeEmitter& o) const {
        return id == o.id && uv == o.uv && flags == o.flags && count == o.count && pending == o.pending &&
               std::memcmp(seg, o.seg, sizeof seg) == 0;
    }
};

// One CB3SparkArray (gEffectsManager + 0x21F0 + 0xA8 a) with its params and every ring's record blocks, raw (the spark
// VU model, b3asset/sparkshade.h, reads them). Shared between ticks while unchanged.
struct SparkArrayState {
    std::uint8_t head[0xA8] = {};      // banks +0x0 / +0x4C: 4 slots {base, capacity, write index, lifetime}, +0x40
    std::uint8_t params[0x7C] = {};    // CB3SparkArrayParams (+0x98 ->, CB3SparkArrayBase::mgaArrayParams)
    std::vector<std::uint8_t> dma[2];  // each bank's static DMA head [+0x48, slot 0 base)
    std::vector<std::uint8_t> rec[2][4];   // bank, ring: capacity / 4 blocks of 0x90
    bool operator==(const SparkArrayState& o) const {
        if (std::memcmp(head, o.head, sizeof head) != 0 || std::memcmp(params, o.params, sizeof params) != 0) return false;
        for (int b = 0; b < 2; ++b) {
            if (dma[b] != o.dma[b]) return false;
            for (int k = 0; k < 4; ++k) if (rec[b][k] != o.rec[b][k]) return false;
        }
        return true;
    }
};

// One CB3PopcornArray (gEffectsManager + 0x20F0 + 0x40 a) and its record blocks, raw.
struct PopcornArrayState {
    std::uint8_t head[0x40] = {};
    std::vector<std::uint8_t> rec;     // (capacity + 3) / 4 blocks of 0x90
    bool operator==(const PopcornArrayState& o) const { return std::memcmp(head, o.head, sizeof head) == 0 && rec == o.rec; }
};

// One CB3ParticleArray (gEffectsManager + 0x170 + 0x150 a) with its two banks' record allocations (capacity x 28 +
// (capacity + 59) / 60 x 4 bytes each), raw: the game's own VU1 program 0x46D750 reads them (b3asset/particleshade.h).
struct ParticleArrayState {
    std::uint8_t head[0x150] = {};
    std::uint8_t params[0x80] = {};    // the array's CB3ParticleArrayParams (head +0xE4 ->, maStandardParams 0x49C570)
    char tex[16] = {};                 // params +0x0: the texture name
    std::vector<std::uint8_t> rec[2];  // normal, crash bank
    bool operator==(const ParticleArrayState& o) const {
        return std::memcmp(head, o.head, sizeof head) == 0 && std::memcmp(params, o.params, sizeof params) == 0 &&
               std::memcmp(tex, o.tex, sizeof tex) == 0 && rec[0] == o.rec[0] && rec[1] == o.rec[1];
    }
};

using SparkHistory = std::array<std::uint8_t, 18 * 0x60>;

struct ContactFx {
    // scrapes [C asm 0x2620C0, 0x375AA0, 0x375F90]: drawn when the view's race car +0x18EA is set
    bool scrapes_valid = false;
    bool scrape_gate = false;          // player 0's race car (gWorld + 0x12AD50) +0x18EA
    std::uint8_t scrape_params[0x50] = {};   // CB3ScrapeSystem::mgaDefaultParams D_01EA4910
    float scrape_uvs[5] = {};          // karScrapeUVs 0x4C8FF0
    std::vector<std::shared_ptr<const ScrapeEmitter>> scrapes;   // the type-0 list (+0x8A8C) in list order
    // sparks
    bool sparks_valid = false;
    std::uint8_t spark_statics[0x10] = {};   // 0x4E2A00: mnNumRenderableArrays, mnRenderPlayer, mrMaxMotionBlurTime, mbIsCrash
    std::uint8_t spark_d1e31a20[0x10] = {};  // D_01E31A20
    std::uint32_t cam_index = 0;             // D_00667050: the camera record index
    bool history_valid = false;              // the whole camera history was captured this tick
    std::shared_ptr<const SparkHistory> history;   // D_01E31A30[0]: 18 x CSparkFrameData
    std::shared_ptr<const SparkArrayState> sparks[6];
    // B3NATIVE_SPARKS60: D_0051BAC8, the game dt BeginRender 0x2638C0 used at the tick's render (its half is the
    // in-between frames' build step: sparks.h spark_half_bits)
    bool spark_dt_valid = false;
    float spark_dt = 0.0f;
    // popcorn
    bool popcorn_valid = false;
    std::uint8_t popcorn_params[4 * 0x50] = {};   // CB3PopcornArrayBase::maStandardParams 0x4A4DB0
    std::shared_ptr<const PopcornArrayState> popcorn[4];
    // particles: CB3ParticleArray x 24, the program image, the camera record they are projected with
    bool particles_valid = false;
    bool particle_skip = false;                  // D_004E29E4
    std::shared_ptr<const std::vector<std::uint8_t>> particle_prog;   // vu_game_0046D750 (0x1980 bytes)
    std::shared_ptr<const std::array<std::uint8_t, 0x230>> particle_cam;   // the camera record D_00665EC0 + 0x470 + 0x230 x D_00667050
    std::shared_ptr<const ParticleArrayState> particles[24];
};

struct Camera {
    bool valid = false;
    Mat34 m;                     // RwFrame modelling matrix of the viewport's camera: right (screen left), up, at, pos
    float half_w = 0, half_h = 0;  // CGtViewport +0x48 / +0x4C: view window at distance 1
    float znear = 0, zfar = 0;   // CGtViewport +0x84 / +0x88
    float fov = 0;               // CGtCamera +0x4 (degrees, horizontal: +0x48 = scale * tan(fov / 2))
    float screen[4][4] = {};     // CGtViewport +0x00: the game's own world -> screen matrix (x / z, y / z in 0..1)
    // LOD choice (CB3RaceCar::Draw 0x151A40 [C], CB3TrafficSystem::Draw 0x3078F0 [L]): the CGtCamera position (+0x68 ->
    // +0x20)
    float lod_pos[3] = {};
    float lod_scale = 1.0f;
    float lod_dist[5] = {15, 30, 60, 20, 80};
    // the share of the drawn-only chase camera offset (CAMERA DISTANCE / HEIGHT, View::apply_fov) this tick's game
    // camera takes
    float chase = 1.0f;
    // crashhold.h: the share of the player's own crash cameras (the camera manager's slots 6 / 7) this tick, in step
    // with the game's blends as `chase`; 0 when the camera manager is not captured
    float crash = 0.0f;
};

// A prop off its placement: an entry of the prop manager's dynamic list (0x64A854 +0x1C, CB3Prop {u16 placement, u8
// type, u8 state}) drawn by CB3PropManager::Render at the manager's live copy of its placement (+0x4, 0x40 each)
struct Prop {
    int placement = 0;           // STATIC.DAT +0x48 placement index
    int type = 0;                // prop type (STATIC +0x3C)
    Mat34 m;                     // its CB3InstanceData rows X, Y, Z, T now
    int slot = -1;               // the CB3PropPhysics moving it (physics manager +0xC3900 + 0x780 k)
};

// Crash-mode game data: CB3GameData gWorld+0x125B40 as CB3GameData::Draw 0x14E8C0 reads it [C asm].
struct CrashRampState {
    int type = 0;                // its CB3CrashModeRampStruct +0x40
    float corner[6][3] = {};     // CB3CrashRamp +0x00..+0x50: Prepare's six points, the ones Draw sends
    float m[4][3] = {};          // the struct's matrix (rows X, Y, Z, position)
};
struct CrashPickupState {
    float pos[3] = {};           // its CB3CrashModePickupStruct +0x00 (Draw's lPos)
    int type = 0;                // struct +0x10: the texture index (CB3CrashPickup::Prepare 0x3A17A0 [C matched])
    bool taken = false;          // CB3CrashPickup +0x8: Draw returns at once [C asm 0x3A0B2C]
};
// docs/native-renderer.md: one start / finish line or split checkpoint as CB3SplitTimeCheckpoint::DrawCheckpoint
// 0x15E340 draws it: a vertical B3Im3d quad across the road, centre = the trigger's position + (0, 11, 0), half height
// up x D_004E1568 (5.0), half width side x D_004E156C (10.0), side = normalise(up x the trigger's direction) [C asm].
struct FinishLineState {
    float pos[3] = {};           // CB3PlanarTriggerStruct +0x00
    float dir[3] = {};           // +0x10
    float half_h = 5.0f, half_w = 10.0f;
    int texture = 0;             // 0 "finish" (the line's +0x8), 1 "check" (+0x4) (GLOBAL.TXD)
    std::uint32_t rgba = 0x80404040u;   // the colour x 128 (Draw: (0.5, 0.5, 0.5, 1); splits (0.375, 0.125, 0.125, 1))
};
struct CrashState {
    bool valid = false;          // the capture holds CB3GameData
    std::uint64_t stage = 0;     // CB3GameData +0x558: the loaded stage's directory id in GAMEDATA.BGD
    bool logic = false;          // D_0051BA88 +0x1B4 nonzero: Draw draws pickups and ramps only then [C 0x14E8C0]
    bool ramps_off = false;      // D_00665EA1 nonzero: CB3CrashRamp::Draw returns at once [C asm 0x3A18D8]
    std::vector<CrashRampState> ramps;       // track data +0x3FC of them
    std::vector<CrashPickupState> pickups;   // +0x3F8 slots; the ones Prepare filled (data pointer set)
    float cam_quat[4] = {};      // player 1's camera manager CGtQuatPos (gGame +0x29010) the pickups face
    float cam_pos[3] = {};
    // func_0021C010 0x21C010, right after CB3GameData::Draw: the STATIC +0x28 backdrop group (barriers and arrow signs)
    // entry `barrier_group` (the backdrop block's +0x6D) when the streamed track is on, +0x6D >= 0, D_00665F1E
    int barriers = -1;
    int barrier_group = -1;
    int crash_mode = -1;         // func_00131E40 (IsCrashMode [L E-map]): logic slot 0x98 == 6 or slot 0x9C in 3..5
    // CB3GameData::Draw(0)'s start / finish lines and split checkpoints (finish_known false: an older capture, or a
    // value not decoded; nothing is drawn then)
    bool finish_known = false;
    std::vector<FinishLineState> finish;
};

// An animated track material as the game holds it: CB3TrackMaterial +0x10..+0x1F of an entry of the static track data's
// update list, which CB3StaticTrack::Update 0x3329A0 advances every tick [C asm].
struct AnimMaterial {
    int material = -1;           // its index in the STATIC.DAT material table (the list's s16)
    std::int8_t cur = 0;         // +0x10 current frame
    std::int8_t p12 = 0, p13 = 0;  // +0x12 frame number, +0x13 direction
    float period = 0;            // +0x18
    float t = 0;                 // +0x1C
};

// CB3SunRenderer::SetupCamera 0x24D110's inputs from the main view's camera record (graphics manager +0x470, record 0)
// and the graphics manager's +0
struct SunCam {
    bool valid = false;
    int gm0 = 0;                 // graphics manager +0 (int)
    float pos[3] = {};           // record +0xD0: the camera position (SetupCamera's pos for view 0)
    float m[4][4] = {};          // record +0xE0: CGtMatrix3x4 (rows X, Y, Z, T), TransformPoint -> x / z, y / z in 0..1
    float f200 = 0, f208 = 0, f20C = 0;   // aspect = f200 x f20C x sizeY / sizeX; FOV scale f208 (blob size)
    float size[2] = {};          // +0x218 / +0x21C: screen size in pixels
    float offset[2] = {};        // +0x220 / +0x224: screen offset
};

// The boost radial blur's parameters: func_0030A9D0 (called by CB3OnePlayerStage::Render 0x134A20 on &D_00666090 =
// graphics manager +0x1D0) fills the block through CB3BoostEffectParams::GetRadialBlurParams 0x30ABA0
struct RadialBlurIn {
    bool valid = false;
    float centre[2] = {};        // +0x00 / +0x04: fractions of the view (0.5 = the middle)
    float radius[2] = {};        // +0x08 / +0x0C: the mask's extent (fraction of the half-size buffer's width / height)
    float uv_scale[2] = {};      // +0x10 / +0x14: BlurOut's zoom towards the centre (squared after each of 3 passes)
    float colour = 1;            // +0x18: CopyToScreen RGB x 128
    float amount = 0;            // +0x1C: CopyToScreen alpha x 128 (lerp(0, 1, boost))
    bool flip = false;           // +0x30: SetAlpha's upper half mirrored too (the car's 0x200 / 0x2000 state)
    std::uint32_t texture = 0;   // +0x40: "radialblurmask" (Prepare 0x2FAD90)
    bool on = true;              // D_00665F2A (graphics manager +0x6A): Render returns when 0
    bool crashed = false;        // the view's race car +0x18EA: CB3World::Render skips the radial blur
};

// The post passes (docs/native-renderer.md). CB3World::Render 0x276300 ends with CB3Bloom::Render on D_00666274 + 0x50
// and `UpdateCamera(D_00666274 + 0x60) ? CB3DirectionalBlur::Render : (car +0x18EA == 0 ? CB3RadialBlur::Render)`
struct PostIn {
    bool valid = false;
    // CB3Bloom (+0x220) [C Render 0x2659C0 matched; L FirstDownsample / CopyToScreen / Blend drafts]
    bool bloom_on = false;       // D_00665F28 (graphics manager +0x68): Render returns when 0
    float bloom_threshold = 0;   // +0x0: c = int(255 x it + 0.5), at most 254 (FirstDownsample)
    float bloom_intensity = 0;   // +0x4: CopyToScreen's RGBAQ = int(128 x it) (clamped 255): frame += P x it
    float bloom_feedback = 0;    // +0x8: Blend keeps P x int(118 x it) / 128
    bool bloom_reset = false;    // D_005179E6[idx x 0xBB0] (Render's 2nd bool): Blend writes Q alone
    bool bloom_freeze = false;   // D_0051BA94 != -1 (Render's 1st bool): Blend leaves P as it is
    // CB3DirectionalBlurBase (+0x230), as the last UpdateCamera left it [C Prepare 0x426030 matched; L UpdateCamera
    // draft]
    bool dir_on = false;         // D_00665F2A (graphics manager +0x6A): CB3DirectionalBlur::Render returns when 0
    float dir_point[3] = {};     // +0x00: the camera point 10 m ahead (position + 10 x at)
    float dir_centre[2] = {};    // +0x10 / +0x14: the blur's centre, fractions of the view (often far outside it)
    float dir_zoom[2] = {};      // +0x18 / +0x1C: BlurOut's zoom (BlurIn takes its inverse), squared after each pass
    float dir_amount = 0;        // +0x20: CopyToScreen's FIX = int(128 x it + 0.5); Render needs it >= 1/255
    float dir_time = 0;          // +0x24: D_004F50A0 at that call
    // UpdateCamera's other inputs
    bool inputs = false;
    std::uint32_t flags = 0;     // D_005179C0[idx] +0x0: 0x2000 no crash pulse, 0x400 motion blur without boost
    float boost_1c = 0, boost_20 = 0;   // the player block's CB3BoostEffectParams +0x1C / +0x20 (func_0030A990's terms)
    std::uint8_t boost_on = 0;   // +0x52
    bool has_crash_obj = false;  // player block +0x2430 (a pointer; 0: UpdateCamera returns 0)
    float crash_time = 0;        // its +0x3534
    float now = 0;               // D_004F50A0
    float world_clock = 0;       // D_00522680 (gWorld + 0x20)
    bool split_crash = false;    // CB3World::Render skips the directional blur
    // what CB3World::Render draws this tick (decided from the above; -1 = not decidable: a capture before post1)
    int choice = -1;             // 0 neither, 1 directional, 2 radial
    int branch = -1;             // UpdateCamera's path: 0 returned 0, 1 crash pulse, 2 motion
};

// player 2's view of a 2-player split-screen frame: viewport +0x130's camera (player 1's, Tick::cam, is +0x90's). Valid
// only in split-screen frames (Tick::split).
struct View2In {
    bool valid = false;
    Camera cam;
    // streamed track 1 (gWorld+0x12A514), the units CB3World::Render(1) draws player 2's view from, as Tick's track
    // fields hold track 0's; track_valid only when the capture holds it
    bool track_valid = false;
    bool track_on = false;
    int current_unit = -1;
    int slot_unit[17], slot_kind[17];
    std::uint16_t vis[17] = {};
    std::int8_t backdrops[8];
    int barriers = -1, barrier_group = -1;   // func_0021C010(track 1)'s decision (CrashState's, for view 2)
    int env_unit[17];                        // reflect-tunnel: Tick::env_unit / env_car for view 2
    std::uint32_t env_car = 0;
    // CB3TrafficSystem::Draw(1)'s inputs as Tick's for Draw(0): track 1's safe-area slots and their visibility, and
    // whether player 2's traffic list was captured (Vehicle::listed2 / cull2 hold the per-vehicle results)
    std::uint32_t unit_visible = 0, safe_units = 0;
    bool traffic_lists = false;
    // view 2's post passes, as Tick::post / blur hold view 1's: CB3World::Render(1) opens viewport 2
    PostIn post;
    RadialBlurIn blur;
    // player 2's camera manager's IsPlayerVisible (0x4EE040 + 0x28E00 + 0xBB0; true when not captured)
    bool player_visible = true;
    View2In() { for (int i = 0; i < 17; ++i) slot_unit[i] = slot_kind[i] = env_unit[i] = -1; for (auto& b : backdrops) b = -1; }
};

// Time Attack ghosts, src/b3replay/ghost.h
struct LapState {
    bool valid = false;          // the capture holds those blocks
    bool time_attack = false;    // the stage logic is CB3OfflineBurningLapLogic
    int index = -1;              // +0x14
    int laps = 0;                // +0x2C4
    float time = 0;              // +0x2C8 (seconds)
};
// speedrun.h: view 0's event timing as its CB3Score (race car block gWorld+0x12AD50 + 0x10C0) holds it [C
// CB3Score::Update 0x15B000 (nonmatching, logic complete), IncrementLapCount 0x15A1F0, SetFinished 0x151780 ->
// func_00155A40]
// - the start time (+0x280), 0 until the start signal, updated each racing tick and frozen from the finish (state 3
struct ScoreState {
    bool valid = false;
    std::uint32_t logic = 0;     // the stage logic's vtable (0: none captured)
    int state = -1;              // +0x27C
    int finish = 0;              // +0x8
    float time = 0;              // +0xC (seconds; FLT_MAX after an out)
    int lap = -1;                // +0x14
    int laps_done = 0;           // +0x18
    float lap_times[8] = {};     // +0x1C
    float best_lap = 0;          // +0x3C
    bool wrapped = false;        // +0x2C1
    int laps = 0;                // +0x2C4
    float lap_time = 0;          // +0x2C8
};
// The race car block of view 0 (the player's race car: Vehicle::id) and the Time Attack logic's vtable [L name
// research/retail_data_names.csv, C: the vtable seen in the SINGLE EVENT > TIME ATTACK runs]
constexpr std::uint32_t kPlayerRaceCar = 0x522660u + 0x12AD50u;
constexpr std::uint32_t kBurningLapLogicVtable = 0x4DEBC0u;
constexpr std::uint32_t kFinishCameraState = 0x4E01F0u;

struct Tick {
    std::uint32_t poll = 0, vblank = 0;
    int ticks_per_frame = 1;     // CB3Game +0x2DA84
    Camera cam;
    bool split = false;          // Is2PlayerSplitScreen (*0x51BA88 == 0x51AEC0): two views, view2 player 2's
    View2In view2;
    bool view1_snap = false;     // the capture's copy of view 1's per-vehicle results is this poll's (Vehicle::v1_*)
    SunCam sun;                  // the sun corona's camera inputs
    RadialBlurIn blur;           // the boost radial blur's parameters
    PostIn post;                 // the bloom and the directional blur, the blur choice
    // route fingerprint (STATIC.DAT header in guest memory): file size +0x04, unit count +0x54
    std::uint32_t route_size = 0;
    int route_units = 0;
    // the STATIC.DAT header itself [0, 0x60) and where the game loaded it (*0x64C994); route_by_header tells the route
    // from it as soon as the game has the file (its loading screen), with no camera samples needed
    std::uint32_t route_base = 0;
    bool route_head_ok = false;
    std::array<std::uint8_t, 0x60> route_head{};
    bool track_on = false;       // CB3StreamedTrack +0x44
    int current_unit = -1;       // the camera unit (high block at +0x1C4)
    int slot_unit[17], slot_kind[17];   // +0x7C blocks: unit index, 0 = high / 1 = LOD (-1 = empty)
    std::uint16_t vis[17] = {};  // +0x58: 2 bits per camera (camera 0 = main)
    std::int8_t backdrops[8];    // current unit's high block +0x64
    // reflect-tunnel: what the game draws into the car's env-map cameras 1..3 (RenderBeforeVehicles 0x21C780 [L draft],
    // gated by D_00665F20 = graphics manager +0x60, 1 from Prepare 0x19EBF0 [C matched])
    int env_unit[17];
    std::uint32_t env_car = 0;   // that race car's guest address (Vehicle::id), 0 = none / not captured
    int env_track = -1;          // D_00665F20 (-1 not captured)
    std::vector<Vehicle> vehicles;
    // CB3TrafficSystem::Draw's inputs beyond the vehicles: the streamed track's IsUnitVisibleToMainCamera per safe-area
    // slot (bit k = slot k visible; ForEveryUnitInSafeArea's 9 slots), and the player's traffic list
    std::uint32_t unit_visible = 0, safe_units = 0;
    bool traffic_lists = false;   // the capture holds the lists
    // props (capture version 2): placements not drawn at rest (their per-unit CB3Prop has state 2: dynamised, then gone
    // when its body is released) and the dynamic props drawn at their live matrices
    bool props_valid = false;
    // the stage logic's slot 0xB8 (D_0051BA88 +0x1B4): nonzero = no props in this mode (CB3PropManager::Render returns
    // at once; CB3OfflineRoadRageLogic); -1 = not captured or not a constant-return function
    int props_off = -1;
    // RenderWater's switch: D_00665F1D, -1 if the capture does not hold 0x665F10 (older ones: drawn)
    int water_on = -1;
    std::uint32_t logic_vtable = 0;   // the stage logic's vtable (names: decomp research/retail_data_names.csv)
    std::vector<std::uint16_t> hidden;   // sorted
    std::vector<Prop> props;
    int prop_placements = 0, prop_types = 0, prop_listed = 0;   // manager +0x10, +0x12; CB3Props in the per-unit lists
    CrashState crash;
    // animated track materials: the update list (static track 0x64C990 +4 -> data +0x10, s16[+0x0E]) and each entry's
    // runtime fields, in list order; anim_valid only when the capture holds all of them
    bool anim_valid = false;
    std::vector<AnimMaterial> anim;
    // effects (capture version 3)
    bool effects_valid = false;
    bool shadows_on = false;     // D_00665F27: RenderShadows returns when 0
    bool effects_on = false;     // D_00665F2C: RenderPreFogEffects (skid marks) returns when 0
    bool player_visible = true;  // CB3PlayerCameraManager::IsPlayerVisible 0x2E7340 of view 0, from its captured inputs
    // finishcam.h: the vtable of view 0's player camera manager's current state (its CGtFSM's +0x4 state, vtable at the
    // state's +0xC [L CGtFSM layout, include/b3/classes/CGtFSM.h]); 0 when not captured.
    std::uint32_t cam_state = 0;
    float shadow_k = 3.3333333f; // krShadowDarkness D_004E0FC0
    float now = 0;               // gWorld+0x20 (the VU program's time, CB3TrailRenderer::BeginRender); every version
    std::uint32_t trail_vu[5][12] = {};  // D_01E865E0: the per-type VU1 parameter rows (VU 0x3F0..0x3F2)
    std::uint32_t trail_alpha[5] = {};   // mgaDefaultParams +0x20: ALPHA_1 selectors (low byte), FIX (top byte)
    char trail_name[5][16] = {};         // mgaDefaultParams +0x0: texture name ("fxskid")
    std::uint32_t trail_cam[10][4] = {}; // camera record 0 (graphics manager +0x470) +0x120: the VU block BeginRender
                                         // uploads to 1014..1023 (only the VU reference check uses it)
    std::vector<std::shared_ptr<const TrailEmitter>> trails;   // every listed emitter, by type then list order
    CoronaInputs coronas;        // ; the vehicles' parts are in Vehicle::corona
    ContactFx contact;           // scrapes, sparks, popcorn
    // HUD / 2D: the Gt2d call stream of the frame drawn before this poll (shared while unchanged); null when the
    // capture has no HUD region (or B3PORT_SCENE_HUD=0)
    std::shared_ptr<const HudFrame> hud;
    std::shared_ptr<const HostSettings> host_settings;   // our PC settings record (null: none captured)
    std::shared_ptr<const HostFonts> host_fonts;         // the game's 2D fonts (null: none captured)
    bool host_hold = false;                              // the display holds the previous tick's picture
    std::uint8_t skip_hint = 0;                          // the video skip hint's opacity
    HostRaceTime race_time;                              // the race's DAY / NIGHT and the track page's label (hud.h)
    HostPaintSel paint_sel;                              // the PAINT prompt on SELECT CAR (hud.h)
    std::shared_ptr<const HostCarousel> carousel;        // the carousel slots whose model is not their picture's
    std::uint8_t replay = 0;                             // the race replay's state (hud.h host_replay_decode)
    HostElimTimer elim_timer;                            // TIMED ELIMINATION's countdown (hud.h)
    HostGear gear;                                       // the manual gearbox's gear (hud.h)
    std::shared_ptr<const b3live::MenuRecord> menu;      // the game's menus on screen
    std::shared_ptr<const b3mod::OverlayList> mod_overlay;   // the code mods' 2D (codemod.h 'HMO1'; null: none captured)
    // the front end's car (CB3World::RenderFrontEnd's, FECAR events): its guest address, 0 none; the vehicle itself is
    // in `vehicles` (a race car; drawn with the camera above, viewport 1)
    std::uint32_t fe_car = 0;
    std::int8_t fe_player = -1;  // whose car it is on the car select page (0 / 1; -1 another page: player 1's)
    // the car is the CAR VIEWER's (its FECAR index 0x100 + the background colour 0..14), -1 not
    std::int8_t fe_viewer = -1;
    // garagecam.h: the live view's turn of the car page's camera round the car at this tick (yaw, pitch; radians), 0 0
    // without the player's input (the game's camera as it is)
    float fe_orbit[2] = {0.0f, 0.0f};
    // orbitcam.h: each player's look offsets of the race chase camera at this tick (yaw, pitch; radians; [0] view 0,
    // [1] view 2), 0 0 without the player's input (the game's camera as it is)
    float race_orbit[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    // orbitcam.h: each view's eased distance the walls leave the eye (m from 1 m above the car; -1 none)
    float race_wall[2] = {-1.0f, -1.0f};
    // finishcam.h: view 0's finish camera at this tick (on: the frame drawn from eye towards look, the view window
    // `zoom` times the game's; shot: the set-piece shot, a cut when it changes)
    struct FinishCamTick { bool on = false; int shot = -1; float eye[3] = {}, look[3] = {}; float zoom = 1.0f; } finish_cam;
    // replaycams.h: the replay viewer's camera for view 0 (on: an angle of ours this tick; cut: changes where the view
    // jumps, a TV point placed again, another car or angle, so a frame never blends across it) half_w / half_h
    struct ReplayCamTick { bool on = false; std::uint32_t cut = 0; float eye[3] = {}, look[3] = {}; float zoom = 1.0f, half_w = 0, half_h = 0; } replay_cam;
    // orbitcam.h ChaseRoll: each view's chase camera roll at this tick (degrees, the chase share applied; 0 with CAMERA
    // ROLL off)
    float race_roll[2] = {0.0f, 0.0f};
    LapState lap;                // view 0's lap (Time Attack ghosts)
    ScoreState score;            // view 0's event timing (the speedrun timer)
    Tick() { for (int i = 0; i < 17; ++i) slot_unit[i] = slot_kind[i] = env_unit[i] = -1; for (auto& b : backdrops) b = -1; }
};

struct Segment { std::size_t first = 0, last = 0; std::uint32_t route_size = 0; int route_units = 0; };

// The sparse guest memory image a reader rebuilds from the capture's runs (16-byte blocks; 4 KB pages).
class Image {
public:
    Image();
    ~Image();
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    void clear();
    void write(std::uint32_t a, const std::uint8_t* p, std::uint32_t n);   // n a multiple of 16, a 16-aligned
    // true if every byte of [a, a+n) was captured (on a failure `out` holds the bytes before the first missing block)
    bool read(std::uint32_t a, void* out, std::uint32_t n) const {
        if (const std::uint8_t* b = block(a, n)) { std::memcpy(out, b, n); return true; }
        return read_slow(a, out, n);
    }
    bool has(std::uint32_t a, std::uint32_t n) const { return block(a, n) ? true : has_slow(a, n); }
    // a field inside one 16-byte block of guest RAM is decided inline from the flat page table (a missing page or block
    // reads 0, as the read below gives); anything else takes the general read
    std::uint32_t u32(std::uint32_t a) const { std::uint32_t v = 0; small(a, &v, 4); return v; }
    std::uint16_t u16(std::uint32_t a) const { std::uint16_t v = 0; small(a, &v, 2); return v; }
    std::uint8_t u8(std::uint32_t a) const { std::uint8_t v = 0; small(a, &v, 1); return v; }
    float f32(std::uint32_t a) const { float v = 0; small(a, &v, 4); return v; }
    bool mat(std::uint32_t a, Mat34& m) const;   // a CGtMatrix3x4 / RwMatrix: four 16-byte rows, w lanes ignored
    static constexpr std::uint32_t kPageBytes = 0x1000, kFlatEnd = 0x02000000;
    struct PageData { std::uint8_t bytes[kPageBytes]; std::uint8_t valid[kPageBytes / 16]; std::uint32_t gen; };
    // write generations. stamp() returns a stamp S; a range is unchanged_since(S) when no write touched any of its
    // pages after that stamp and the image was not cleared since
    std::uint32_t stamp() const { return gen_++; }
    std::uint32_t clears() const { return clears_; }
    bool unchanged_since(std::uint32_t a, std::uint32_t n, std::uint32_t stamp) const;
private:
    mutable std::uint32_t gen_ = 1;   // writes stamp their pages with it
    std::uint32_t clears_ = 0;
    struct Pages;
    Pages* p_;
    PageData* const* flat_ = nullptr;   // p_'s flat table (guest RAM below kFlatEnd), for the inline paths
    // [a, a+n) inside one captured 16-byte block of guest RAM: its bytes (n >= 1); else null (the general path decides)
    const std::uint8_t* block(std::uint32_t a, std::uint32_t n) const {
        if (b3feedmark::split_on()) { ++b3feedmark::g_reads; b3feedmark::g_read_bytes += n; }
        if (a >= kFlatEnd || n == 0 || (a & 15) + n > 16) return nullptr;
        const PageData* pg = flat_[a >> 12];
        return pg && pg->valid[(a & 0xFFF) >> 4] ? pg->bytes + (a & 0xFFF) : nullptr;
    }
    // read(a, out, n) for n <= 4 (a value initialised to 0 by the caller): inside one block of guest RAM, the block's
    // bytes or nothing (exactly read()'s result there: a missing page or block copies none)
    void small(std::uint32_t a, void* out, std::uint32_t n) const {
        if (a < kFlatEnd && (a & 15) + n <= 16) {
            if (b3feedmark::split_on()) { ++b3feedmark::g_reads; b3feedmark::g_read_bytes += n; }
            const PageData* pg = flat_[a >> 12];
            if (pg && pg->valid[(a & 0xFFF) >> 4]) std::memcpy(out, pg->bytes + (a & 0xFFF), n);
            return;
        }
        if (!read_slow(a, out, n)) std::memset(out, 0, n);   // a failed read gives 0 (not the bytes before the gap)
    }
    bool read_slow(std::uint32_t a, void* out, std::uint32_t n) const;
    bool has_slow(std::uint32_t a, std::uint32_t n) const;
};

// the heap bytes every Image's pages hold together (B3NATIVE_MEM_LOG's line)
std::size_t image_heap_bytes();

using ModelHead = std::array<std::uint8_t, 0x70>;

// A tick counts for a race segment: track on, a camera, a route, the camera's unit and at least one race car.
std::string route_by_header(const std::string& game, const Tick& t);
bool race_tick(const Tick& t);

// the front-end segments of `ticks`: maximal runs outside `race` whose ticks hold a HUD frame, at least
// kMinFrontEndTicks long. Capture::load fills Capture::fe_segments with it; the live viewer cuts its own.
constexpr std::size_t kMinFrontEndTicks = 30;
std::vector<Segment> frontend_segments(const std::vector<Tick>& ticks, const std::vector<Segment>& race);

struct Capture {
    std::vector<Tick> ticks;
    std::map<std::uint32_t, ModelHead> models;           // vehicle data header by guest address (the last one seen)
    std::map<std::uint32_t, std::string> model_raster;   // its atlas raster's name (raster +0xA8)
    std::vector<ModelHead> heads;                        // every distinct header seen (Vehicle::model indexes it)
    std::map<ModelHead, int> head_index;
    std::vector<Segment> segments;   // runs of ticks with a race on one route (track on, a camera, vehicles)
    // docs/native-renderer.md: the front end's stretches, the runs of ticks between (and around) the race segments that
    // hold a HUD / 2D frame (menus, event select, loading screens, results after the race view ends)
    std::vector<Segment> fe_segments;
    std::uint64_t runs = 0, bytes = 0;
    std::uint32_t version = 0;
    // skid marks: CB3TrailSystem::mgaDefaultParams 0x49FFF0 (texture name +0x0, ALPHA / FIX word +0x20)
    std::string trail_texture[5];
    std::uint32_t trail_alpha[5] = {};
    std::map<std::uint32_t, std::shared_ptr<const TrailEmitter>> trail_last;   // decode: the last copy per emitter
    // coronas: the static constants, and the last copy of each vehicle data's tables / the traffic-light list
    std::shared_ptr<const CoronaConsts> corona_k;
    std::map<std::uint32_t, std::shared_ptr<const CoronaTables>> corona_last;
    std::shared_ptr<const std::vector<CoronaTables::Light>> tl_last;
    // contact effects: the last copy of each scrape emitter, spark / popcorn array and the camera history
    std::map<std::uint32_t, std::shared_ptr<const ScrapeEmitter>> scrape_last;
    std::shared_ptr<const SparkArrayState> spark_last[6];
    std::shared_ptr<const PopcornArrayState> popcorn_last[4];
    std::shared_ptr<const ParticleArrayState> particle_last[24];
    std::shared_ptr<const std::vector<std::uint8_t>> particle_prog_last;
    std::shared_ptr<const std::array<std::uint8_t, 0x230>> particle_cam_last;
    std::shared_ptr<const SparkHistory> history_last;
    // props check: dynamic-list props whose CB3PropPhysics +0x204 points at the manager's copy of their placement
    std::uint64_t prop_body_checked = 0, prop_body_mismatch = 0;
    // HUD: the decoder and its textures (guest rasters decoded from the image on first use)
    HudDecoder hud;
    std::shared_ptr<const HudFrame> hud_last;
    std::shared_ptr<const HostSettings> host_settings_last;
    std::shared_ptr<const HostFonts> host_fonts_last;
    std::shared_ptr<const b3live::MenuRecord> menu_last;
    std::shared_ptr<const HostCarousel> carousel_last;
    std::shared_ptr<const b3mod::OverlayList> mod_overlay_last;
    // decode's working state (no values of their own): the models / corona tables already noted in this decode (by
    // vehicle data address), a reused read buffer, the HUD anchors, the last tick's vehicle count (reserve)
    std::vector<std::pair<std::uint32_t, int>> model_seen_;
    std::vector<std::pair<std::uint32_t, std::shared_ptr<const CoronaTables>>> corona_seen_;
    std::vector<std::uint8_t> scratch_;
    std::vector<HudAnchorRef> refs_;
    std::size_t vehicles_last_ = 0;
    // B3_FEED_FAST, default on: the contact effects' large arrays (spark / popcorn / particle records, the particle
    // program) taken from the last copy when the image's pages under them were not written since that copy was read
    struct RangeMemo { std::uint32_t addr = 0, size = 0, stamp = 0, clears = ~0u; };
    RangeMemo spark_memo_[6][10];      // dma[2], rec[2][4]
    RangeMemo popcorn_memo_[4];
    RangeMemo particle_memo_[24][2];
    RangeMemo prog_memo_;
    std::uint64_t memo_arrays = 0, memo_hits = 0, memo_checked = 0, memo_differ = 0;
    // fill_gaps = false keeps every tick as decoded (no segment gap filling; for comparing with the live feed).
    bool load(const std::string& path, std::string* why, bool fill_gaps = true, std::uint32_t poll_from = 0,
              std::uint32_t poll_to = 0xFFFFFFFFu);
    // One record as the file holds it ('TICK', poll, vblank, run count, runs) applied to `im`, then the tick decoded
    // from `im` (the live feed, b3replay --live). False if the record is malformed (the image is then incomplete).
    bool apply_record(Image& im, const std::uint8_t* rec, std::size_t n, Tick& out);
    void decode(const Image& im, Tick& t);
};

// True if two decoded ticks hold the same values (vehicle models compared by their header bytes); else `what` names the
// first difference.
bool same_tick(const Tick& a, const Capture& ca, const Tick& b, const Capture& cb, std::string* what);

// The game's LOD for a vehicle seen from `cam` (EVehicleLOD 0 lowest .. 3 highest): race cars LOD 3 / 2 / 1 / 0 when
// crashed vehicles 2 / 1 / 0 at <= 20 / 80 x +0x90 (CB3TrafficSystem::Draw 0x3078F0 [L draft from the asm]).
// |car - camera| <= 15 / 30 / 60 x viewport +0x90 (strict > tests: CB3RaceCar::Draw 0x151A40 [C matched]); traffic and
int game_lod(const Camera& cam, const Vehicle& v);

// CB3TrafficSystem::Draw 0x3078F0's choice of the traffic and crashed vehicles it renders [L draft from the asm; tests
// and constants C asm]
void game_draws(Tick& t);

}  // namespace b3replay

#endif
