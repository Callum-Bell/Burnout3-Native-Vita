#include "carscene.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "b3asset/car.h"
#include "b3asset/carshade.h"
#include "b3asset/export.h"
#include "b3asset/raster.h"

namespace b3view {

RowMat row_mul(const RowMat& a, const RowMat& b) {
    RowMat o;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 3; ++j)
            o.r[i][j] = a.r[i][0] * b.r[0][j] + a.r[i][1] * b.r[1][j] + a.r[i][2] * b.r[2][j] + (i == 3 ? b.r[3][j] : 0.0f);
    return o;
}

namespace {

void to_colmajor(const RowMat& m, float out[16]) {
    for (int c = 0; c < 4; ++c) {
        for (int k = 0; k < 3; ++k) out[c * 4 + k] = m.r[c][k];
        out[c * 4 + 3] = c == 3 ? 1.0f : 0.0f;
    }
}

RowMat file_mat(const std::vector<std::uint8_t>& f, std::size_t at) {
    RowMat m;
    if (at + 64 > f.size()) return m;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 3; ++j) std::memcpy(&m.r[i][j], f.data() + at + 16 * std::size_t(i) + 4 * std::size_t(j), 4);
    return m;
}

std::uint32_t file_u32(const std::vector<std::uint8_t>& f, std::size_t at) {
    std::uint32_t v = 0;
    if (at + 4 <= f.size()) std::memcpy(&v, f.data() + at, 4);
    return v;
}

int list_index(const std::string& part) {
    if (part.size() < 2) return -1;
    const int k = part[1] - '0';
    if (k < 0 || k > 9) return -1;
    if (part[0] == 'L') return 0;
    if (part[0] == 'A') return 1 + k;
    if (part[0] == 'B') return 7 + k;
    if (part[0] == 'C' && k <= 7) return 10 + k;   // the payload objects
    return -1;
}

b3gfx::TextureId upload(b3gfx::Device& dev, const b3asset::DecodedRaster& r) {
    return upload_texture(dev, r.levels, r.original);   // and its original
}

}  // namespace

void car_sh_matrix(const float L[9], float o[16]) {
    float w[4][4];
    b3asset::car_irradiance_matrix(L, w);
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) o[c * 4 + r] = w[r][c];
}

float car_irradiance(const float sh[9], const float n[3]) {
    float m[16];
    car_sh_matrix(sh, m);
    const float v[4] = {n[0], n[1], n[2], 1.0f};
    float e = 0;
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) e += v[r] * m[c * 4 + r] * v[c];
    return e;
}

bool load_car_globals(b3gfx::Device& dev, const std::string& game, CarGlobals& out, std::string* why) {
    std::vector<std::uint8_t> txd;
    if (!b3asset::read_file(game + "/DATA/GLOBAL.TXD", txd)) { if (why) *why = "cannot read " + game + "/DATA/GLOBAL.TXD"; return false; }
    b3asset::DecodedRaster slots[5];
    const int n = decode_car_globals(txd, slots, why);
    upload_car_globals(dev, slots, n, out);
    return n == 4;
}

int decode_car_globals(const std::vector<std::uint8_t>& txd, b3asset::DecodedRaster (&slots)[5], std::string* why) {
    const char* names[5] = {nullptr, "VehicleUnderside", "UnbrokenGlass", "CrackedGlass", "SmashedGlass"};
    for (int s = 1; s < 5; ++s) {
        b3asset::GsMemory gs;
        if (!b3asset::find_txd_raster(b3asset::Bytes{txd.data(), txd.size()}, names[s], gs, slots[s])) {
            if (why) *why = std::string("GLOBAL.TXD has no ") + names[s];
            return s - 1;
        }
    }
    return 4;
}

void upload_car_globals(b3gfx::Device& dev, const b3asset::DecodedRaster (&slots)[5], int n, CarGlobals& out, const b3gfx::Device::PreparedTex* ready) {
    for (int s = 1; s <= n && s < 5; ++s) out.slot[s] = ready && ready[s] ? dev.create_prepared(ready[s]) : upload(dev, slots[s]);
}

void set_car_environment(b3gfx::Device& dev, const b3asset::Enviro& env, CarGlobals& out) {
    out.env_sky = upload_backdrop(dev, env, env.to_sun);   // and the original gradient's
    // the env map's sun blob [G colour: RenderBlob's sun colour x 128 MODULATE = the colour in frame units]
    for (int k = 0; k < 3; ++k) out.sun_colour[k] = env.sun_colour[k];
    out.sun_colour[3] = env.sun_corona.levels.empty() ? 0.0f : 1.0f;   // Prepare skips the sun without +0xA4 [C]
}

int car_lod_block(const std::vector<std::uint8_t>& f, int lod) {
    lod = std::clamp(lod, 0, 4);
    int l = lod;
    while (l < 4 && !file_u32(f, 0x4C + 4 * std::size_t(l))) ++l;
    while (l > 0 && !file_u32(f, 0x4C + 4 * std::size_t(l))) --l;
    return file_u32(f, 0x4C + 4 * std::size_t(l)) ? l : -1;
}

bool decode_car_model(const std::vector<std::uint8_t>& f, int palette, int lod, b3asset::Model& m, int& block, std::string* why) {
    block = car_lod_block(f, lod);
    if (block < 0) { if (why) *why = "no LOD block"; return false; }
    b3asset::GsMemory gs;
    b3asset::CarOptions co;
    co.lod = block;
    co.palette = palette;
    co.bake_frames = false;
    return b3asset::read_car(b3asset::Bytes{f.data(), f.size()}, co, gs, m, why);
}

bool load_car_model(b3gfx::Device& dev, const std::vector<std::uint8_t>& f, int palette, int lod, CarModel& out,
                    std::string* why) {
    out = CarModel{};
    b3asset::Model m;
    int block = -1;
    const bool ok = decode_car_model(f, palette, lod, m, block, why);
    out.lod = block;
    if (!ok) return false;
    return build_car_model(dev, f, block, std::move(m), out, why);
}

