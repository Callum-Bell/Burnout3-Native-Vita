// Cars drawn the game's way (docs/native-renderer.md): the car files in part space, the textures of the renderer's
// register slots, and CB3VehicleRenderer::RenderVehicle 0x21E6F0's draw order and per-part / per-mesh constants
#ifndef B3VIEW_CARSCENE_H
#define B3VIEW_CARSCENE_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "b3asset/enviro.h"
#include "b3gfx/b3gfx.h"
#include "scene.h"

namespace b3view {

// A CGtMatrix3x4 as the game stores it: rows right, up, at, pos (row-vector convention: p' = x R + y U + z A + P).
struct RowMat {
    float r[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 0}};
};
RowMat row_mul(const RowMat& a, const RowMat& b);  // apply a, then b

// The R&H irradiance matrix of 9 SH coefficients (order L00, L1-1, L10, L11, L2-2, L2-1, L20, L21, L22; VU0 0x47F6D0 [C
// docs/car-shading.md ]), column-major, and E(n) = (n,1) M (n,1)^T for a world normal.
void car_sh_matrix(const float sh[9], float out[16]);
float car_irradiance(const float sh[9], const float n[3]);

// Textures of the vehicle renderer's register slots 1..4 (material byte 3): CB3GraphicsManagerBase::Prepare 0x19EBF0
// finds "UnbrokenGlass", "CrackedGlass", "SmashedGlass"
// 0x220540 copies to the renderer's slots 1..4 (D_00666290..D_006662C0 -> +0x30..+0x60) [C]. Slot 0 is the car's
// atlas with its paint palette (SetTexture 0x21FF60). Plus the env map's sky (the route's backdrop) and sun.
struct CarGlobals {
    b3gfx::TextureId slot[5] = {b3gfx::kNone, b3gfx::kNone, b3gfx::kNone, b3gfx::kNone, b3gfx::kNone};
    b3gfx::TextureId env_sky = b3gfx::kNone;
    bool env_frame_units = false;   // fe2: env_sky holds frame units (a baked map, as the GS env map)
    float sun_colour[4] = {0, 0, 0, 0};
    std::uint32_t env_world = b3gfx::kNone;   // reflect-tunnel: this frame's world env map (Device::render_env), kNone
};
// Slots 1..4 from <game>/DATA/GLOBAL.TXD. False (with a reason) if the file or a texture is missing.
bool load_car_globals(b3gfx::Device& dev, const std::string& game, CarGlobals& out, std::string* why);
// load_car_globals in two halves. decode_car_globals (no device: any thread) decodes slots 1..4 from the file's bytes
// in order and returns how many it got (4: all; else `why` says what is missing)
int decode_car_globals(const std::vector<std::uint8_t>& global_txd, b3asset::DecodedRaster (&slots)[5], std::string* why);
// `ready` (5, slot 0 unused; null: none) the slots' CPU halves made ahead (Device::prepare_texture)
void upload_car_globals(b3gfx::Device& dev, const b3asset::DecodedRaster (&slots)[5], int n, CarGlobals& out,
                        const b3gfx::Device::PreparedTex* ready = nullptr);
// The env map's sky and sun from a route's ENVIRO.DAT (Scene::enviro after add_enviro).
void set_car_environment(b3gfx::Device& dev, const b3asset::Enviro& env, CarGlobals& out);

// One car file at one LOD, every list in part space (b3asset::CarOptions::bake_frames = false).
struct CarModel {
    Scene scene;                   // items parallel to scene.model.draws
    struct Draw { int list = -1, entry = -1, glass_entry = -1; std::uint32_t material = 0, colour = 0; };
    std::vector<Draw> draws;
    int lod = -1;                  // the LOD block used
    int nwheel = 0, npanel = 0;
    RowMat wheel_frame[8], panel_frame[8];  // file frames +0xB80 / +0xD00 (traffic draws its parts there)
    float radius = 0;              // vehicle data +0x18 (wheel radius scale [L])
    // draws' indices per list (0..16), ascending (the order of `draws`); add_car_draws walks these instead of every
    // draw per part.
    std::vector<int> list_draws[17];
    bool indexed = false;
};
// RenderVehicle's LOD fallback: the requested block, else the next one up to 4, else down [L draft 0x21E6F0].
int car_lod_block(const std::vector<std::uint8_t>& file, int lod);
bool load_car_model(b3gfx::Device& dev, const std::vector<std::uint8_t>& file, int palette, int lod, CarModel& out,
                    std::string* why);