bool build_car_model(b3gfx::Device& dev, const std::vector<std::uint8_t>& f, int block, b3asset::Model&& m, CarModel& out, std::string* why,
                     std::vector<ReadyTexture>* ready) {
    out = CarModel{};
    out.lod = block;
    bool built = false;
    {
        b3gfx::CarAtlasScope car_atlas;   // (PAINT-TEX: the car's textures; GXM B3VITA_GPU_CARP8)
        built = build_scene(dev, std::move(m), false, out.scene, why, nullptr, {}, {}, ready);
    }
    if (!built) return false;
    for (std::size_t i = 0; i < out.scene.model.draws.size(); ++i) {
        const auto& d = out.scene.model.draws[i];
        out.draws.push_back({list_index(d.part), d.entry, d.glass_entry, d.material, d.colour});
        b3gfx::DrawItem& it = out.scene.items[i];
        it.shading = b3gfx::Shading::kCar;
        it.blend = b3gfx::Blend::kOpaque;
        if (const int l = out.draws.back().list; l >= 0 && l < 17) out.list_draws[l].push_back(int(i));
    }
    out.indexed = out.draws.size() == out.scene.items.size();   // add_car_draws' per-list walk
    out.npanel = std::min<int>(8, f.size() > 0x0C ? f[0x0C] : 0);
    out.nwheel = std::min<int>(8, f.size() > 0x0D ? f[0x0D] : 0);
    for (int k = 0; k < out.npanel; ++k) out.panel_frame[k] = file_mat(f, 0xD00 + 64 * std::size_t(k));
    for (int k = 0; k < out.nwheel; ++k) out.wheel_frame[k] = file_mat(f, 0xB80 + 64 * std::size_t(k));
    if (f.size() >= 0x1C) std::memcpy(&out.radius, f.data() + 0x18, 4);
    return true;
}

namespace {
// CreateRotationMatrixOnPrincipalAxis(axis, angle) 0x3090A0 [L DNAT name; body C from the asm, the same rows as
// RenderVehicle's CreateRotationMatrixOnPrincipleAxisWithoutSinCos with sin / cos of the angle]
RowMat axis_rotation(const float a[3], float angle) {
    const float s = std::sin(angle), c = std::cos(angle);
    float t[3], as[3];
    for (int k = 0; k < 3; ++k) { t[k] = (1.0f - a[k]) * (1.0f - c); as[k] = a[k] * s; }
    RowMat m;
    m.r[0][0] = 1.0f - t[0]; m.r[0][1] = as[2];       m.r[0][2] = -as[1];
    m.r[1][0] = -as[2];      m.r[1][1] = 1.0f - t[1]; m.r[1][2] = as[0];
    m.r[2][0] = as[1];       m.r[2][1] = -as[0];      m.r[2][2] = 1.0f - t[2];
    return m;
}
}  // namespace

void traffic_parts(const CarModel& car, float spin, float steer, const float spin_axis[3], const float steer_axis[3],
                   float speed, CarPose& pose) {
    pose.parts = true;
    pose.nbit = std::min(car.npanel, 7);
    for (int k = 0; k < pose.nbit; ++k) { pose.bit[k] = row_mul(car.panel_frame[k], pose.body); pose.bit_state[k] = 0; }
    pose.nwheel = std::min(car.nwheel, 6);
    const RowMat fwd = axis_rotation(spin_axis, spin), rev = axis_rotation(spin_axis, -spin);
    const RowMat st = axis_rotation(steer_axis, -steer);
    const float inv_r = car.radius != 0 ? 1.0f / car.radius : 0.0f;
    for (int w = 0; w < pose.nwheel; ++w) {
        const RowMat& sp = (w % 2 == 0) ? fwd : rev;
        const RowMat rel = row_mul(w < 2 ? row_mul(sp, st) : sp, car.wheel_frame[w]);
        pose.wheel[w] = row_mul(rel, pose.main);
        pose.wheel_speed[w] = speed * inv_r;
    }
}

void car_shading_scales(bool deformed, float damage, bool exploded, float t, float& shininess, float& lighting) {
    shininess = 1.0f;
    lighting = 1.0f;
    if (deformed) shininess = 1.0f - 0.6f * damage;
    if (exploded) {
        if (t <= 0.4f) {
            lighting *= 1.0f - 1.875f * t;
            shininess *= 1.0f - 2.25f * t;
        } else {
            lighting *= 0.25f;
            shininess *= 0.1f;
        }
    }
}

void pose_reset(CarPose& p) {   // DT-CUT C1 (carscene.h)
    p.parts = false;
    p.nbit = p.nwheel = 0;
    std::memset(p.bit_state, 0, sizeof p.bit_state);
    for (float& w : p.wheel_speed) w = 0.0f;
    for (float& c : p.sh) c = 0.0f;
    p.shininess = 1.0f;
    p.lighting = 1.0f;
    p.lit = 0;
    p.tail = -1.0f;
    p.brake = 0;
    p.glass = 0;
    p.deformed = false;
    for (bool& d : p.bit_deformed) d = false;
    p.npay = 0;
    std::memset(p.pay_list, 0, sizeof p.pay_list);
}

bool CarParamsPool::fill_on() {
    static const bool on = [] { const char* e = std::getenv("B3_CAR_TAKE_FILL"); return !(e && *e == '0'); }();
    return on;
}

bool CarParamsPool::zone_skip() {
    static const bool zskip = [] { const char* e = std::getenv("B3_CAR_ZONE_SKIP"); return !(e && *e == '0'); }();
    return zskip;
}

std::shared_ptr<b3gfx::CarParams> CarParamsPool::take_raw() {
    std::shared_ptr<b3gfx::CarParams> p = slot();
    if (next_ < slots_.size()) {   // (the next slot handed out, most likely: its lines on their way for the next draw's writes)
        const char* q = reinterpret_cast<const char*>(slots_[next_].get());
        for (std::size_t b = 0; b < sizeof(b3gfx::CarParams); b += 32) __builtin_prefetch(q + b, 1);
    }
    return p;
}

std::shared_ptr<b3gfx::CarParams> CarParamsPool::take(const b3gfx::CarParams* init) {
    std::shared_ptr<b3gfx::CarParams> p = slot();
    b3gfx::CarParams& c = *p;
    if (init) c = *init;
    else c = b3gfx::CarParams{};
    return p;
}

std::shared_ptr<b3gfx::CarParams> CarParamsPool::slot() {
    const std::size_t n = slots_.size();
    std::size_t k = n;
    for (std::size_t i = 0; i < n && k == n; ++i) {   // from the cursor round: the first slot no draw item holds
        const std::size_t j = next_ + i < n ? next_ + i : next_ + i - n;
        if (slots_[j].use_count() == 1) k = j;
    }
    if (k == n)   // every slot held: grow by half (at least 32), from the first new one
        for (std::size_t a = std::max<std::size_t>(32, n / 2); a > 0; --a)
            slots_.push_back(std::shared_ptr<b3gfx::CarParams>(new b3gfx::CarParams(), Deleter{}));
    next_ = k + 1 < slots_.size() ? k + 1 : 0;
    return slots_[k];
}

// (take_fill names every CarParams field: a new field must be added there; this guard fails the build until it is)
static_assert(sizeof(b3gfx::CarParams) == 808, "CarParams changed: update CarParamsPool::take_fill");
std::shared_ptr<b3gfx::CarParams> CarParamsPool::take_fill(const b3gfx::CarParams* init, int nz) {
    static const bool on = [] { const char* e = std::getenv("B3_CAR_TAKE_FILL"); return !(e && *e == '0'); }();
    if (!on || !init) return take(init);
    std::shared_ptr<b3gfx::CarParams> p = slot();   // (a free slot as it is: every field set below or by the caller)
    b3gfx::CarParams& c = *p;
    const b3gfx::CarParams& i = *init;
    // every field but sh, light and zone[0, nz): as `c = *init` leaves them (members, not bytes: no padding involved)
    c.sh_k = i.sh_k;
    std::memcpy(c.view_dir, i.view_dir, sizeof c.view_dir);
    std::memcpy(c.base, i.base, sizeof c.base);
    std::memcpy(c.full, i.full, sizeof c.full);
    std::memcpy(c.env_colour, i.env_colour, sizeof c.env_colour);
    c.alpha_as = i.alpha_as;
    c.fade = i.fade;
    c.fix = i.fix;
    c.env_mode = i.env_mode;
    c.env_texture = i.env_texture;
    c.env_frame_units = i.env_frame_units;
    c.reflect = i.reflect;
    c.env_world = i.env_world;   // reflect-tunnel, carpaint
    c.paint_mode = i.paint_mode;
    std::memcpy(c.paint, i.paint, sizeof c.paint);
    std::memcpy(c.paint2, i.paint2, sizeof c.paint2);
    std::memcpy(c.paint3, i.paint3, sizeof c.paint3);
    std::memcpy(c.paint4, i.paint4, sizeof c.paint4);
    c.wheel = i.wheel;
    c.rp_vehicle = i.rp_vehicle;
    c.paint_ref = i.paint_ref;
    c.paint_mask = i.paint_mask;
    c.sky_open = i.sky_open;
    c.zones = i.zones;
    const int z0 = std::clamp(nz, 0, 8);
    // B3_CAR_ZONE_SKIP, default 1: an undeformed part (nz 0: the callers set zones = 0) leaves zone[] as the slot holds
    // it
    static const bool zskip = [] { const char* e = std::getenv("B3_CAR_ZONE_SKIP"); return !(e && *e == '0'); }();
    if (z0 < 8 && !(zskip && z0 == 0)) std::memcpy(c.zone[z0], i.zone[z0], sizeof c.zone[0] * std::size_t(8 - z0));
    return p;
}