// load_car_model in two halves. decode_car_model (no device: any thread) reads the model of LOD `lod` (the block used
// into `block`, -1: none)
bool decode_car_model(const std::vector<std::uint8_t>& file, int palette, int lod, b3asset::Model& m, int& block, std::string* why);
bool build_car_model(b3gfx::Device& dev, const std::vector<std::uint8_t>& file, int block, b3asset::Model&& m, CarModel& out,
                     std::string* why, std::vector<ReadyTexture>* ready = nullptr);

// What RenderVehicle reads for one vehicle (world space).
struct CarPose {
    RowMat main, body;             // EssentialParams +0x00 and the tilted body matrix
    bool parts = false;            // VehicleParams present (race cars, crashed vehicles); else file frames (traffic)
    int nbit = 0, nwheel = 0;
    RowMat bit[7], wheel[6];       // world matrices (state applied)
    std::int8_t bit_state[7] = {};
    float wheel_speed[6] = {};
    float sh[9] = {};
    float shininess = 1.0f, lighting = 1.0f;  // BeginRenderingSingleVehicle's f0 / f1 (car_shading_scales)
    std::uint16_t lit = 0;         // EssentialParams +0x58 & 0xFC
    float tail = -1.0f, brake = 0; // the rear lamps' tail and brake levels (tail < 0: the game's)
    std::uint8_t glass = 0;        // VehicleParams +0x1014
    // Damage deformation: RenderVehicle draws the body through RenderDeformedObject with the 8 zone matrices at
    // VehicleParams +0x500 while +0x101B, panel p with the 2 at +0x900 + 0x80 p while +0x101C[p] [C draft 0x21E6F0]
    bool deformed = false;
    RowMat zone[8];
    bool bit_deformed[7] = {};
    RowMat bit_zone[7][2];
    // the payload objects RenderVehicle draws (vehicle data +0x16C0 set): C list pay_list[i] at pay[i] (world)
    static constexpr int kMaxPayload = 32;   // (the flatbed, PVEH/HEVY/CAR27.BTV: 8 variants of up to 19)
    int npay = 0;
    std::int8_t pay_list[kMaxPayload] = {};
    RowMat pay[kMaxPayload];
};

// CB3TrafficSystem::Draw 0x3078F0's VehicleParams for a traffic vehicle [L draft, C asm: angles +0x128 / +0x130, speed
// +0xC4, axes kXAxisVector / kYAxisVector, CreateRotationMatrixOnPrincipalAxis 0x3090A0]
void traffic_parts(const CarModel& car, float spin, float steer, const float spin_axis[3], const float steer_axis[3],
                   float speed, CarPose& pose);
// RenderVehicle's damage / explosion scales [C draft 0x21E6F0, constants D_004E0E94 0.6, D_004E0C50 0.4, D_004E0E24
// 0.1]: deformed: shininess = 1 - 0.6 damage
void car_shading_scales(bool deformed, float damage, bool exploded, float t, float& shininess, float& lighting);
// B3NATIVE_CAR_LEAN; view.cpp vehicle_draws: a reused pose made ready for the next vehicle: every scalar, flag, count
// and small array as a fresh CarPose has it
void pose_reset(CarPose& p);

// the kCar draws' CarParams, reused frame to frame (no make_shared of ~740 bytes per car draw).
class CarParamsPool {
public:
    std::shared_ptr<b3gfx::CarParams> take(const b3gfx::CarParams* init);
    // B3_CAR_TAKE_FILL, default 1: take(init) for a caller that then writes sh, light and the first `nz` zone matrices
    // itself: those are not copied from init (the rest is), so the slot ends up the same after the caller's writes
    std::shared_ptr<b3gfx::CarParams> take_fill(const b3gfx::CarParams* init, int nz);
    // a free slot as it is (slot()), for a caller that writes every field (car_draws_from_tab's lean fill); the next
    // slot's lines prefetched. take_fill's settings (B3_CAR_TAKE_FILL, B3_CAR_ZONE_SKIP) for that caller's choice
    std::shared_ptr<b3gfx::CarParams> take_raw();
    static bool fill_on();
    static bool zone_skip();
    // car_mut() for a draw whose CarParams is a pool slot held by the pool and that draw alone: written in place
    // (car_mut would copy it first: the same values); anything else through car_mut()
    static b3gfx::CarParams& mut(b3gfx::DrawItem& d) {
        if (d.car_.use_count() == 2 && std::get_deleter<Deleter>(d.car_)) return *d.car_;
        return d.car_mut();
    }
private:
    struct Deleter { void operator()(b3gfx::CarParams* p) const { delete p; } };   // marks the pool's slots
    std::shared_ptr<b3gfx::CarParams> slot();   // a slot no draw item holds (its old values)
    std::vector<std::shared_ptr<b3gfx::CarParams>> slots_;
    std::size_t next_ = 0;
};