void add_car_draws(const CarModel& car, const CarGlobals& g, const CarPose& pose, const float eye[3],
                   const float lod_eye[3], std::vector<b3gfx::DrawItem>& out, CarParamsPool* pool, const CarDrawExtra* extra, CarTab* tab) {
    const std::size_t tb0 = out.size();   // the table's draws are counted from here
    if (tab) {
        tab->clear();
        tab->shininess = pose.shininess;
        tab->lighting = pose.lighting;
        tab->lit = pose.lit;
        tab->glass = pose.glass;
        tab->reflect_mode = extra ? extra->reflect_mode : 1;
        tab->strength = extra ? extra->strength : 0.0f;
        tab->g = &g;
        tab->model = &car;
        for (int k = 0; k < 5; ++k) tab->g_slot[k] = g.slot[k];
        tab->g_env = g.env_sky;
        tab->g_fu = g.env_frame_units;
    }
    static const bool share_on = [] { const char* e = std::getenv("B3_CAR_SHARE"); return !(e && *e == '0'); }();
    const bool share = share_on && pool && extra;   // dlworld fix 4
    b3asset::CarScene sc;
    sc.shininess = pose.shininess;
    sc.lighting = pose.lighting;
    float sh[16], shw[4][4];
    car_sh_matrix(pose.sh, sh);
    b3asset::car_irradiance_matrix(pose.sh, shw);
    // the sky the car sees: the upward (y) share of its irradiance against the ambient term, about 1 in the open, 0.6
    // at dusk and 0.2 in a tunnel; the enhanced reflections' gate (b3gfx::CarParams::sky_open)
    const float sky_open = pose.sh[0] > 1e-3f ? std::clamp((pose.sh[1] / pose.sh[0] - 0.15f) / 0.35f, 0.0f, 1.0f) : 1.0f;
    float view[3] = {pose.main.r[3][0] - eye[0], pose.main.r[3][1] - eye[1], pose.main.r[3][2] - eye[2]};
    const float vl = std::sqrt(view[0] * view[0] + view[1] * view[1] + view[2] * view[2]);
    if (vl > 0) for (float& c : view) c /= vl;
    // one part: every mesh entry of `list` whose mask & `mask` (RenderObject 0x21FBB0 [C draft]), at `m`, lit through
    // `light` (its own matrix, or the body's for panels)
    auto part = [&](int list, std::uint16_t mask, const RowMat& m, const RowMat& light, int zones = 0,
                    const RowMat* zone = nullptr) {
        // what is the same for every entry of the part, made once at its first entry (the same functions on the same
        // inputs, then copied: the same bits): the lighting axes, their sh_k, the part and zone matrices
        bool prep = false;
        float lightc[16], modelc[16], zonec[8][16], sh_k = 0.0f;
        const int nz = zone ? zones : 0;
        // dlworld fix 4: the part's distinct CarParams so far (the inputs that differ between its entries, compared by
        // bits)
        struct Shared {
            const b3gfx::CarParams* init;
            float base[4], full[4], env[4], fix;
            bool alpha_as;
            int env_mode;
            std::size_t at;   // the `out` item holding the slot (was a shared_ptr copy: 4 atomic count changes a part)
        };
        Shared shared[8];
        int nshared = 0;
        auto entry = [&](std::size_t i) {
            const CarModel::Draw& d = car.draws[i];
            if (d.list != list || !(d.material & mask & 0xFFFF)) return;
            if (!prep) {
                to_colmajor(light, lightc);
                for (int k = 0; k < 3; ++k) lightc[12 + k] = 0.0f;
                sh_k = b3asset::car_irradiance_k(shw, light.r[2]);
                to_colmajor(m, modelc);
                for (int z = 0; z < nz && z < 8; ++z) to_colmajor(zone[z], zonec[z]);
                prep = true;
            }
            out.push_back(car.scene.items[i]);   // filled in place (no local copy, no second copy)
            b3gfx::DrawItem& it = out.back();
            std::uint32_t material = d.material, colour = d.colour;
            if (d.entry == d.glass_entry && d.glass_entry >= 0) {
                // CB3VehicleObject::SetGlassState [C name; L body, RenderVehicle draft]: slot 3 / FIX 0x48 cracked,
                // slot 4 / FIX 0x80 broken, else slot 2 with the default FIX (colour byte 0)
                const std::uint32_t slot = pose.glass == 1 ? 3 : pose.glass == 2 ? 4 : 2;
                const std::uint32_t fix = pose.glass == 1 ? 0x48 : pose.glass == 2 ? 0x80 : (colour & 0xFF);
                material = (material & 0x00FFFFFFu) | slot << 24;
                colour = (colour & 0xFFFF00FFu) | fix << 8;
            }
            const b3asset::CarMeshInput mi = b3asset::car_mesh_input(material, colour, pose.lit);
            b3asset::CarMeshConstants mc = b3asset::car_mesh_constants(sc, mi);
            if (pose.tail >= 0.0f) {   // the rear lamps glow at the tail level, up to full while braking
                const float level = b3asset::rear_lamp_level(mi.mask, pose.tail, pose.brake);
                if (level >= 0.0f) mc = b3asset::car_mesh_constants_level(sc, mi, level);
            }
            Shared key;
            if (share) {   // dlworld fix 4: the same CarParams as an earlier entry of this part: its slot
                key.init = it.car_.get();
                for (int k = 0; k < 4; ++k) { key.base[k] = mc.base[k]; key.full[k] = mc.full[k]; key.env[k] = float(mc.env[k]); }
                key.alpha_as = ((mc.alpha1[0] >> 4) & 3) == 0;
                key.fix = float(mc.alpha1[1]);
                key.env_mode = mc.no_env ? 0 : mc.alpha2 == 0x54 ? 1 : mc.alpha2 == 0x58 ? 2 : 0;
                for (int s = 0; s < nshared; ++s) {
                    const Shared& o = shared[s];
                    if (o.init == key.init && std::memcmp(o.base, key.base, sizeof key.base) == 0 && std::memcmp(o.full, key.full, sizeof key.full) == 0 &&
                        std::memcmp(o.env, key.env, sizeof key.env) == 0 && std::memcmp(&o.fix, &key.fix, sizeof key.fix) == 0 &&
                        o.alpha_as == key.alpha_as && o.env_mode == key.env_mode) {
                        it.car_ = out[o.at].car_;
                        if (mi.tex_slot >= 1 && mi.tex_slot <= 4) it.texture = g.slot[mi.tex_slot];
                        std::memcpy(it.model, modelc, sizeof modelc);
                        if (tab) {
                            const std::uint32_t ow = std::uint32_t(o.at - tb0);
                            tab->draws.push_back({std::uint32_t(i), ow, tab->draws[ow].group, it.texture});
                        }
                        return;
                    }
                }
            }
            b3gfx::CarParams* cp;
            if (pool) { it.car_ = pool->take_fill(it.car_.get(), nz); cp = it.car_.get(); }   // car_mut()'s value, no allocation
            else cp = &it.car_mut();
            b3gfx::CarParams& c = *cp;
            std::memcpy(c.sh, sh, sizeof sh);
            std::memcpy(c.light, lightc, sizeof lightc);
            c.sh_k = sh_k;
            for (int k = 0; k < 3; ++k) c.view_dir[k] = view[k];
            for (int k = 0; k < 4; ++k) {
                c.base[k] = mc.base[k];
                c.full[k] = mc.full[k];
                c.env_colour[k] = float(mc.env[k]);
            }
            c.alpha_as = ((mc.alpha1[0] >> 4) & 3) == 0;
            c.fix = float(mc.alpha1[1]);
            c.env_mode = mc.no_env ? 0 : mc.alpha2 == 0x54 ? 1 : mc.alpha2 == 0x58 ? 2 : 0;
            c.env_texture = g.env_sky;
            c.env_frame_units = g.env_frame_units;
            c.env_world = g.env_world;
            c.wheel = list >= 7 && list <= 9;
            if (mi.tex_slot >= 1 && mi.tex_slot <= 4) it.texture = g.slot[mi.tex_slot];
            c.sky_open = sky_open;
            c.zones = nz;
            for (int z = 0; z < c.zones; ++z) std::memcpy(c.zone[z], zonec[z], sizeof zonec[z]);
            std::memcpy(it.model, modelc, sizeof modelc);
            if (extra) {   // dlworld fix 4: View::apply_car_reflections and the traffic fade, the same writes
                if (extra->reflect_mode == 0) c.env_mode = 0;
                else if (extra->reflect_mode != 1) c.reflect = c.env_texture == b3gfx::kNone ? 0.0f : extra->strength;
                if (extra->fade < 1.0f) c.fade = -extra->fade;
            }
            if (share && nshared < 8) { key.at = out.size() - 1; shared[nshared++] = key; }
            if (tab) {   // the group's fields that do not depend on the instant, as written above
                CarTab::Group gr;
                std::memcpy(gr.base, c.base, sizeof gr.base);
                std::memcpy(gr.full, c.full, sizeof gr.full);
                std::memcpy(gr.env_colour, c.env_colour, sizeof gr.env_colour);
                gr.fix = c.fix;
                gr.reflect = c.reflect;
                gr.alpha_as = c.alpha_as;
                gr.env_frame_units = c.env_frame_units;
                gr.env_mode = c.env_mode;
                gr.env_texture = c.env_texture;
                const std::uint32_t self = std::uint32_t(tab->draws.size());
                tab->draws.push_back({std::uint32_t(i), self, std::uint32_t(tab->groups.size()), it.texture});
                tab->groups.push_back(gr);
            }
        };
        // the list's own entries in ascending order (the full scan's order: it skips every other list)
        const std::size_t p0 = tab ? tab->draws.size() : 0;
        if (car.indexed && list >= 0 && list < 17) for (int i : car.list_draws[list]) entry(std::size_t(i));
        else for (std::size_t i = 0; i < car.draws.size(); ++i) entry(i);
        if (tab) tab->parts.push_back({list, mask, nz, std::uint32_t(p0), std::uint32_t(tab->draws.size() - p0)});
    };
    const RowMat& body = pose.body;
    const int body_zones = pose.deformed ? 8 : 0;
    part(0, 0xFF, body, body, body_zones, pose.zone);
    // panels: RenderVehicle sorts them by squared distance from the camera, farthest first [C draft]
    const int nbit = pose.parts ? pose.nbit : car.npanel;
    RowMat bits[8];
    int order[8];
    float dist[8];
    for (int k = 0; k < nbit && k < 7; ++k) {
        bits[k] = pose.parts ? pose.bit[k] : row_mul(car.panel_frame[k], body);
        order[k] = k;
        dist[k] = 0;
        for (int j = 0; j < 3; ++j) dist[k] += (bits[k].r[3][j] - lod_eye[j]) * (bits[k].r[3][j] - lod_eye[j]);
    }
    for (int a = 0; a < nbit && a < 7; ++a)
        for (int b = a + 1; b < nbit && b < 7; ++b)
            if (dist[a] < dist[b]) { std::swap(dist[a], dist[b]); std::swap(order[a], order[b]); }
    for (int k = 0; k < nbit && k < 7; ++k) {
        const int p = order[k];
        if (pose.parts && pose.bit_state[p] == 4) continue;
        if (pose.parts && pose.bit_deformed[p]) part(1 + p, 0x3FF, bits[p], body, 2, pose.bit_zone[p]);
        else part(1 + p, 0x3FF, bits[p], body);
    }
    part(0, 0x300, body, body, body_zones, pose.zone);
    const int nwheel = pose.parts ? pose.nwheel : car.nwheel;
    // whether lists B1 / B2 have entries, once per call (pure reads of the model; was a scan per wheel)
    bool has8 = false, has9 = false;
    if (nwheel > 0)
        for (const auto& d : car.draws) { has8 = has8 || d.list == 8; has9 = has9 || d.list == 9; }
    for (int w = 0; w < nwheel && w < 6; ++w) {
        const RowMat m = pose.parts ? pose.wheel[w] : row_mul(car.wheel_frame[w], pose.main);
        int list = 7;
        const float s = std::fabs(pose.wheel_speed[w]);
        if (s > 50.0f && has9) list = 9;
        else if (s > 25.0f && has8) list = 8;
        part(list, 0x3FF, m, m);
    }
    // the payload objects after the wheels, each at its own matrix, lit through it (func_0021FBB0 with mask 0x3FF, as
    // the wheels) [C draft 0x21E6F0]
    for (int i = 0; i < pose.npay && i < CarPose::kMaxPayload; ++i)
        if (pose.pay_list[i] >= 0 && pose.pay_list[i] < 8) part(10 + pose.pay_list[i], 0x3FF, pose.pay[i], pose.pay[i]);
}

// carscene.h: the per-instant inputs of add_car_draws given again to its draws of the same tick
bool patch_car_draws(const CarModel& car, const CarPose& pose, const float eye[3], const float lod_eye[3], b3gfx::DrawItem* items,
                     std::size_t n, CarParamsPool& pool, const CarDrawExtra& extra) {
    float sh[16], shw[4][4];
    car_sh_matrix(pose.sh, sh);
    b3asset::car_irradiance_matrix(pose.sh, shw);
    const float sky_open = pose.sh[0] > 1e-3f ? std::clamp((pose.sh[1] / pose.sh[0] - 0.15f) / 0.35f, 0.0f, 1.0f) : 1.0f;
    float view[3] = {pose.main.r[3][0] - eye[0], pose.main.r[3][1] - eye[1], pose.main.r[3][2] - eye[2]};
    const float vl = std::sqrt(view[0] * view[0] + view[1] * view[1] + view[2] * view[2]);
    if (vl > 0) for (float& c : view) c /= vl;
    // add_car_draws' parts in its order, each with what its draws take from the instant (made as add_car_draws makes
    // them)
    struct Part {
        float lightc[16], modelc[16], zonec[8][16], sh_k;
        int nz;
    };
    Part parts[16];
    int nparts = 0;
    std::size_t k = 0;
    std::uint8_t part_of[512];   // the part of each of the n draws
    if (n > sizeof part_of) return false;
    bool same = true;
    auto part = [&](int list, std::uint16_t mask, const RowMat& m, const RowMat& light, int zones = 0, const RowMat* zone = nullptr) {
        if (!same) return;
        bool prep = false;
        const int nz = zone ? zones : 0;
        auto entry = [&](std::size_t i) {
            const CarModel::Draw& d = car.draws[i];
            if (d.list != list || !(d.material & mask & 0xFFFF)) return;
            if (!prep) {
                if (nparts >= 16) { same = false; return; }
                Part& pt = parts[nparts++];
                to_colmajor(light, pt.lightc);
                for (int c = 0; c < 3; ++c) pt.lightc[12 + c] = 0.0f;
                pt.sh_k = b3asset::car_irradiance_k(shw, light.r[2]);
                to_colmajor(m, pt.modelc);
                for (int z = 0; z < nz && z < 8; ++z) to_colmajor(zone[z], pt.zonec[z]);
                pt.nz = nz;
                prep = true;
            }
            const b3gfx::DrawItem& src = car.scene.items[i];
            if (k >= n || items[k].vertices != src.vertices || items[k].indices != src.indices || items[k].first_index != src.first_index ||
                items[k].index_count != src.index_count || !items[k].car_) {
                same = false;
                return;
            }
            part_of[k++] = std::uint8_t(nparts - 1);
        };
        if (car.indexed && list >= 0 && list < 17) {
            for (int i : car.list_draws[list]) { entry(std::size_t(i)); if (!same) return; }
        } else {
            for (std::size_t i = 0; i < car.draws.size(); ++i) { entry(i); if (!same) return; }
        }
    };
    // (add_car_draws' walk: the body, the panels far to near, the body's 0x300 meshes, the wheels)
    const RowMat& body = pose.body;
    const int body_zones = pose.deformed ? 8 : 0;
    part(0, 0xFF, body, body, body_zones, pose.zone);
    const int nbit = pose.parts ? pose.nbit : car.npanel;
    RowMat bits[8];
    int order[8];
    float dist[8];
    for (int b = 0; b < nbit && b < 7; ++b) {
        bits[b] = pose.parts ? pose.bit[b] : row_mul(car.panel_frame[b], body);
        order[b] = b;
        dist[b] = 0;
        for (int j = 0; j < 3; ++j) dist[b] += (bits[b].r[3][j] - lod_eye[j]) * (bits[b].r[3][j] - lod_eye[j]);
    }
    for (int a = 0; a < nbit && a < 7; ++a)
        for (int b = a + 1; b < nbit && b < 7; ++b)
            if (dist[a] < dist[b]) { std::swap(dist[a], dist[b]); std::swap(order[a], order[b]); }
    for (int b = 0; b < nbit && b < 7; ++b) {
        const int p = order[b];
        if (pose.parts && pose.bit_state[p] == 4) continue;
        if (pose.parts && pose.bit_deformed[p]) part(1 + p, 0x3FF, bits[p], body, 2, pose.bit_zone[p]);
        else part(1 + p, 0x3FF, bits[p], body);
    }
    part(0, 0x300, body, body, body_zones, pose.zone);
    const int nwheel = pose.parts ? pose.nwheel : car.nwheel;
    bool has8 = false, has9 = false;
    if (nwheel > 0)
        for (const auto& d : car.draws) { has8 = has8 || d.list == 8; has9 = has9 || d.list == 9; }
    for (int w = 0; w < nwheel && w < 6; ++w) {
        const RowMat m = pose.parts ? pose.wheel[w] : row_mul(car.wheel_frame[w], pose.main);
        int list = 7;
        const float s = std::fabs(pose.wheel_speed[w]);
        if (s > 50.0f && has9) list = 9;
        else if (s > 25.0f && has8) list = 8;
        part(list, 0x3FF, m, m);
    }
    // add_car_draws' payload parts (more than the 16 parts here: no patch, the draws are rebuilt)
    for (int i = 0; i < pose.npay && i < CarPose::kMaxPayload; ++i)
        if (pose.pay_list[i] >= 0 && pose.pay_list[i] < 8) part(10 + pose.pay_list[i], 0x3FF, pose.pay[i], pose.pay[i]);
    if (!same || k != n) return false;
    // the same walk: each distinct CarParams once into a new slot (a draw's old one shared by others of its part stays
    // shared)
    const b3gfx::CarParams* olds[64];
    std::shared_ptr<b3gfx::CarParams> news[64];
    int nnew = 0;
    for (std::size_t q = 0; q < n; ++q) {
        b3gfx::DrawItem& it = items[q];
        const Part& pt = parts[part_of[q]];
        std::memcpy(it.model, pt.modelc, sizeof pt.modelc);
        const b3gfx::CarParams* old = it.car_.get();
        int hit = -1;
        for (int j = 0; j < nnew; ++j)
            if (olds[j] == old) { hit = j; break; }
        if (hit >= 0) { it.car_ = news[hit]; continue; }
        std::shared_ptr<b3gfx::CarParams> np = pool.take_fill(old, pt.nz);   // (sh, light, zones written below)
        b3gfx::CarParams& c = *np;
        std::memcpy(c.sh, sh, sizeof sh);
        std::memcpy(c.light, pt.lightc, sizeof pt.lightc);
        c.sh_k = pt.sh_k;
        for (int j = 0; j < 3; ++j) c.view_dir[j] = view[j];
        c.sky_open = sky_open;
        c.zones = pt.nz;
        for (int z = 0; z < c.zones; ++z) std::memcpy(c.zone[z], pt.zonec[z], sizeof pt.zonec[z]);
        if (extra.fade < 1.0f) c.fade = -extra.fade;
        else if (c.fade < 0.0f) c.fade = 1.0f;   // (a traffic fade-in finished since the tick: the model's own value, 1)
        if (nnew < 64) { olds[nnew] = old; news[nnew] = np; ++nnew; }
        it.car_ = std::move(np);
    }
    return true;
}