// RenderVehicle's draws for `pose`, appended to `out` in the game's order: body meshes with mask & 0xFF, the panels far
// to near (mask 0x3FF, lit with the body's SH matrix), the body's glass (mask 0x300)
// |speed| > 25 / > 50, mask 0x3FF). `eye` / `cam_up`: the render camera; `lod_eye`: CGtCamera +0x20 (panel sort).
struct CarDrawExtra { int reflect_mode = 1; float strength = 0.0f; float fade = 1.0f; };
// add_car_draws' walk of one car at one instant, as a table (no draw items, no CarParams held)
struct CarTab {
    struct Part { int list = 0; std::uint16_t mask = 0; int nz = 0; std::uint32_t first = 0, count = 0; };
    struct Draw { std::uint32_t item = 0, owner = 0, group = 0; b3gfx::TextureId texture = b3gfx::kNone; };
    struct Group {
        float base[4], full[4], env_colour[4], fix, reflect;
        bool alpha_as, env_frame_units;
        int env_mode;
        std::uint32_t env_texture;
    };
    std::vector<Part> parts;
    std::vector<Draw> draws;
    std::vector<Group> groups;
    float shininess = 0, lighting = 0, strength = 0;
    std::uint16_t lit = 0;
    std::uint8_t glass = 0;
    int reflect_mode = 1;
    const CarGlobals* g = nullptr;
    // view.h cartab_keep: a table kept from one tick to the next: the model it was walked on and the globals' values
    // its textures / env fields came from
    const CarModel* model = nullptr;
    b3gfx::TextureId g_slot[5] = {b3gfx::kNone, b3gfx::kNone, b3gfx::kNone, b3gfx::kNone, b3gfx::kNone};
    b3gfx::TextureId g_env = b3gfx::kNone;
    bool g_fu = false;
    void clear() { parts.clear(); draws.clear(); groups.clear(); }
};
// `tab` (optional): the walk recorded (cleared first) as the draws are made
void add_car_draws(const CarModel& car, const CarGlobals& g, const CarPose& pose, const float eye[3],
                   const float lod_eye[3], std::vector<b3gfx::DrawItem>& out, CarParamsPool* pool = nullptr,
                   const CarDrawExtra* extra = nullptr, CarTab* tab = nullptr);
// view.h sixty_cartab: add_car_draws' draws for `pose` / `eye` / `lod_eye` / `extra` made from the table of another
// instant of the same tick (the same model, LOD, globals)
bool car_draws_from_tab(const CarModel& car, const CarGlobals& g, const CarPose& pose, const float eye[3], const float lod_eye[3],
                        const CarTab& tab, std::vector<b3gfx::DrawItem>& out, CarParamsPool& pool, const CarDrawExtra& extra,
                        int* why = nullptr, bool lean = false);   // (why: 1 the inputs, 2 the walk)
// two car draw lists the same item by item (every DrawItem field; the CarParams by value, zone[] while zones > 0; the
// sharing of CarParams between draws by position)
bool car_draws_same(const b3gfx::DrawItem* a, const b3gfx::DrawItem* b, std::size_t n);
// DT-CUT C1 =2: car_draws_same and every other CarParams field (paint*, rp_vehicle, paint_ref, paint_mask; zone[] all 8
// while zones > 0)
bool car_draws_same_full(const b3gfx::DrawItem* a, const b3gfx::DrawItem* b, std::size_t n);
// view.h sixty_patch: `items[0, n)` are add_car_draws' draws of this car made at another instant of the same tick (the
// same model, LOD, pool and extra but its fade)
bool patch_car_draws(const CarModel& car, const CarPose& pose, const float eye[3], const float lod_eye[3], b3gfx::DrawItem* items,
                     std::size_t n, CarParamsPool& pool, const CarDrawExtra& extra);

}  // namespace b3view

#endif