// carscene.h: add_car_draws for this instant from the tick's table
bool car_draws_from_tab(const CarModel& car, const CarGlobals& g, const CarPose& pose, const float eye[3], const float lod_eye[3],
                        const CarTab& tab, std::vector<b3gfx::DrawItem>& out, CarParamsPool& pool, const CarDrawExtra& extra, int* why,
                        bool lean) {
    // each slot written once, field by field (take_fill's defaults only: its settings off)
    lean = lean && CarParamsPool::fill_on();
    auto bits_eq = [](float a, float b) { return std::memcmp(&a, &b, sizeof a) == 0; };
    bool gsame = tab.model == &car && tab.g_env == g.env_sky && tab.g_fu == g.env_frame_units;
    for (int s = 0; s < 5; ++s) gsame = gsame && tab.g_slot[s] == g.slot[s];
    if (!gsame || tab.g != &g || !bits_eq(tab.shininess, pose.shininess) || !bits_eq(tab.lighting, pose.lighting) || tab.lit != pose.lit ||
        tab.glass != pose.glass || tab.reflect_mode != extra.reflect_mode || !bits_eq(tab.strength, extra.strength)) {
        if (why) *why = 1;
        return false;
    }
    if (why) *why = 2;
    // (B3_CARTAB_BREAK=1, a proof aid: the view direction left as the model's -- B3_SIXTY_FORCE's and B3_CARTAB_CHECK's
    // compares must see it)
    static const bool brk = [] { const char* e = std::getenv("B3_CARTAB_BREAK"); return e && *e == '1'; }();
    // (add_car_draws' per-call values, its expressions)
    float sh[16], shw[4][4];
    car_sh_matrix(pose.sh, sh);
    b3asset::car_irradiance_matrix(pose.sh, shw);
    const float sky_open = pose.sh[0] > 1e-3f ? std::clamp((pose.sh[1] / pose.sh[0] - 0.15f) / 0.35f, 0.0f, 1.0f) : 1.0f;
    float view[3] = {pose.main.r[3][0] - eye[0], pose.main.r[3][1] - eye[1], pose.main.r[3][2] - eye[2]};
    const float vl = std::sqrt(view[0] * view[0] + view[1] * view[1] + view[2] * view[2]);
    if (vl > 0) for (float& c : view) c /= vl;
    const std::size_t b0 = out.size();
    std::size_t k = 0;
    std::uint32_t used = 0;   // the table's parts taken (bit per part)
    bool ok = true;
    auto part = [&](int list, std::uint16_t mask, const RowMat& m, const RowMat& light, int zones = 0, const RowMat* zone = nullptr) {
        if (!ok) return;
        const int nz = zone ? zones : 0;
        // the part found by (list, mask, zones) among the table's unused parts, the walk's own place first
        auto fits = [&](std::size_t q) {
            const CarTab::Part& c = tab.parts[q];
            return q < 32 && !(used >> q & 1u) && c.list == list && c.mask == mask && c.nz == nz;
        };
        std::size_t q = k;
        if (q >= tab.parts.size() || !fits(q)) {
            q = tab.parts.size();
            for (std::size_t j = 0; j < tab.parts.size(); ++j)
                if (fits(j)) { q = j; break; }
        }
        if (q >= tab.parts.size()) { ok = false; return; }
        used |= 1u << q;
        ++k;
        const CarTab::Part& pt = tab.parts[q];
        const std::size_t p0 = out.size();   // (the part's first draw here; its draws' owners are within the part)
        if (pt.count == 0) return;
        float lightc[16], modelc[16], zonec[8][16];
        to_colmajor(light, lightc);
        for (int c = 0; c < 3; ++c) lightc[12 + c] = 0.0f;
        const float sh_k = b3asset::car_irradiance_k(shw, light.r[2]);
        to_colmajor(m, modelc);
        for (int z = 0; z < nz && z < 8; ++z) to_colmajor(zone[z], zonec[z]);
        for (std::uint32_t d = pt.first; d < pt.first + pt.count; ++d) {
            const CarTab::Draw& dr = tab.draws[d];
            if (lean && d + 1 < pt.first + pt.count) {   // the next draw's model item on its way (no effect on values)
                const char* q = reinterpret_cast<const char*>(&car.scene.items[tab.draws[d + 1].item]);
                for (std::size_t b = 0; b < sizeof(b3gfx::DrawItem); b += 32) __builtin_prefetch(q + b);
            }
            out.push_back(car.scene.items[dr.item]);
            b3gfx::DrawItem& it = out.back();
            it.texture = dr.texture;
            std::memcpy(it.model, modelc, sizeof modelc);
            if (dr.owner != d) {   // the CarParams of an earlier draw of the part
                it.car_ = out[p0 + (dr.owner - pt.first)].car_;
                continue;
            }
            const CarTab::Group& gr = tab.groups[dr.group];
            if (lean && it.car_) {   // take_fill + the writes below, every field once in declaration order
                const std::shared_ptr<b3gfx::CarParams> init = std::move(it.car_);   // (the model's own: its fields read below)
                const b3gfx::CarParams& i = *init;
                it.car_ = pool.take_raw();
                b3gfx::CarParams& c = *it.car_;
                std::memcpy(c.sh, sh, sizeof sh);
                std::memcpy(c.light, lightc, sizeof lightc);
                c.sh_k = sh_k;
                if (!brk) for (int j = 0; j < 3; ++j) c.view_dir[j] = view[j];
                else std::memcpy(c.view_dir, i.view_dir, sizeof c.view_dir);
                std::memcpy(c.base, gr.base, sizeof c.base);
                std::memcpy(c.full, gr.full, sizeof c.full);
                std::memcpy(c.env_colour, gr.env_colour, sizeof c.env_colour);
                c.alpha_as = gr.alpha_as;
                c.fade = extra.fade < 1.0f ? -extra.fade : i.fade;
                c.fix = gr.fix;
                c.env_mode = gr.env_mode;
                c.env_texture = gr.env_texture;
                c.env_frame_units = gr.env_frame_units;
                c.reflect = gr.reflect;
                c.env_world = g.env_world;
                c.sky_open = sky_open;
                c.zones = nz;
                for (int z = 0; z < nz; ++z) std::memcpy(c.zone[z], zonec[z], sizeof zonec[z]);
                const int z0 = std::clamp(nz, 0, 8);   // (take_fill's: zone[nz, 8) from the model's block; nz 0 left as the slot has it)
                if (z0 < 8 && !(CarParamsPool::zone_skip() && z0 == 0)) std::memcpy(c.zone[z0], i.zone[z0], sizeof c.zone[0] * std::size_t(8 - z0));
                c.paint_mode = i.paint_mode;
                std::memcpy(c.paint, i.paint, sizeof c.paint);
                std::memcpy(c.paint2, i.paint2, sizeof c.paint2);
                std::memcpy(c.paint3, i.paint3, sizeof c.paint3);
                std::memcpy(c.paint4, i.paint4, sizeof c.paint4);
                c.wheel = list >= 7 && list <= 9;
                c.rp_vehicle = i.rp_vehicle;
                c.paint_ref = i.paint_ref;
                c.paint_mask = i.paint_mask;
                continue;
            }
            it.car_ = pool.take_fill(it.car_.get(), nz);   // (as add_car_draws: from the model's own, sh / light / zones written below)
            b3gfx::CarParams& c = *it.car_;
            std::memcpy(c.sh, sh, sizeof sh);
            std::memcpy(c.light, lightc, sizeof lightc);
            c.sh_k = sh_k;
            if (!brk) for (int j = 0; j < 3; ++j) c.view_dir[j] = view[j];
            std::memcpy(c.base, gr.base, sizeof c.base);
            std::memcpy(c.full, gr.full, sizeof c.full);
            std::memcpy(c.env_colour, gr.env_colour, sizeof c.env_colour);
            c.alpha_as = gr.alpha_as;
            c.fix = gr.fix;
            c.env_mode = gr.env_mode;
            c.env_texture = gr.env_texture;
            c.env_frame_units = gr.env_frame_units;
            c.env_world = g.env_world;            // reflect-tunnel
            c.wheel = list >= 7 && list <= 9;
            c.reflect = gr.reflect;
            c.sky_open = sky_open;
            c.zones = nz;
            for (int z = 0; z < c.zones; ++z) std::memcpy(c.zone[z], zonec[z], sizeof zonec[z]);
            if (extra.fade < 1.0f) c.fade = -extra.fade;   // (else the model's own, from take_fill)
        }
    };
    // add_car_draws' walk: the body, the panels far to near, the body's 0x300 meshes, the wheels
    const RowMat& body = pose.body;
    const int body_zones = pose.deformed ? 8 : 0;
    part(0, 0xFF, body, body, body_zones, pose.zone);
    const int nbit = pose.parts ? pose.nbit : car.npanel;
    RowMat bits[8];
    int order[8];
    float dist[8];
    for (int b = 0; b < nbit && b < 7; ++b) {
        bits[b] = pose.parts ? pose.bit[b] : row_mul(car.panel_frame[b], body);
        order[b] = b;
        dist[b] = 0;
        for (int j = 0; j < 3; ++j) dist[b] += (bits[b].r[3][j] - lod_eye[j]) * (bits[b].r[3][j] - lod_eye[j]);
    }
    for (int a = 0; a < nbit && a < 7; ++a)
        for (int b = a + 1; b < nbit && b < 7; ++b)
            if (dist[a] < dist[b]) { std::swap(dist[a], dist[b]); std::swap(order[a], order[b]); }
    for (int b = 0; b < nbit && b < 7; ++b) {
        const int p = order[b];
        if (pose.parts && pose.bit_state[p] == 4) continue;
        if (pose.parts && pose.bit_deformed[p]) part(1 + p, 0x3FF, bits[p], body, 2, pose.bit_zone[p]);
        else part(1 + p, 0x3FF, bits[p], body);
    }
    part(0, 0x300, body, body, body_zones, pose.zone);
    const int nwheel = pose.parts ? pose.nwheel : car.nwheel;
    bool has8 = false, has9 = false;
    if (nwheel > 0)
        for (const auto& d : car.draws) { has8 = has8 || d.list == 8; has9 = has9 || d.list == 9; }
    for (int w = 0; w < nwheel && w < 6; ++w) {
        const RowMat m = pose.parts ? pose.wheel[w] : row_mul(car.wheel_frame[w], pose.main);
        int list = 7;
        const float s = std::fabs(pose.wheel_speed[w]);
        if (s > 50.0f && has9) list = 9;
        else if (s > 25.0f && has8) list = 8;
        part(list, 0x3FF, m, m);
    }
    for (int i = 0; i < pose.npay && i < CarPose::kMaxPayload; ++i)   // , as add_car_draws
        if (pose.pay_list[i] >= 0 && pose.pay_list[i] < 8) part(10 + pose.pay_list[i], 0x3FF, pose.pay[i], pose.pay[i]);
    if (!ok || k != tab.parts.size()) {
        out.resize(b0);
        return false;
    }
    return true;
}

bool car_draws_same_full(const b3gfx::DrawItem* a, const b3gfx::DrawItem* b, std::size_t n) {   // DT-CUT C1 =2
    if (!car_draws_same(a, b, n)) return false;
    auto eq = [](const void* x, const void* y, std::size_t s) { return std::memcmp(x, y, s) == 0; };
    for (std::size_t k = 0; k < n; ++k) {
        if (!a[k].car_ || !b[k].car_) continue;
        const b3gfx::CarParams& c = *a[k].car_;
        const b3gfx::CarParams& d = *b[k].car_;
        if (c.paint_mode != d.paint_mode || !eq(c.paint, d.paint, sizeof c.paint) || !eq(c.paint2, d.paint2, sizeof c.paint2) ||
            !eq(c.paint3, d.paint3, sizeof c.paint3) || !eq(c.paint4, d.paint4, sizeof c.paint4) || c.rp_vehicle != d.rp_vehicle ||
            !eq(&c.paint_ref, &d.paint_ref, 4) || c.paint_mask != d.paint_mask || (c.zones > 0 && !eq(c.zone, d.zone, sizeof c.zone)))
            return false;
    }
    return true;
}

bool car_draws_same(const b3gfx::DrawItem* a, const b3gfx::DrawItem* b, std::size_t n) {
    auto eq = [](const void* x, const void* y, std::size_t s) { return std::memcmp(x, y, s) == 0; };
    for (std::size_t k = 0; k < n; ++k) {
        const b3gfx::DrawItem& p = a[k];
        const b3gfx::DrawItem& q = b[k];
        if (p.vertices != q.vertices || p.indices != q.indices || p.first_index != q.first_index || p.index_count != q.index_count ||
            p.texture != q.texture || p.blend != q.blend || !eq(p.tint, q.tint, sizeof p.tint) || !eq(p.model, q.model, sizeof p.model) ||
            !eq(&p.lighting, &q.lighting, 4) || !eq(&p.alpha_ref, &q.alpha_ref, 4) || p.shading != q.shading || p.track_type != q.track_type ||
            !eq(p.track_param, q.track_param, sizeof p.track_param) || !eq(p.instance, q.instance, sizeof p.instance) || p.gs_test != q.gs_test ||
            p.textured != q.textured || !eq(&p.blend_fix, &q.blend_fix, 4) || p.cull != q.cull || !eq(&p.uv_scroll, &q.uv_scroll, 4) ||
            p.post_fog != q.post_fog || p.effect != q.effect || p.gs_alpha != q.gs_alpha || p.clamp_uv != q.clamp_uv || p.overlay != q.overlay ||
            p.overlay_blend != q.overlay_blend || p.alpha_only != q.alpha_only || p.point_sample != q.point_sample || p.repeat_u != q.repeat_u ||
            p.repeat_v != q.repeat_v || p.sharp_alpha != q.sharp_alpha || !eq(&p.sharp_level, &q.sharp_level, 4) ||
            !eq(p.scissor, q.scissor, sizeof p.scissor) || p.overlay_ztest != q.overlay_ztest || p.overlay_zwrite != q.overlay_zwrite)
            return false;
        if (!p.car_ != !q.car_) return false;
        // the sharing: the first draw holding the same CarParams, at the same place in both
        std::size_t fa = k, fb = k;
        for (std::size_t j = 0; j < k; ++j) if (a[j].car_ == p.car_) { fa = j; break; }
        for (std::size_t j = 0; j < k; ++j) if (b[j].car_ == q.car_) { fb = j; break; }
        if (fa != fb) return false;
        if (!p.car_ || fa != k) continue;
        const b3gfx::CarParams& c = *p.car_;
        const b3gfx::CarParams& d = *q.car_;
        if (!eq(c.sh, d.sh, sizeof c.sh) || !eq(c.light, d.light, sizeof c.light) || !eq(&c.sh_k, &d.sh_k, 4) ||
            !eq(c.view_dir, d.view_dir, sizeof c.view_dir) || !eq(c.base, d.base, sizeof c.base) || !eq(c.full, d.full, sizeof c.full) ||
            !eq(c.env_colour, d.env_colour, sizeof c.env_colour) || c.alpha_as != d.alpha_as || !eq(&c.fade, &d.fade, 4) ||
            !eq(&c.fix, &d.fix, 4) || c.env_mode != d.env_mode || c.env_texture != d.env_texture || c.env_frame_units != d.env_frame_units ||
            !eq(&c.reflect, &d.reflect, 4) || !eq(&c.sky_open, &d.sky_open, 4) || c.zones != d.zones ||
            c.env_world != d.env_world || c.wheel != d.wheel || c.paint_mode != d.paint_mode ||
            (c.zones > 0 && !eq(c.zone, d.zone, sizeof c.zone[0] * std::size_t(std::min(c.zones, 8)))))
            return false;
    }
    return true;
}

}  // namespace b3view
