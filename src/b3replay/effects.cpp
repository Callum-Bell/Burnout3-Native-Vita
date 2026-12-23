#include <chrono>
#include "effects.h"

#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

#include "b3asset/enviro.h"
#include "b3asset/export.h"
#include "b3asset/raster.h"
#include "a11y.h"
#include "b3asset/trailshade.h"
#include "b3gfx/perf.h"
#include "b3gfx/rmark.h"
#include "b3live/longframe.h"   // the popcorn / particle joins in the LONG-1 split (B3VITA_LONGFRAME_SPLIT)
#include "b3live/fx_vb.h"   // the effects' buffers for the GPU class split (B3VITA_GPU_CRASHSPLIT_FX)
#include "b3live/fx_trim.h"   // the particle fill / trim switches (B3VITA_FX_FILL / FX_TRIM)
#include "b3live/audio_scene.h"   // the player's crash flag (FX_PRIO_CRASH)
#include "sparks.h"
#include "../b3view/scene.h"   // upload_texture
#include "b3report/thread_name.h"   // the workers named (last: it includes windows.h)

#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>   // the popcorn pack's thread CPU (runClocks)
extern "C" __attribute__((weak)) std::uint64_t b3vita_vblank();   // the Vita's display VBlank (vita_main.cpp)
#define sparks_vblank_now b3vita_vblank
#else
static std::uint64_t (*const sparks_vblank_now)() = nullptr;
#endif

namespace b3replay {

namespace {
bool firstuse_log_on() {   // B3NATIVE_FIRSTUSE_LOG=1, default 0: the effect buffers' grows logged
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_FIRSTUSE_LOG"); return e && *e && *e != '0'; }();
    return on;
}
// effects.h PopcornGpuState: B3NATIVE_POPCORN_GPU 0 / 1 / 2 (read once; Vita only: elsewhere 0)
int popcorn_gpu_env() {
#if defined(__vita__)
    static const int m = [] {
        const char* e = std::getenv("B3NATIVE_POPCORN_GPU");
        const int v = e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
        if (v) {
            std::printf("[b3live] CRASH60 POPCORN-GPU B3NATIVE_POPCORN_GPU %d%s\n", v,
                        v == 1 ? ": the crash debris sprites packed once a tick and expanded on the GPU (popcorn_v.cg; NOT exact)"
                               : ": the check: the CPU build drawn, every 30th build compared with popcorn_v.cg's mirror on the packed slots");
            std::fflush(stdout);
        }
        return v;
    }();
    return m;
#else
    return 0;
#endif
}
// effects.h PopcornGpuKick: B3NATIVE_POPCORN_GPU_KICK 0 / 1 / 2 (read once)
int popcorn_gpu_kick_env() {
    static const int m = [] {
        const char* e = std::getenv("B3NATIVE_POPCORN_GPU_KICK");
        const int v = e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
        if (v) {
            std::printf("[b3live] CRASH60-D POPCORN-GPU kick (B3NATIVE_POPCORN_GPU_KICK %d, exact against POPCORN_GPU 1): a new tick's pack started on "
                        "the popcorn helper at draw_list's kick, joined at draw_popcorn%s\n", v,
                        v == 2 ? "; =2: packed again on the render thread after each join and compared" : "");
            std::fflush(stdout);
        }
        return v;
    }();
    return m;
}
// effects.h FxStale: B3NATIVE_FX_DUE_STALE (default 0), B3NATIVE_FX_DUE_STALE_MAX (default 1, 1..60)
bool fx_due_stale_env() {
    static const bool on = [] {
        const char* e = std::getenv("B3NATIVE_FX_DUE_STALE");
        const bool v = e && *e && *e != '0';
        if (v) {
            std::printf("[b3live] CRASH60 FX-STALE B3NATIVE_FX_DUE_STALE 1: while crashed, a particles / sparks / popcorn build that is not ready "
                        "is not made on the render thread (another tick's started job drawn, else the last build again; NOT exact)\n");
            std::fflush(stdout);
        }
        return v;
    }();
    return on;
}
int fx_due_stale_max() {
    static const int v = [] { const char* e = std::getenv("B3NATIVE_FX_DUE_STALE_MAX"); return e && *e ? std::clamp(std::atoi(e), 1, 60) : 1; }();
    return v;
}
}  // namespace

// dlworld fix 2 (effects.h fx_worker_)
FxWorker* Effects::fx_worker() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_EFFECTS_WORKER"); return !(e && *e == '0'); }();
    if (!on) return nullptr;
    if (!fx_worker_) fx_worker_ = std::make_unique<FxWorker>();
    return fx_worker_->ok() ? fx_worker_.get() : nullptr;
}

namespace {

void cross(const float a[3], const float b[3], float o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}

b3gfx::TextureId load_global(b3gfx::Device& dev, const std::vector<std::uint8_t>& txd, const char* name) {
    b3asset::GsMemory gs;
    b3asset::DecodedRaster r;
    if (!b3asset::find_txd_raster(b3asset::Bytes{txd.data(), txd.size()}, name, gs, r)) return b3gfx::kNone;
    return b3view::upload_texture(dev, r.levels, r.original);   // and its original
}

}  // namespace

namespace {

// RenderAmbientVehicleShadow 0x303A40's strip in the frame up / right = normalise(up x forward) / at = right x up
// (CrossProduct = a x b, [C] GtMathPs2.h vopmula/vopmsub) at `pos`
void shadow_strip_frame(const float up[3], const float fwd[3], const float pos[3], const Vehicle::Shadow& s, float sc, int alpha,
                        b3gfx::Vertex out[8]) {
    float right[3], at[3];
    cross(up, fwd, right);
    const float l = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
    if (l > 0) for (float& c : right) c /= l;
    cross(right, up, at);
    const float sx = s.sup[0] * sc, ix = s.inf[0] * sc, sz = s.sup[2] * sc, iz = s.inf[2] * sc;
    const float fz = s.front_z * sc, rz = s.rear_z * sc;         // lWheelBase mSup.z, mInf.z
    // RenderAmbientVehicleShadow 0x303A40: (x, 0.06, z) in that frame, V bands 0 / 0.1875 / 0.8125 / 1 from
    // BeginShadowPlaneRendering 0x303C10
    const float h = 0.06f;
    const float corner[8][2] = {{ix, sz}, {sx, sz}, {ix, fz}, {sx, fz}, {ix, rz}, {sx, rz}, {ix, iz}, {sx, iz}};
    const float uv[8][2] = {{0, 0}, {1, 0}, {0, 0.1875f}, {1, 0.1875f}, {0, 0.8125f}, {1, 0.8125f}, {0, 1}, {1, 1}};
    for (int v = 0; v < 8; ++v) {
        b3gfx::Vertex& o = out[v];
        std::memset(&o, 0, sizeof o);
        for (int c = 0; c < 3; ++c) o.pos[c] = corner[v][0] * right[c] + h * up[c] + corner[v][1] * at[c] + pos[c];
        std::memcpy(o.normal, up, sizeof o.normal);
        o.uv[0] = uv[v][0];
        o.uv[1] = uv[v][1];
        o.rgba = 0x808080u | (std::uint32_t(alpha & 0xFF) << 24);   // the byte the program sends (u8 store)
    }
}

}  // namespace

bool shadow_strip(const Vehicle::Shadow& s, float k, b3gfx::Vertex out[8]) {
    // RenderAmbientShadow 0x303170
    const float darkness = std::min(1.0f, k * s.darkness);
    const float offset = s.dist - s.radius;                      // lrHeightAboveOffset
    const float opacity = 1.0f - std::min(offset / 1.25f, 1.0f);
    if (opacity <= 0.0f) return false;
    // the frame: up = the ground normal, forward = the car's at row, position = the car's lowered by the distance; the
    // box (+0xE80 sup, +0xE90 inf) and the wheel base (z of wheels 1 / n-2), y = 0, scaled by 1 + 0.4 x offset
    const float pos[3] = {s.ess.r[3][0], s.ess.r[3][1] - s.dist, s.ess.r[3][2]};
    shadow_strip_frame(s.normal, s.ess.r[2], pos, s, 1.0f + 0.4f * offset, int((0.0f + (90.0f - 0.0f) * darkness) * opacity), out);
    return true;
}

void frontend_shadow_strip(const Vehicle::Shadow& s, b3gfx::Vertex out[8]) {
    // CB3ShadowMgr::RenderFrontEndShadow 0x303750 [L nonmatching C, every constant C asm]: up (0, 1, 0), forward the
    // car's at row (+0x20), position (0, 0.005, 0) (not the car's: the front end's car stands at the origin)
    const float up[3] = {0, 1, 0}, pos[3] = {0, 0.005f, 0};
    shadow_strip_frame(up, s.ess.r[2], pos, s, 1.0f, 90, out);
}

void scrape_strip(const ContactFx& c, const ScrapeEmitter& e, std::vector<b3gfx::Vertex>& out) {
    if (e.count < 2) return;
    float col0[4], col1[4], w34, w38;
    std::memcpy(col0, c.scrape_params + 0x00, 16);
    std::memcpy(col1, c.scrape_params + 0x10, 16);
    std::memcpy(&w34, c.scrape_params + 0x34, 4);
    std::memcpy(&w38, c.scrape_params + 0x38, 4);
    const float t = 0.0f;                                      // vf10 = 0: the colour never fades [C 0x376004]
    const float uv = c.scrape_uvs[e.uv & 3];
    const float lift = 0.0254f;                                // D_004E0FA0 [C ELF]
    std::uint32_t rgba = 0;
    for (int ch = 0; ch < 4; ++ch) {
        const float v = (col0[ch] - col0[ch] * t + col1[ch] * t) * 128.0f;   // vaddax / vmsubax / vmaddx, vmulx 128
        int q = v >= 2147483648.0f ? 0x7FFFFFFF : v <= -2147483648.0f ? int(0x80000000u) : int(v);   // FTOI0
        q = std::min(q, ch == 3 ? 128 : 255);                  // pminw with (255, 255, 255, 128)
        rgba |= std::uint32_t(q & 0xFF) << (8 * ch);           // ppach / ppacb
    }
    const float half = ((0.0f + w34) + 0.0f * (w38 - w34)) * 0.5f;   // adda.s / madd.s, mul.s 0.5
    for (int k = 0; k < e.count; ++k) {
        const float* p = e.seg[k][0];
        const float* sd = e.seg[k][1];
        float off[3] = {sd[0] * half * uv, sd[1] * half * uv, sd[2] * half * uv};
        off[1] = off[1] + lift;
        for (int side = 0; side < 2; ++side) {
            b3gfx::Vertex o;
            std::memset(&o, 0, sizeof o);
            for (int a = 0; a < 3; ++a) o.pos[a] = side == 0 ? p[a] - off[a] : p[a] + off[a];
            o.normal[1] = 1;
            o.uv[0] = float(k & 1);
            o.uv[1] = side == 0 ? 0.0f : uv;
            o.rgba = rgba;
            out.push_back(o);
        }
    }
}

bool Effects::load(b3gfx::Device& dev, const std::string& game, std::string* why) {
    std::vector<std::uint8_t> txd;
    if (!b3asset::read_file(game + "/DATA/GLOBAL.TXD", txd)) {
        clear();
        epoch_ = dev.resource_epoch();
        if (why) *why = "cannot read " + game + "/DATA/GLOBAL.TXD";
        return false;
    }
    return load_txd(dev, std::move(txd), why);
}

// load() with GLOBAL.TXD's bytes already read (the same steps)
bool Effects::load_txd(b3gfx::Device& dev, std::vector<std::uint8_t> txd, std::string* why) {
    clear();
    epoch_ = dev.resource_epoch();
    shadow_tex_ = load_global(dev, txd, "blobbyshadow");   // D_004C4550 [C BeginShadowPlaneRendering]
    if (shadow_tex_ == b3gfx::kNone) { if (why) *why = "GLOBAL.TXD has no blobbyshadow"; return false; }
    txd_ = std::move(txd);
    return true;
}

bool Effects::load_shared(b3gfx::Device& dev, const Effects& from) {
    clear();
    epoch_ = dev.resource_epoch();
    if (from.txd_.empty() || from.shadow_tex_ == b3gfx::kNone) return false;
    txd_ = from.txd_;
    shadow_tex_ = from.shadow_tex_;   // the same texture (both go with the device's resources)
    return true;
}

void Effects::sync(b3gfx::Device& dev) {
    if (dev.resource_epoch() == epoch_) return;
    clear();
    epoch_ = dev.resource_epoch();
}

void Effects::clear() {
    prefog_settle();   // a kicked build writes the buffers below: joined first
    shadow_tex_ = b3gfx::kNone;
    shadow_vb_ = shadow_ib_ = b3gfx::kNone;
    for (auto& t : trail_) t = Trail{};
    for (auto& c : trail_cache_) { const TrailCache::Counts n = c.n; c = TrailCache{}; c.n = n; }   // r9C: the buffers are gone
    scrape_ = Trail{};
    spark_ = Trail{};
    if (spark_job_.valid()) spark_job_.wait();   // a worker's build is for the old buffers: dropped
    spark_job_ = {};
    spark_key_ = SparkKey{};   // the cached quads' buffers are gone
    s2a_.vcap = s2a_.icap = 0;   // the sized buffers are gone (the next upload sizes new ones)
    spark_cached_ = false;
    spark_half_ = Trail{};       // the half build's buffers too
    spark_half_key_ = SparkKey{};
    spark_half_cached_ = false;
    spark_half_quads_ = 0;
    spark_draw_half_ = false;
    s60_.vcap = s60_.icap = 0;
    popcorn_ = Trail{};
    pg_.vb = pg_.ib = b3gfx::kNone;   // the packed buffers are gone (packed again at the next frame)
    pg_.ib_sprites = 0;
    pg_.packed = false;
    popcorn_draws_.clear();   // no redraw from buffers that are gone
    particle_ = Trail{};   // the buffers are gone: rebuilt at the next draw
    particle_ident_ = b3gfx::kNone;
    particle_ident_n_ = 0;
    particle_key_ = ParticleKey{};
    particle_draws_.clear();
    flash_ = Trail{};
    headlight_ = Trail{};
    textures_.clear();
    txd_.clear();
    for (auto& m : trail_tex_) m = TexMemo{};   // the ids named released textures
    scrape_tex_ = spark_tex_ = TexMemo{};
    for (auto& m : popcorn_tex_) m = TexMemo{};
    if (b3live::fx_trim_on() || b3live::fx_fill_on()) fx_alpha_mask_clear();   // made again from the next textures
}

b3gfx::TextureId Effects::texture(b3gfx::Device& dev, const std::string& name) {
    sync(dev);   // ids from before a Device::clear_resources are dropped
    const auto it = textures_.find(name);
    if (it != textures_.end()) return it->second;
    const b3gfx::TextureId t = textures_[name] = txd_.empty() || name.empty() ? b3gfx::kNone : load_global(dev, txd_, name.c_str());
    if (t != b3gfx::kNone) add_warm_names({name});
    return t;
}

namespace {
std::mutex g_warm_m;
std::set<std::string> g_warm_names;
}  // namespace
std::set<std::string> Effects::warm_names() {
    std::lock_guard<std::mutex> lk(g_warm_m);
    return g_warm_names;
}
void Effects::add_warm_names(const std::set<std::string>& names) {
    std::lock_guard<std::mutex> lk(g_warm_m);
    g_warm_names.insert(names.begin(), names.end());
}
void Effects::drop_warm_name(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_warm_m);
    g_warm_names.erase(name);
}
std::size_t Effects::sparks_presize_quads() {
    static const std::size_t q = [] {
        const char* e = std::getenv("B3NATIVE_SPARKS_PRESIZE");
        const long n = e && *e ? std::atol(e) : 0;
        return n <= 0 ? std::size_t(0) : n == 1 ? std::size_t(8192) : std::size_t(std::clamp<long>(n, 4096, 65536));
    }();
    return q;
}

// SPARKS_PRESIZE (effects.h): the sized buffers made now (race load), empty (an empty build: zero vertices, index 0)
void Effects::sparks_presize(b3gfx::Device& dev) {
    if (sparks_presize_quads() == 0 || !sparks_cut_on()) return;   // (without the cut each upload is the build's own size)
    sync(dev);
    if (spark_job_.valid()) return;
    // (false: sized already, kept from before; true: the buffers now hold the empty build, so no cached build is drawn)
    const auto make = [&](Trail& t, std::size_t& vcap, std::size_t& icap, const char* what) {
        if (t.vb != b3gfx::kNone && vcap != 0 && t.ib != b3gfx::kNone && icap != 0) return false;
        t.verts.clear();
        t.idx.clear();
        sparks_upload_sized(dev, t, vcap, icap, what);
        return true;
    };
    if (make(spark_, s2a_.vcap, s2a_.icap, "spark (SPARKS_PRESIZE at load)")) {
        spark_cached_ = false;
        spark_key_ = SparkKey{};
    }
    if (sparks60 && make(spark_half_, s60_.vcap, s60_.icap, "half spark (SPARKS_PRESIZE at load)")) {
        spark_half_cached_ = false;
        spark_half_key_ = SparkKey{};
    }
}

void Effects::effects_presize(b3gfx::Device& dev) {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_EFFECTS_PRESIZE"); return e && *e && *e != '0'; }();
    if (!on) return;
    auto pow2 = [](const char* name, std::size_t def, std::size_t lo) {
        const char* e = std::getenv(name);
        std::size_t n = e && *e ? std::size_t(std::clamp(std::atol(e), 0L, 1L << 20)) : def;
        if (n == 0) return std::size_t(0);
        std::size_t p = lo;
        while (p < n) p *= 2;
        return p;
    };
    static const std::size_t kPop = pow2("B3NATIVE_EFFECTS_PRESIZE_POP", 2048, 1024), kFlat = pow2("B3NATIVE_EFFECTS_PRESIZE_FLAT", 8192, 4096);
    std::size_t made_pop = 0, made_flat = 0;
    if (kPop && popcorn_gpu_env() == 1 && dev.popcorn_gpu_ok() && pg_.ib_sprites < kPop) {   // (the grow at its pack: effects.cpp popcorn GPU)
        std::vector<std::uint32_t> idx(6 * kPop);
        for (std::size_t k = 0; k < kPop; ++k) {
            const std::uint32_t b = std::uint32_t(4 * k);
            std::uint32_t* t = idx.data() + 6 * k;
            t[0] = b; t[1] = b + 1; t[2] = b + 2; t[3] = b + 2; t[4] = b + 1; t[5] = b + 3;
        }
        dev.update_index_buffer(pg_.ib, idx.data(), idx.size());
        pg_.ib_sprites = kPop;
        const std::vector<b3gfx::Vertex> z(4 * kPop);   // (nothing drawn from it before a pack writes it)
        dev.update_vertex_buffer(pg_.vb, z.data(), z.size());
        made_pop = kPop;
    }
    if (kFlat && particle_ident_n_ < kFlat) {   // (the grow at the particles' build)
        std::vector<std::uint32_t> id(kFlat);
        for (std::size_t i = 0; i < kFlat; ++i) id[i] = std::uint32_t(i);
        dev.update_index_buffer(particle_ident_, id.data(), id.size());
        particle_ident_n_ = kFlat;
        const std::vector<b3gfx::Vertex> z(kFlat);
        dev.update_vertex_buffer(particle_.vb, z.data(), z.size());
        made_flat = kFlat;
    }
    std::printf("[b3live] FIRST-USE F7 effects presize (B3NATIVE_EFFECTS_PRESIZE 1): popcorn %zu sprites%s, particles %zu vertices\n", made_pop,
                popcorn_gpu_env() == 1 && dev.popcorn_gpu_ok() ? "" : " (popcorn GPU off)", made_flat);
    std::fflush(stdout);
}

void Effects::preload(b3gfx::Device& dev) {
    sparks_presize(dev);   // SPARKS_PRESIZE (default off)
    effects_presize(dev);   // FIRST-USE F7 (B3NATIVE_EFFECTS_PRESIZE; default off)
    if (const char* e = std::getenv("B3_PIPELINE_WARM"); e && e[0] == '0') return;   // (the warm-up's off switch, as in b3gfx)
    for (const std::string& n : warm_names())
        if (texture(dev, n) == b3gfx::kNone) drop_warm_name(n);   // not in this GLOBAL.TXD (any more): not saved again
}

bool Effects::preload_step(b3gfx::Device& dev, double budget_ms) {
    const auto t0 = std::chrono::steady_clock::now();
    if (!preload_on_) {   // (preload's start)
        sparks_presize(dev);
        effects_presize(dev);
        if (const char* e = std::getenv("B3_PIPELINE_WARM"); e && e[0] == '0') return true;
        const std::set<std::string> names = warm_names();
        preload_names_.assign(names.begin(), names.end());
        preload_at_ = 0;
        preload_on_ = true;
    }
    for (std::size_t k = 0; preload_at_ < preload_names_.size(); ++preload_at_, ++k) {
        if (k > 0 && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() >= budget_ms) return false;
        const std::string n = preload_names_[preload_at_];
        if (texture(dev, n) == b3gfx::kNone) drop_warm_name(n);   // (as preload)
    }
    preload_on_ = false;
    std::vector<std::string>().swap(preload_names_);
    preload_at_ = 0;
    return true;
}

b3gfx::TextureId Effects::texture_memo(b3gfx::Device& dev, TexMemo& m, const char* name, std::size_t len) {
    if (m.valid && m.len == len && std::memcmp(m.name, name, len) == 0) return m.id;
    const b3gfx::TextureId id = texture(dev, std::string(name, len));
    m.valid = len <= sizeof m.name;
    if (m.valid) { std::memcpy(m.name, name, len); m.len = len; m.id = id; }
    return id;
}

void Effects::push_shadows(b3gfx::Device& dev, std::vector<b3gfx::DrawItem>& out) {
    if (!verts_.empty() && shadow_tex_ != b3gfx::kNone) {
        dev.update_vertex_buffer(shadow_vb_, verts_.data(), verts_.size());
        dev.update_index_buffer(shadow_ib_, idx_.data(), idx_.size());
        b3gfx::DrawItem d;
        d.vertices = shadow_vb_;
        d.indices = shadow_ib_;
        d.index_count = std::uint32_t(idx_.size());
        d.texture = shadow_tex_;
        d.blend = b3gfx::Blend::kAlpha;
        d.shading = b3gfx::Shading::kTrack;   // MODULATE, TEST_1, fog: the track model's GS stage on untransformed colours
        d.track_type = 0;
        d.gs_test = 0x50003;                  // ATE, ATST ALWAYS, ZTE, ZTST GEQUAL
        d.lighting = 0;
        d.effect = true;
        d.gs_alpha = 0x44;
        d.clamp_uv = true;                    // CLAMP_1 = 5
        out.push_back(d);
    }
}

void Effects::draw_frontend_shadow(b3gfx::Device& dev, const Vehicle::Shadow& s, std::vector<b3gfx::DrawItem>& out) {
    prefog_settle();   // verts_ / idx_ are a kicked build's too
    sync(dev);   // ids from before a Device::clear_resources are dropped
    verts_.clear();
    idx_.clear();
    b3gfx::Vertex v[8];
    frontend_shadow_strip(s, v);
    verts_.insert(verts_.end(), v, v + 8);
    for (std::uint32_t t = 0; t < 6; ++t) { idx_.push_back(t); idx_.push_back(t + 1); idx_.push_back(t + 2); }
    push_shadows(dev, out);
}

// The skid marks of type `ty` as trail_ribbon builds them (the first form): B3_TRAIL_PREP=0's path and the reference of
// r9C's check
void Effects::trails_reference(int ty, const FrameEffects& fx, std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, int* emitters,
                               int* points) {
    verts.clear();
    idx.clear();
    for (const auto& e : fx.trails) {
        if (e->type != ty || e->count < 2) continue;
        b3asset::TrailEmitterInput in;
        in.count = e->count;
        std::memcpy(in.point, e->pt, sizeof in.point);
        std::memcpy(in.side, e->dir, sizeof in.side);
        const b3asset::TrailRibbon rb = b3asset::trail_ribbon(fx.trail_vu[ty], fx.now, in);
        if (rb.points < 2) continue;
        if (emitters) ++*emitters;
        if (points) *points += rb.points;
        const std::uint32_t b = std::uint32_t(verts.size());
        for (const auto& v : rb.verts) {
            b3gfx::Vertex o;
            std::memset(&o, 0, sizeof o);
            std::memcpy(o.pos, v.pos, sizeof o.pos);
            o.normal[1] = 1;
            o.uv[0] = v.s;
            o.uv[1] = v.t;
            o.rgba = std::uint32_t(v.rgba[0]) | std::uint32_t(v.rgba[1]) << 8 | std::uint32_t(v.rgba[2]) << 16 | std::uint32_t(v.rgba[3]) << 24;
            verts.push_back(o);
        }
        for (std::uint32_t k = 0; k + 2 < std::uint32_t(rb.verts.size()); ++k) { idx.push_back(b + k); idx.push_back(b + k + 1); idx.push_back(b + k + 2); }
    }
}

// ---- DT-CUT2 #5 (B3NATIVE_TRAIL_OFFSCREEN, effects.h trail_off_log) ----
namespace {
int trail_off_mode() {   // 0 / 1 / 2, read once (its banner then)
    static const int m = [] {
        const char* e = std::getenv("B3NATIVE_TRAIL_OFFSCREEN");
        const int v = e && *e ? std::atoi(e) : 0;
        const int r = v == 1 || v == 2 ? v : 0;
        if (r != 0) {
            std::printf("[b3live] DT-CUT2 trail offscreen (B3NATIVE_TRAIL_OFFSCREEN %d): skid-mark emitters wholly beyond one clip plane of "
                        "every matrix they are drawn with are not updated%s\n", r, r == 2 ? "; =2: both ways, the old way's vertices used, compared" : "");
            std::fflush(stdout);
        }
        return r;
    }();
    return m;
}
double trail_off_f(std::uint32_t b) { float x; std::memcpy(&x, &b, 4); return double(x); }
// the vertex trails_cached writes for a TrailVertex (its own statements, for =2's state)
void trail_off_vert(const b3asset::TrailVertex& v, b3gfx::Vertex& o) {
    std::memset(&o, 0, sizeof o);
    std::memcpy(o.pos, v.pos, sizeof o.pos);
    o.normal[1] = 1;
    o.uv[0] = v.s;
    o.uv[1] = v.t;
    o.rgba = std::uint32_t(v.rgba[0]) | std::uint32_t(v.rgba[1]) << 8 | std::uint32_t(v.rgba[2]) << 16 | std::uint32_t(v.rgba[3]) << 24;
}
}  // namespace

// DT-CUT2 #5: t's box at trail_prepare. Every vertex point_t makes for point k at age a is base +- sd x hw(a) per axis
// (madd / msub), hw(a) = madd(wx0, wy, a)
// |wx0| + |wy| x max(|amin|, 1), padded (1e-4 relative, PS2 rounding is ~1e-7), and the box padded again.
void Effects::trail_off_box(TrailEnt& t, float now) const {
    t.bx_ok = false;
    const b3asset::TrailPrepared& p = t.prep;
    if (p.n < 2 || p.n > 16 || (p.inv & 0x80000000u) != 0) return;
    const std::uint32_t acc = b3asset::trail_age_acc(p, now);
    double amin = 1.0;
    for (int k = 0; k < p.n; ++k) {
        const double a = trail_off_f(b3asset::trail_age(p, acc, k));
        if (!std::isfinite(a)) return;
        if (a < amin) amin = a;
    }
    amin -= 1e-4 * (std::fabs(amin) + 1.0);
    const double wx0 = trail_off_f(p.wx0), wy = trail_off_f(p.wy);
    if (!std::isfinite(wx0) || !std::isfinite(wy) || std::fabs(wx0) > 1e15 || std::fabs(wy) > 1e15) return;
    const double H = (std::fabs(wx0) + std::fabs(wy) * std::max(std::fabs(amin), 1.0)) * (1.0 + 1e-4) + 1e-6;
    double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
    for (int k = 0; k < p.n; ++k)
        for (int c = 0; c < 3; ++c) {
            const double b = trail_off_f(p.base[k][c]), s = trail_off_f(p.sd[k][c]);
            if (!std::isfinite(b) || !std::isfinite(s) || std::fabs(b) > 1e15 || std::fabs(s) > 1e15) return;
            const double e = std::fabs(s) * H, pad = 1e-4 * (std::fabs(b) + e) + 1e-3;
            lo[c] = std::min(lo[c], b - e - pad);
            hi[c] = std::max(hi[c], b + e + pad);
        }
    for (int c = 0; c < 3; ++c) {
        if (!(std::fabs(lo[c]) < 1e30 && std::fabs(hi[c]) < 1e30)) return;
        t.bx_lo[c] = float(lo[c]);   // (the float rounding, ~6e-8 relative, is far inside the pad)
        t.bx_hi[c] = float(hi[c]);
    }
    t.bx_now = now;
    t.bx_amin = amin;
    t.bx_ok = true;
}

// DT-CUT2 #5: whether t (its kept vertices `ok` at `ages`) is skipped at `now`: every point's vertices made, their ages
// and the clock's inside the box's range
bool Effects::trail_off_skip(const TrailEnt& t, std::uint32_t ok, const std::uint32_t* ages, float now, const TrailOffCams& cams, int plane[2]) const {
    const int n = t.prep.n;
    if (!t.bx_ok || cams.n <= 0 || n < 2 || n > 16) return false;
    const std::uint32_t all = (1u << n) - 1u;
    if ((ok & all) != all) return false;   // (a new entry's zeroed v[], points not kept by a re-prepare: never)
    if (!(now >= t.bx_now)) return false;   // (the clock went back: the new ages may lie below the box's)
    for (int k = 0; k < n; ++k) {   // the stale vertices (drawn instead): their ages inside the box's range
        const double a = trail_off_f(ages[k]);
        if (!(a >= t.bx_amin && a <= 1.0)) return false;
    }
    double c[3], e[3];
    for (int i = 0; i < 3; ++i) {
        c[i] = 0.5 * (double(t.bx_lo[i]) + double(t.bx_hi[i]));
        e[i] = 0.5 * (double(t.bx_hi[i]) - double(t.bx_lo[i]));
    }
    auto holds = [&](const double* a, const double* g) {   // the row's minimum over the box beyond the tolerance
        const double v = a[0] * c[0] + a[1] * c[1] + a[2] * c[2] + a[3] - (std::fabs(a[0]) * e[0] + std::fabs(a[1]) * e[1] + std::fabs(a[2]) * e[2]);
        const double mag = g[0] * (std::fabs(c[0]) + e[0]) + g[1] * (std::fabs(c[1]) + e[1]) + g[2] * (std::fabs(c[2]) + e[2]) + g[3];
        return v > 1e-4 * mag + 1e-6;
    };
    for (int m = 0; m < cams.n && m < 2; ++m) {
        int found = -1;
        for (int p = 0; p < 4 && found < 0; ++p)
            if (holds(cams.row[m][p], cams.mag[m][p]) && holds(cams.row[m][p + 4], cams.mag[m][p + 4])) found = p;
        if (found < 0 && holds(cams.row[m][8], cams.mag[m][8])) found = 4;
        if (found < 0) return false;
        plane[m] = found;
    }
    return true;
}

void Effects::trail_off_log(bool at_exit) {
    const int m = trail_off_mode();
    if (m == 0) return;
    TrailOffCounts s;
    for (const TrailOffCounts& q : trail_off_n_) {
        s.emitters += q.emitters; s.nocam += q.nocam; s.skipped += q.skipped; s.points += q.points;
        s.checked += q.checked; s.bad += q.bad; s.outside_bad += q.outside_bad;
    }
    auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    if (m == 2)
        std::printf("[b3live] DT-CUT2 trail offscreen (B3NATIVE_TRAIL_OFFSCREEN 2)%s: %llu frames, %llu emitters without cameras; check %llu emitters, "
                    "%llu skipped (%llu points), %llu differ, %llu outside-proof fails (%llu compared)\n", at_exit ? " at exit" : "", u(trail_off_frames_),
                    u(s.nocam), u(s.emitters), u(s.skipped), u(s.points), u(s.bad), u(s.outside_bad), u(s.checked));
    else
        std::printf("[b3live] DT-CUT2 trail offscreen (B3NATIVE_TRAIL_OFFSCREEN 1)%s: %llu frames, %llu emitters (%llu without cameras), %llu skipped "
                    "(%llu points)\n", at_exit ? " at exit" : "", u(trail_off_frames_), u(s.emitters), u(s.nocam), u(s.skipped), u(s.points));
    std::fflush(stdout);
}

// r9C (effects.h TrailCache): the list dlworld fix 5 builds, the same bytes, from what is kept
void Effects::trails_cached(int ty, const FrameEffects& fx, EffectStats* stats, bool& vdirty, bool& idirty,
                            std::vector<b3asset::TrailVertex>& scratch, const TrailOffCams* off) {
    // B3_TRAIL_HW (default 1; 0: ref's operations): the points on the float unit (b3asset::trail_update), the same bits
    static const bool trail_hw = [] { const char* e = std::getenv("B3_TRAIL_HW"); return !(e && *e == '0'); }() && b3asset::trail_hw_available();
    static const int off_run = trail_off_mode();   // DT-CUT2 #5
    TrailCache& c = trail_cache_[ty];
    Trail& tr = trail_[ty];
    const std::uint64_t fr = ++c.frame;   // (from 2: a new entry's seen 0 never reads as "the list before")
    const std::uint32_t* params = fx.trail_vu[ty];
    c.list.clear();
    if (scratch.size() < 32) scratch.resize(32);
    if (off_run == 2 && scratch.size() < 64) scratch.resize(64);   // DT-CUT2 #5 =2: the cut way's points in [32, 64)
    std::vector<std::unique_ptr<TrailEnt>> dups;   // an address listed twice (not expected)
    std::size_t total = 0;
    bool changed = false;
    for (const auto& e : fx.trails) {
        if (e->type != ty || e->count < 2) continue;
        std::unique_ptr<TrailEnt>& slot = c.ents[e->id];
        if (!slot) slot = std::make_unique<TrailEnt>();
        TrailEnt* tp = slot.get();
        if (tp->seen == fr) { dups.push_back(std::make_unique<TrailEnt>()); tp = dups.back().get(); }
        TrailEnt& t = *tp;
        const bool placed = t.seen + 1 == fr && t.at == total;   // its vertices already sit here in the list
        t.seen = fr;
        if (t.e != e || std::memcmp(t.params, params, sizeof t.params) != 0) {
            b3asset::TrailEmitterInput in;
            in.count = e->count;
            std::memcpy(in.point, e->pt, sizeof in.point);
            std::memcpy(in.side, e->dir, sizeof in.side);
            b3asset::TrailPrepared np;
            b3asset::trail_prepare(params, in, np);
            // the points whose inputs are the same keep their vertices (a point's vertices: its time, base and side,
            // the type's width and colour terms, its index and its age)
            std::uint32_t keep = 0;
            const b3asset::TrailPrepared& op = t.prep;
            if (t.e && np.inv == op.inv && np.wx0 == op.wx0 && np.wy == op.wy && std::memcmp(np.col0, op.col0, sizeof np.col0) == 0 &&
                std::memcmp(np.cold, op.cold, sizeof np.cold) == 0) {
                const int m = std::min(np.n, op.n);
                for (int k = 0; k < m; ++k)
                    if (((t.ok >> k) & 1u) && np.t[k] == op.t[k] && std::memcmp(np.base[k], op.base[k], sizeof np.base[k]) == 0 &&
                        std::memcmp(np.sd[k], op.sd[k], sizeof np.sd[k]) == 0)
                        keep |= 1u << k;
            }
            if (off_run == 2) {   // DT-CUT2 #5 =2: the cut way's state keeps its points by the same rule on its own bits
                if (!t.off2) t.off2 = std::make_unique<TrailEnt::Off2>();
                std::uint32_t keep2 = 0;
                if (t.e && np.inv == op.inv && np.wx0 == op.wx0 && np.wy == op.wy && std::memcmp(np.col0, op.col0, sizeof np.col0) == 0 &&
                    std::memcmp(np.cold, op.cold, sizeof np.cold) == 0) {
                    const int m = std::min(np.n, op.n);
                    for (int k = 0; k < m; ++k)
                        if (((t.off2->ok >> k) & 1u) && np.t[k] == op.t[k] && std::memcmp(np.base[k], op.base[k], sizeof np.base[k]) == 0 &&
                            std::memcmp(np.sd[k], op.sd[k], sizeof np.sd[k]) == 0)
                            keep2 |= 1u << k;
                }
                t.off2->ok = keep2;
            }
            t.prep = np;
            t.e = e;
            std::memcpy(t.params, params, sizeof t.params);
            t.ok = keep;
            if (off_run != 0) trail_off_box(t, fx.now);   // DT-CUT2 #5: the box for this prep
        }
        const int pts = t.prep.n;
        if (pts < 2) { t.seen = 0; continue; }   // not in the list: not placed
        if (stats) { ++stats->trail_emitters; stats->trail_points += pts; }
        b3asset::TrailVertex* tv = scratch.data();   // (32: no per-emitter zeroing of a local array)
        // DT-CUT2 #5 (effects.h trail_off_log): =1 an emitter beyond one plane of every camera is not updated (t.v /
        // t.a / t.ok as they are)
        bool off_skip = false, off_cut = false;
        TrailEnt::Off2* off2 = nullptr;
        int off_plane[2] = {-1, -1};
        if (off_run != 0) {
            TrailOffCounts& on = trail_off_n_[ty];
            ++on.emitters;
            if (!off) ++on.nocam;
            off2 = off_run == 2 ? t.off2.get() : nullptr;
            const bool cut = off != nullptr && (off_run == 1 ? trail_off_skip(t, t.ok, t.a, fx.now, *off, off_plane)
                                                             : off2 != nullptr && trail_off_skip(t, off2->ok, off2->a, fx.now, *off, off_plane));
            off_cut = cut;
            if (cut) {
                ++on.skipped;
                on.points += std::uint64_t(pts);
            }
            if (off_run == 1) off_skip = cut;
            else if (off2 != nullptr && !cut) {   // =2: the cut way's update (its own ages and kept bits)
                b3asset::TrailVertex* tv2 = scratch.data() + 32;
                const std::uint32_t done2 = b3asset::trail_update(t.prep, fx.now, off2->ok, off2->a, tv2, trail_hw);
                for (int k = 0; k < pts; ++k)
                    if ((done2 >> k) & 1u)
                        for (int s = 0; s < 2; ++s) trail_off_vert(tv2[2 * k + s], off2->v[2 * k + s]);
                off2->ok |= done2;
            }
        }
        const std::uint32_t done = off_skip ? 0u : b3asset::trail_update(t.prep, fx.now, t.ok, t.a, tv, trail_hw);
        const bool wrote = done != 0;
        for (int k = 0; k < pts; ++k) {
            if (!((done >> k) & 1u)) { ++c.n.pts_kept; continue; }
            ++c.n.pts_eval;
            for (int s = 0; s < 2; ++s) {
                const b3asset::TrailVertex& v = tv[2 * k + s];
                b3gfx::Vertex& o = t.v[2 * k + s];
                std::memset(&o, 0, sizeof o);
                std::memcpy(o.pos, v.pos, sizeof o.pos);
                o.normal[1] = 1;
                o.uv[0] = v.s;
                o.uv[1] = v.t;
                o.rgba = std::uint32_t(v.rgba[0]) | std::uint32_t(v.rgba[1]) << 8 | std::uint32_t(v.rgba[2]) << 16 | std::uint32_t(v.rgba[3]) << 24;
            }
        }
        t.ok |= done;
        const std::size_t nv = std::size_t(pts) * 2;
        if (off2 != nullptr) {   // DT-CUT2 #5 =2: the cut way against the old way's vertices (those used)
            static std::atomic<int> off_prints{0};
            TrailOffCounts& on = trail_off_n_[ty];
            ++on.checked;
            if (!off_cut) {   // updated both ways: the same bytes
                if (std::memcmp(off2->v, t.v, nv * sizeof(b3gfx::Vertex)) != 0) {
                    ++on.bad;
                    std::size_t at = 0;
                    while (at < nv && std::memcmp(&off2->v[at], &t.v[at], sizeof(b3gfx::Vertex)) == 0) ++at;
                    if (off_prints.fetch_add(1, std::memory_order_relaxed) < 8)
                        std::printf("[b3live] DT-CUT2 trail offscreen check (B3NATIVE_TRAIL_OFFSCREEN 2): type %d emitter %u (%d points) differs at "
                                    "vertex %zu: (%.4f %.4f %.4f) rgba %08x, the old way (%.4f %.4f %.4f) rgba %08x (now %.5f)\n", ty, e->id, pts, at,
                                    double(off2->v[at].pos[0]), double(off2->v[at].pos[1]), double(off2->v[at].pos[2]), unsigned(off2->v[at].rgba),
                                    double(t.v[at].pos[0]), double(t.v[at].pos[1]), double(t.v[at].pos[2]), unsigned(t.v[at].rgba), double(fx.now));
                }
            } else if (off != nullptr) {   // skipped: every vertex drawn either way
                int bad_m = -1, bad_p = -1;
                std::size_t bad_at = 0;
                const b3gfx::Vertex* bad_v = nullptr;
                auto beyond = [](const double* a, const float* q) {
                    return a[0] * double(q[0]) + a[1] * double(q[1]) + a[2] * double(q[2]) + a[3] > 0.0;
                };
                for (int m = 0; m < off->n && m < 2 && bad_v == nullptr; ++m) {
                    const int p = off_plane[m];
                    for (int w = 0; w < 2 && bad_v == nullptr; ++w) {
                        const b3gfx::Vertex* vs = w == 0 ? t.v : off2->v;
                        for (std::size_t k = 0; k < nv; ++k) {
                            const bool ok = p >= 0 && p < 4 ? beyond(off->row[m][p], vs[k].pos) && beyond(off->row[m][p + 4], vs[k].pos)
                                                            : p == 4 && beyond(off->row[m][8], vs[k].pos);
                            if (!ok) { bad_m = m; bad_p = p; bad_at = k; bad_v = &vs[k]; break; }
                        }
                    }
                }
                if (bad_v != nullptr) {
                    ++on.outside_bad;
                    if (off_prints.fetch_add(1, std::memory_order_relaxed) < 8)
                        std::printf("[b3live] DT-CUT2 trail offscreen check (B3NATIVE_TRAIL_OFFSCREEN 2): type %d emitter %u (%d points) skipped but "
                                    "its %s vertex %zu (%.4f %.4f %.4f) is not beyond plane %d of camera %d (box (%.3f %.3f %.3f)-(%.3f %.3f %.3f), "
                                    "now %.5f)\n", ty, e->id, pts, bad_v == &t.v[bad_at] ? "new" : "stale", bad_at, double(bad_v->pos[0]),
                                    double(bad_v->pos[1]), double(bad_v->pos[2]), bad_p, bad_m, double(t.bx_lo[0]), double(t.bx_lo[1]),
                                    double(t.bx_lo[2]), double(t.bx_hi[0]), double(t.bx_hi[1]), double(t.bx_hi[2]), double(fx.now));
                }
            }
        }
        if (tr.verts.size() < total + nv) tr.verts.resize(total + nv);   // (never shrunk before the end: later emitters' vertices stay)
        if (wrote || !placed) {
            std::memcpy(tr.verts.data() + total, t.v, nv * sizeof(b3gfx::Vertex));
            changed = true;
            ++c.n.copies;
        } else ++c.n.in_place;
        t.at = total;
        total += nv;
        c.list.push_back(&t);
    }
    if (tr.verts.size() != total) { tr.verts.resize(total); changed = true; }
    if (!dups.empty()) for (auto& kv : c.ents) kv.second->seen = 0;   // (nothing counts as in place next time)
    if (changed) c.vb_sent = false;
    // the index list: a function of the emitters' vertex counts alone
    bool same = c.sig.size() == c.list.size();
    for (std::size_t j = 0; same && j < c.list.size(); ++j) same = c.sig[j] == std::uint16_t(c.list[j]->prep.n);
    if (!same) {
        c.sig.resize(c.list.size());
        std::size_t ni = 0;
        for (std::size_t j = 0; j < c.list.size(); ++j) {
            c.sig[j] = std::uint16_t(c.list[j]->prep.n);
            ni += 3 * (2 * std::size_t(c.sig[j]) - 2);
        }
        tr.idx.resize(ni);
        std::uint32_t* o = tr.idx.data();
        std::uint32_t b = 0;
        for (const std::uint16_t n : c.sig) {
            const std::uint32_t nv = 2u * n;
            for (std::uint32_t k = 0; k + 2 < nv; ++k) { *o++ = b + k; *o++ = b + k + 1; *o++ = b + k + 2; }
            b += nv;
        }
        c.ib_sent = false;
    }
    c.list.clear();   // (dups die here)
    vdirty = !c.vb_sent;
    idirty = !c.ib_sent;
}

// effects.h prefog_kick: draw()'s car shadow strips
void Effects::shadow_strips(const PreFogIn& in, std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx) {
    verts.clear();
    idx.clear();
    const FrameEffects& fx = *in.fx;
    const std::vector<Vehicle>& vehicles = *in.vehicles;
    const std::vector<float>* fades = in.fades;
    if (!(fx.shadows_on && in.shadows)) return;   // CAR SHADOWS
    for (std::size_t n = 0; n < vehicles.size(); ++n) {
        const Vehicle& v = vehicles[n];
        if (!v.shadow.cast) continue;
        b3gfx::Vertex s[8];
        if (!shadow_strip(v.shadow, fx.shadow_k, s)) continue;
        if (fades && n < fades->size() && (*fades)[n] < 1.0f) {   // traffic-popin: the shadow fades with its car
            const float a = (*fades)[n];
            if (!(a > 0.0f)) continue;
            for (auto& q : s) q.rgba = (q.rgba & 0xFFFFFFu) | (std::uint32_t(float(q.rgba >> 24) * a) << 24);
        }
        const std::uint32_t b = std::uint32_t(verts.size());
        verts.insert(verts.end(), s, s + 8);
        for (std::uint32_t t = 0; t < 6; ++t) { idx.push_back(b + t); idx.push_back(b + t + 1); idx.push_back(b + t + 2); }
    }
}

// draw()'s scrape strips (list order) into `verts` / `idx`, counted into `st`
void Effects::scrape_strips(const ContactFx& c, std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, EffectStats* st) {
    verts.clear();
    idx.clear();
    for (const auto& e : c.scrapes) {
        const std::uint32_t b = std::uint32_t(verts.size());
        scrape_strip(c, *e, verts);
        const std::uint32_t n = std::uint32_t(verts.size()) - b;
        if (n == 0) continue;
        if (st) { ++st->scrape_emitters; st->scrape_segments += e->count; }
        for (std::uint32_t k = 0; k + 2 < n; ++k) { idx.push_back(b + k); idx.push_back(b + k + 1); idx.push_back(b + k + 2); }
    }
}

// draw()'s early returns, decided from the frame alone (the gates the parts build under)
void Effects::prefog_gates(const PreFogIn& in, PreFogOut& o) {
    o = PreFogOut{};
    const FrameEffects& fx = *in.fx;
    if (!fx.valid) return;
    o.valid = true;
    if (!fx.effects_on) return;
    o.effects = true;
    const ContactFx& c = fx.contact;
    o.scrape = in.particles && in.scrapes && c.scrapes_valid && c.scrape_gate;   // SCRAPES
}

// part k of draw()'s vertex half (no device call, no texture lookup): what draw() built in place before, each into its
// own buffers and counts
void Effects::prefog_part(int k, const PreFogIn& in, PreFogOut& o, bool* lights_done, std::vector<b3asset::TrailVertex>& scratch) {
    const FrameEffects& fx = *in.fx;
    static const bool trail_prep_on = [] { const char* e = std::getenv("B3_TRAIL_PREP"); return !(e && *e == '0'); }();
    static const bool trail_check = [] { const char* e = std::getenv("B3_TRAIL_CHECK"); return e && *e == '1'; }();
    static const bool trail_cache_on = [] { const char* e = std::getenv("B3_TRAIL_CACHE"); return !(e && *e == '0'); }();
    static const bool trail_cache_check = [] { const char* e = std::getenv("B3_TRAIL_CACHE_CHECK"); return e && *e == '1'; }();
    const bool cached = trail_prep_on && trail_cache_on;
    if (k == 0) {   // CB3ShadowMgr::RenderShadows
        if (!o.valid) return;
        shadow_strips(in, verts_, idx_);
        o.shadow_st.shadows = int(verts_.size() / 8);
        return;
    }
    if (k >= 1 && k <= 5) {
        // Skid marks: CB3EffectsManager::RenderPreFogEffects 0x2620C0 -> func_002BD560 ->
        // CB3TrailRenderer::Render 0x2F3600 per type 0..4 (list order)
        if (!o.effects || !in.trails) return;   // SKID MARKS
        if (!cached && k != 1) return;
        const int ty0 = cached ? k - 1 : 0, ty1 = cached ? k : 5;
        for (int ty = ty0; ty < ty1; ++ty) {
        EffectStats* stats = &o.trail_st[ty];
        Trail& tr = trail_[ty];
        bool vdirty = true, idirty = true;
        {
        B3PERF_SCOPE(kFxTrails);   // r9C: the trail share of dl_world (its uploads are kUpload)
        if (cached) {   // r9C (effects.h TrailCache)
            trails_cached(ty, fx, stats, vdirty, idirty, scratch, in.off);   // (the kick's)
            if (trail_cache_check) {
                TrailCache& c = trail_cache_[ty];
                std::vector<b3gfx::Vertex> rv;
                std::vector<std::uint32_t> ri;
                trails_reference(ty, fx, rv, ri, nullptr, nullptr);
                const bool vs = rv.size() == tr.verts.size() && (rv.empty() || std::memcmp(rv.data(), tr.verts.data(), rv.size() * sizeof rv[0]) == 0);
                const bool is = ri == tr.idx;
                // what a skipped upload leaves in the buffer: the vertices last sent
                const bool ss = vdirty || (c.sent.size() == tr.verts.size() && (tr.verts.empty() || std::memcmp(c.sent.data(), tr.verts.data(), tr.verts.size() * sizeof tr.verts[0]) == 0));
                ++c.n.checked;
                if (!vs || !is || !ss)
                    std::fprintf(stderr, "[b3live] trail cache check: type %d differs (verts %d, idx %d, sent %d; %zu / %zu verts) (%llu of %llu)\n", ty, int(!vs), int(!is),
                                 int(!ss), tr.verts.size(), rv.size(), static_cast<unsigned long long>(++c.n.bad), static_cast<unsigned long long>(c.n.checked));
                else if (c.n.checked % 10000 == 0)
                    std::fprintf(stderr, "[b3live] trail cache check: type %d: %llu lists, %llu differ; uploads skipped %llu verts, %llu idx\n", ty,
                                 static_cast<unsigned long long>(c.n.checked), static_cast<unsigned long long>(c.n.bad), static_cast<unsigned long long>(c.n.v_skips),
                                 static_cast<unsigned long long>(c.n.i_skips));
            }
        } else {
        tr.verts.clear();
        tr.idx.clear();
        if (trail_prep_on) {   // dlworld fix 5: the cached clock-independent part, the vertices straight into the list
            std::vector<TrailPrep>& cache = trail_prep_[ty];
            std::size_t j = 0;
            if (scratch.size() < 32) scratch.resize(32);
            for (const auto& e : fx.trails) {
                if (e->type != ty || e->count < 2) continue;
                if (j == cache.size()) cache.emplace_back();
                TrailPrep& tp = cache[j++];
                if (tp.e != e || std::memcmp(tp.params, fx.trail_vu[ty], sizeof tp.params) != 0) {
                    b3asset::TrailEmitterInput in;
                    in.count = e->count;
                    std::memcpy(in.point, e->pt, sizeof in.point);
                    std::memcpy(in.side, e->dir, sizeof in.side);
                    b3asset::trail_prepare(fx.trail_vu[ty], in, tp.prep);
                    tp.e = e;
                    std::memcpy(tp.params, fx.trail_vu[ty], sizeof tp.params);
                }
                const int pts = tp.prep.n;
                if (pts < 2) continue;
                b3asset::trail_eval(tp.prep, fx.now, scratch.data());
                const std::size_t nv = std::size_t(pts) * 2;
                if (trail_check) {
                    b3asset::TrailEmitterInput in;
                    in.count = e->count;
                    std::memcpy(in.point, e->pt, sizeof in.point);
                    std::memcpy(in.side, e->dir, sizeof in.side);
                    const b3asset::TrailRibbon rb = b3asset::trail_ribbon(fx.trail_vu[ty], fx.now, in);
                    bool same = rb.points == pts && rb.verts.size() == nv;
                    for (std::size_t k = 0; same && k < nv; ++k) {
                        const b3asset::TrailVertex &x = rb.verts[k], &y = scratch[k];
                        same = std::memcmp(x.pos, y.pos, sizeof x.pos) == 0 && std::memcmp(x.colour, y.colour, sizeof x.colour) == 0 &&
                               std::memcmp(x.rgba, y.rgba, sizeof x.rgba) == 0 && x.s == y.s && x.t == y.t && x.kick == y.kick &&
                               x.point == y.point && x.edge == y.edge;
                    }
                    ++trail_checked_;
                    if (!same) std::fprintf(stderr, "[b3live] trail check: emitter %u type %d differs (%llu of %llu)\n", e->id, ty,
                                            static_cast<unsigned long long>(++trail_bad_), static_cast<unsigned long long>(trail_checked_));
                    else if (trail_checked_ % 10000 == 0)
                        std::fprintf(stderr, "[b3live] trail check: %llu emitters, %llu differ\n", static_cast<unsigned long long>(trail_checked_),
                                     static_cast<unsigned long long>(trail_bad_));
                }
                if (stats) { ++stats->trail_emitters; stats->trail_points += pts; }
                const std::uint32_t b = std::uint32_t(tr.verts.size());
                tr.verts.resize(b + nv);
                for (std::size_t k = 0; k < nv; ++k) {
                    const b3asset::TrailVertex& v = scratch[k];
                    b3gfx::Vertex& o = tr.verts[b + k];
                    std::memset(&o, 0, sizeof o);
                    std::memcpy(o.pos, v.pos, sizeof o.pos);
                    o.normal[1] = 1;
                    o.uv[0] = v.s;
                    o.uv[1] = v.t;
                    o.rgba = std::uint32_t(v.rgba[0]) | std::uint32_t(v.rgba[1]) << 8 | std::uint32_t(v.rgba[2]) << 16 | std::uint32_t(v.rgba[3]) << 24;
                }
                for (std::uint32_t k = 0; k + 2 < std::uint32_t(nv); ++k) { tr.idx.push_back(b + k); tr.idx.push_back(b + k + 1); tr.idx.push_back(b + k + 2); }
            }
            cache.resize(j);   // emitters gone: their entries (and objects) let go
        }
        if (!trail_prep_on) trails_reference(ty, fx, tr.verts, tr.idx, stats ? &stats->trail_emitters : nullptr, stats ? &stats->trail_points : nullptr);
        }
        }
        o.vdirty[ty] = vdirty;
        o.idirty[ty] = idirty;
        o.trail_built[ty] = true;
        }
        return;
    }
    if (k == 6) {
        // Scrapes: RenderPreFogEffects 0x2620C0 -> CB3ScrapeSystem::Render 0x375AA0 when the view's race car +0x18EA is
        // set
        if (o.scrape) scrape_strips(fx.contact, scrape_.verts, scrape_.idx, &o.scrape_st);
        return;
    }
    if (k == 7 && in.lights) {   // night mode's headlight pools (draw_headlights)
        headlight_quads(*in.vehicles, in.shape, in.colour, in.light_fades, headlight_);
        if (lights_done) *lights_done = true;
    }
}

// the parts not yet taken, one by one (each side its own trail scratch)
void Effects::prefog_claim(bool helper) {
    std::vector<b3asset::TrailVertex>& scratch = helper ? trail_scratch_h_ : trail_scratch_;
    for (;;) {
        const int k = pf_.next.v.fetch_add(1, std::memory_order_acq_rel);
        if (k >= kPreFogParts) break;
        prefog_part(k, pf_.in, pf_.out, &pf_.lights_done, scratch);
        if (helper) pf_.helper_parts.v.fetch_add(1, std::memory_order_relaxed);
    }
}

void Effects::draw(b3gfx::Device& dev, const std::vector<Vehicle>& vehicles, const FrameEffects& fx, std::vector<b3gfx::DrawItem>& out,
                   EffectStats* stats, const std::vector<float>* fades) {
    // the build kicked for these objects and settings taken (joined first: sync may clear what it wrote)
    PreFogIn in;
    in.vehicles = &vehicles;
    in.fx = &fx;
    in.fades = fades;
    in.draw_on = true;
    in.shadows = shadows;
    in.trails = trails;
    in.scrapes = scrapes;
    in.particles = particles;
    prefog_join();
    const PreFogIn& k = pf_.in;
    const bool have = pf_.joined && k.draw_on && k.vehicles == &vehicles && k.fx == &fx && k.fades == fades && k.shadows == shadows &&
                      k.trails == trails && k.scrapes == scrapes && k.particles == particles && k.epoch == dev.resource_epoch();
    sync(dev);   // ids from before a Device::clear_resources are dropped
    PreFogOut built;
    const PreFogOut* o = &built;
    if (have) {
        o = &pf_.out;
        ++pfs_.draws_used;
        static const int check_every = [] { const char* e = std::getenv("B3NATIVE_FX_OFFCORE_CHECK"); return e ? std::max(0, std::atoi(e)) : 0; }();
        if (check_every > 0 && pf_.helper && pfs_.helper % std::uint64_t(check_every) == 0) prefog_check(pf_.in, pf_.out);
    } else {
        if (pf_.joined && k.draw_on) ++pfs_.missed;
        prefog_gates(in, built);
        for (int part = 0; part < 7; ++part) prefog_part(part, in, built, nullptr, trail_scratch_);   // (7: the headlights' own)
    }
    if (trail_off_mode() != 0 && ++trail_off_frames_ % 1200 == 0) trail_off_log(false);   // DT-CUT2 #5 (the parts done: joined / built here)
    if (!o->valid) return;
    if (stats) {
        stats->shadows = o->shadow_st.shadows;
        for (const EffectStats& t : o->trail_st) {
            stats->trail_emitters += t.trail_emitters;
            stats->trail_points += t.trail_points;
        }
        stats->scrape_emitters += o->scrape_st.scrape_emitters;
        stats->scrape_segments += o->scrape_st.scrape_segments;
    }
    push_shadows(dev, out);
    if (!o->effects) return;
    static const bool trail_prep_on = [] { const char* e = std::getenv("B3_TRAIL_PREP"); return !(e && *e == '0'); }();
    static const bool trail_cache_on = [] { const char* e = std::getenv("B3_TRAIL_CACHE"); return !(e && *e == '0'); }();
    static const bool trail_cache_check = [] { const char* e = std::getenv("B3_TRAIL_CACHE_CHECK"); return e && *e == '1'; }();
    const bool cached = trail_prep_on && trail_cache_on;
    for (int ty = 0; ty < 5; ++ty) {
        if (!o->trail_built[ty]) continue;
        Trail& tr = trail_[ty];
        const bool vdirty = o->vdirty[ty], idirty = o->idirty[ty];
        if (tr.idx.empty()) continue;
        const b3gfx::TextureId tex = texture_memo(dev, trail_tex_[ty], fx.trail_name[ty], strnlen(fx.trail_name[ty], 16));
        TrailCache& tc = trail_cache_[ty];
        if (vdirty) {
            dev.update_vertex_buffer(tr.vb, tr.verts.data(), tr.verts.size());
            if (cached) { tc.vb_sent = true; if (trail_cache_check) tc.sent = tr.verts; }
        } else ++tc.n.v_skips;
        if (idirty) {
            dev.update_index_buffer(tr.ib, tr.idx.data(), tr.idx.size());
            if (cached) tc.ib_sent = true;
        } else ++tc.n.i_skips;
        b3gfx::DrawItem d;
        d.vertices = tr.vb;
        d.indices = tr.ib;
        d.index_count = std::uint32_t(tr.idx.size());
        d.texture = tex;
        d.textured = tex != b3gfx::kNone;
        d.blend = b3gfx::Blend::kAlpha;
        d.shading = b3gfx::Shading::kTrack;
        d.gs_test = 0;                        // the trail code sets no TEST_1 [C 0x2F38B0 / 0x2F3600]
        d.lighting = 0;
        d.effect = true;
        d.gs_alpha = std::uint8_t(fx.trail_alpha[ty] & 0xFF);
        if (((d.gs_alpha >> 4) & 3) == 2) d.blend_fix = float(fx.trail_alpha[ty] >> 24) / 128.0f;   // C = FIX
        d.clamp_uv = true;                    // s, t stay in [0, 1]; CLAMP_1 at that point not known [G]
        out.push_back(d);
    }
    if (!o->scrape) return;
    const ContactFx& c = fx.contact;
    if (scrape_.idx.empty()) return;
    const char* name = reinterpret_cast<const char*>(c.scrape_params + 0x20);
    const b3gfx::TextureId tex = texture_memo(dev, scrape_tex_, name, strnlen(name, 12));
    dev.update_vertex_buffer(scrape_.vb, scrape_.verts.data(), scrape_.verts.size());
    dev.update_index_buffer(scrape_.ib, scrape_.idx.data(), scrape_.idx.size());
    b3gfx::DrawItem d;
    d.vertices = scrape_.vb;
    d.indices = scrape_.ib;
    d.index_count = std::uint32_t(scrape_.idx.size());
    d.texture = tex;
    d.textured = tex != b3gfx::kNone;
    d.blend = b3gfx::Blend::kAlpha;
    d.shading = b3gfx::Shading::kTrack;
    d.gs_test = 0x5000B;                      // ATE, ATST GEQUAL, AREF 0 (passes), ZTE, ZTST GEQUAL
    d.lighting = 0;
    d.effect = true;
    d.gs_alpha = 0x44;
    d.clamp_uv = false;                       // CLAMP_1 0 (REPEAT) [C BeginRendering 0x365640]
    out.push_back(d);
}

// ---- effects.h prefog_kick ----
namespace {
bool fx_offcore_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_FX_OFFCORE"); return !(e && *e == '0'); }();
    return on;
}
}  // namespace

void Effects::prefog_kick(b3gfx::Device& dev, const std::vector<Vehicle>& vehicles, const FrameEffects& fx, const std::vector<float>* fades,
                          bool draw_on, bool lights, const float* shape, const float* colour, const std::vector<float>* light_fades,
                          const float* off_vp, const float* off_vp2) {
    if (!fx_offcore_on()) return;
    prefog_settle();   // (one at a time; none is pending here in practice)
    pf_.joined = false;
    pf_.lights_done = false;
    if (!draw_on && !lights) return;
    // a device whose resources were cleared since the last draw: draw's sync clears the buffers first, so built there
    if (dev.resource_epoch() != epoch_) { ++pfs_.refused; return; }
    if (!fxpre_helper_) fxpre_helper_ = std::make_unique<SideWorker>("fxpre", "B3NATIVE_FX_OFFCORE_CORE", "23", "B3NATIVE_FX_OFFCORE_PRIO", 1);
    if (!fxpre_helper_->ok()) { ++pfs_.refused; return; }
    PreFogIn& in = pf_.in;
    in = PreFogIn{};
    in.vehicles = &vehicles;
    in.fx = &fx;
    in.fades = fades;
    in.light_fades = light_fades;
    in.draw_on = draw_on;
    in.lights = lights && shape && colour;
    in.shadows = shadows;
    in.trails = trails;
    in.scrapes = scrapes;
    in.particles = particles;
    if (in.lights) {
        std::memcpy(in.shape, shape, sizeof in.shape);
        std::memcpy(in.colour, colour, sizeof in.colour);
    }
    in.epoch = epoch_;
    if (trail_off_mode() != 0 && off_vp != nullptr) {   // DT-CUT2 #5: the skid marks' matrices as plane rows
        TrailOffCams& oc = off_cams_;
        oc.n = 0;
        bool finite = true;
        for (const float* V : {off_vp, off_vp2}) {
            if (V == nullptr) continue;
            for (int i = 0; i < 16; ++i) finite = finite && std::isfinite(V[i]);
            const int m = oc.n++;
            for (int p = 0; p < 4; ++p) {   // -x - w, x - w, -y - w, y - w; then with the guard band's 1.02 w
                const int ax = p >> 1;
                const double s = (p & 1) ? 1.0 : -1.0;
                for (int gi = 0; gi < 2; ++gi) {
                    const double g = gi ? 1.02 : 1.0;
                    for (int j = 0; j < 4; ++j) {
                        oc.row[m][p + 4 * gi][j] = s * double(V[4 * j + ax]) - g * double(V[4 * j + 3]);
                        oc.mag[m][p + 4 * gi][j] = std::fabs(double(V[4 * j + ax])) + g * std::fabs(double(V[4 * j + 3]));
                    }
                }
            }
            for (int j = 0; j < 4; ++j) {   // -w (behind the eye)
                oc.row[m][8][j] = -double(V[4 * j + 3]);
                oc.mag[m][8][j] = std::fabs(double(V[4 * j + 3]));
            }
        }
        if (!finite) oc.n = 0;
        in.off = oc.n > 0 ? &oc : nullptr;
    }
    prefog_gates(in, pf_.out);
    if (!in.draw_on) pf_.out.valid = pf_.out.effects = pf_.out.scrape = false;   // (the headlights alone)
    pf_.ns = 0;
    pf_.helper = false;
    pf_.next.v.store(0, std::memory_order_relaxed);
    pf_.helper_parts.v.store(0, std::memory_order_relaxed);
    pf_.on = true;
    fxpre_helper_->kick(&Effects::prefog_job, this);
    ++pfs_.kicks;
}

void Effects::prefog_job(void* self) {
    Effects& e = *static_cast<Effects*>(self);
    const std::uint64_t t0 = b3perf::now_ns();
    e.prefog_claim(true);
    e.pf_.ns = b3perf::now_ns() - t0;
}

// the kicked build done (waited for when the helper runs it; run here when it has not started); its results stay for
// the draws that match it (pf_.joined)
void Effects::prefog_join() {
    if (!pf_.on) return;
    const std::uint64_t h0 = b3perf::now_ns();
    const bool took = !fxpre_helper_ || fxpre_helper_->take_back();   // not started: every part here
    prefog_claim(false);   // the parts the helper has not taken
    const std::uint64_t h1 = b3perf::now_ns();
    std::uint64_t hp = 0;
    if (took) {
        ++pfs_.taken;
        pfs_.taken_ns += h1 - h0;
    } else {
        pfs_.wait_ns += fxpre_helper_->wait();   // (only the part it is building, if any)
        hp = std::uint64_t(pf_.helper_parts.v.load(std::memory_order_relaxed));
        ++pfs_.helper;
        pfs_.helper_ns += pf_.ns;
    }
    pfs_.parts_helper += hp;
    pfs_.parts_here += std::uint64_t(kPreFogParts) - hp;
    pf_.on = false;
    pf_.joined = true;
    pf_.helper = hp > 0;
    if ((pfs_.helper + pfs_.taken) % 1800 == 0) prefog_log(false);
}

void Effects::prefog_settle() {
    if (pf_.on) prefog_join();
    pf_.joined = false;
}

// B3NATIVE_FX_OFFCORE_CHECK: the helper's build against one made here from the same inputs (stateless parts made again;
// the skid marks against trails_reference); nothing it makes is drawn or kept
void Effects::prefog_check(const PreFogIn& in, const PreFogOut& o) {
    bool same = true;
    const char* what = "";
    std::vector<b3gfx::Vertex> v;
    std::vector<std::uint32_t> ix;
    if (o.valid) {
        shadow_strips(in, v, ix);
        if (v.size() != verts_.size() || ix != idx_ || (!v.empty() && std::memcmp(v.data(), verts_.data(), v.size() * sizeof v[0]) != 0)) { same = false; what = "shadows"; }
    }
    for (int ty = 0; same && ty < 5; ++ty) {
        if (!o.trail_built[ty]) continue;
        trails_reference(ty, *in.fx, v, ix, nullptr, nullptr);
        const Trail& tr = trail_[ty];
        if (v.size() != tr.verts.size() || ix != tr.idx || (!v.empty() && std::memcmp(v.data(), tr.verts.data(), v.size() * sizeof v[0]) != 0)) { same = false; what = "skid marks"; }
    }
    if (same && o.scrape) {
        scrape_strips(in.fx->contact, v, ix, nullptr);
        if (v.size() != scrape_.verts.size() || ix != scrape_.idx || (!v.empty() && std::memcmp(v.data(), scrape_.verts.data(), v.size() * sizeof v[0]) != 0)) { same = false; what = "scrapes"; }
    }
    if (same && in.lights && pf_.lights_done) {
        Trail h;
        headlight_quads(*in.vehicles, in.shape, in.colour, in.light_fades, h);
        if (h.verts.size() != headlight_.verts.size() || h.idx != headlight_.idx ||
            (!h.verts.empty() && std::memcmp(h.verts.data(), headlight_.verts.data(), h.verts.size() * sizeof h.verts[0]) != 0)) { same = false; what = "headlights"; }
    }
    ++pfs_.checked;
    pfs_.bad += !same;
    if (!same || pfs_.checked % 300 == 1)
        std::printf("[b3live] WP-E1 effects off core 1 check (B3NATIVE_FX_OFFCORE_CHECK): %llu helper builds compared, %llu differ%s%s\n",
                    (unsigned long long)pfs_.checked, (unsigned long long)pfs_.bad, same ? "" : ": this one DIFFERS in ", what);
}

void Effects::prefog_log(bool at_exit) const {
    if (!pfs_.kicks) return;
    const double h = pfs_.helper ? double(pfs_.helper) : 1.0, t = pfs_.taken ? double(pfs_.taken) : 1.0;
    std::printf("[b3live] WP-E1 effects off core 1 (B3NATIVE_FX_OFFCORE 1)%s: %llu builds started: %llu on the helper (render thread waited %.3f ms "
                "a build, helper %.3f ms a build), %llu taken back (%.3f ms a build here), %llu not matched, %llu not started (device cleared / no "
                "helper); parts built on the helper %llu, here %llu; taken by draw %llu, by the headlights %llu; check %llu compared, %llu differ\n",
                at_exit ? " at exit" : "", (unsigned long long)pfs_.kicks, (unsigned long long)pfs_.helper, double(pfs_.wait_ns) * 1e-6 / h,
                double(pfs_.helper_ns) * 1e-6 / h, (unsigned long long)pfs_.taken, double(pfs_.taken_ns) * 1e-6 / t, (unsigned long long)pfs_.missed,
                (unsigned long long)pfs_.refused, (unsigned long long)pfs_.parts_helper, (unsigned long long)pfs_.parts_here, (unsigned long long)pfs_.draws_used, (unsigned long long)pfs_.lights_used,
                (unsigned long long)pfs_.checked, (unsigned long long)pfs_.bad);
    std::fflush(stdout);
}

// Sparks: CB3SparkRenderer (BeginRender 0x2638C0, RenderSparkArray 0x2637F0, EndRender 0x2636B0) after the coronas,
// when D_00665F2C is set [C RenderPostFogEffects 0x261E00].
bool Effects::SparkKey::same(const ContactFx& c, const std::uint32_t cam[4], int lv, std::uint32_t hf) const {
    if (!valid || level != lv || half != hf || history != c.history || history_valid != c.history_valid || std::memcmp(statics, c.spark_statics, sizeof statics) != 0 ||
        std::memcmp(d1e31a20, c.spark_d1e31a20, sizeof d1e31a20) != 0 || std::memcmp(cam914, cam, sizeof cam914) != 0)
        return false;
    for (int a = 0; a < 6; ++a) if (arrays[a] != c.sparks[a]) return false;
    return true;
}

Effects::~Effects() {
    prefog_settle();
    prefog_log(true);
    if (spark_job_.valid()) spark_job_.wait();
    if (particle_job_.valid()) particle_job_.wait();
    for (P60Job& j : p60_jobs_) if (j.fut.valid()) j.fut.wait();
    particles60_log(true);
    if (due_ && due_->on && due_helper_ && !due_helper_->take_back()) due_helper_->wait();
    if (spark_due_ && spark_due_->on && spark_helper_ && !spark_helper_->take_back()) spark_helper_->wait();
    sparks_delay_line(true);
    if (!async_sparks) sparks2_line(true);   // off the live window (there: with the SPARKS-1 line)
    // r9C: the checks' and the trail cache's totals (B3_TRAIL_CACHE_CHECK / B3_PARTICLE_FLAT_CHECK /
    // B3_TRAIL_CACHE_LOG)
    static const bool log = [] { const char* e = std::getenv("B3_TRAIL_CACHE_LOG"); return e && *e == '1'; }();
    for (int ty = 0; ty < 5; ++ty) {
        const TrailCache& c = trail_cache_[ty];
        if (c.n.checked || (log && c.n.pts_eval + c.n.pts_kept))
            std::fprintf(stderr, "[b3live] trail cache type %d: %llu lists checked, %llu differ; points %llu evaluated, %llu kept; emitters %llu copied, "
                         "%llu in place; uploads skipped %llu vertex, %llu index\n", ty, static_cast<unsigned long long>(c.n.checked),
                         static_cast<unsigned long long>(c.n.bad), static_cast<unsigned long long>(c.n.pts_eval), static_cast<unsigned long long>(c.n.pts_kept),
                         static_cast<unsigned long long>(c.n.copies), static_cast<unsigned long long>(c.n.in_place), static_cast<unsigned long long>(c.n.v_skips),
                         static_cast<unsigned long long>(c.n.i_skips));
    }
    if (flat_checked_)
        std::fprintf(stderr, "[b3live] particle flat check: %llu builds, %llu differ\n", static_cast<unsigned long long>(flat_checked_),
                     static_cast<unsigned long long>(flat_bad_));
    static const bool popcorn_log = [] { const char* e = std::getenv("B3_POPCORN_LOG"); return e && *e == '1'; }();
    if (popcorn_checked_ || (popcorn_log && popcorn_builds_)) popcorn_totals();
    if (pk_.on || pgk_.on) popcorn_settle();   // ; CRASH60-D C likewise
    popcorn_kick_log(true);
    popcorn_direct_log(true);
    fx_early_log(true);
    feed_kick_log(true);        // SIXTY-OPT FEED_KICK
    popcorn_gpu_log(true);      // CRASH60 WP-A
    fx_stale_log(true);         // CRASH60 WP-B
}

void Effects::popcorn_totals() const {
    std::fprintf(stderr, "[b3live] popcorn (S84): %llu builds; %llu checked (%llu sprites), %llu differ\n", static_cast<unsigned long long>(popcorn_builds_),
                 static_cast<unsigned long long>(popcorn_checked_), static_cast<unsigned long long>(popcorn_sprites_checked_),
                 static_cast<unsigned long long>(popcorn_bad_));
}

void Effects::set_spark_key(SparkKey& k, const ContactFx& c, const std::uint32_t cam[4], int level, std::uint32_t half) {
    k = SparkKey{};
    k.level = level;
    k.half = half;
    if (!c.sparks_valid) return;
    k.history = c.history;
    for (int a = 0; a < 6; ++a) k.arrays[a] = c.sparks[a];
    std::memcpy(k.statics, c.spark_statics, sizeof k.statics);
    std::memcpy(k.d1e31a20, c.spark_d1e31a20, sizeof k.d1e31a20);
    std::memcpy(k.cam914, cam, sizeof k.cam914);
    k.history_valid = c.history_valid;
    k.valid = true;
}

// effects.h sparks_due: a finished build uploaded and drawn from now on
void Effects::sparks_apply(b3gfx::Device& dev, SparkBuild& b, const SparkKey& key) {
    spark_.verts.swap(b.verts);
    spark_.idx.swap(b.idx);
    spark_cached_ = b.ok;
    spark_quads_ = b.quads;
    if (b.ok) {
        if (sparks_cut_on()) {   // the due path with the cut (sparks_apply is the due paths' only)
            sparks_upload_sized(dev, spark_, s2a_.vcap, s2a_.icap, "spark");
        } else {
            dev.update_vertex_buffer(spark_.vb, spark_.verts.data(), spark_.verts.size());
            dev.update_index_buffer(spark_.ib, spark_.idx.data(), spark_.idx.size());
        }
    }
    spark_key_ = key;
    ++sdl_.builds;
    if (sparks2_on()) sparks2_build(b.st, b.us, b.ok, false);
}

// one request's build (a job runs its requests in order, each into its own out)
void Effects::spark_due_one(SparkDueReq& r) {
    const std::uint64_t t0 = b3live::clock_ns();
    r.out.verts.clear();
    r.out.idx.clear();
    SparkStats ss;
    r.out.ok = build_sparks(r.cc, r.cam, r.out.verts, r.out.idx, &ss, r.level, r.key.half);   // (half 0 but a half request)
    r.out.quads = ss.quads;
    r.us = static_cast<long long>((b3live::clock_ns() - t0) / 1000);
    r.out.us = r.us;
    r.out.st = ss;
    r.built = true;
}

void Effects::spark_due_run(void* p) {
    SparkDueJob& j = *static_cast<SparkDueJob*>(p);
    const int n = std::min(std::max(j.n, 1), 2);
    for (int r = std::min(std::max(j.first, 0), 1); r < n; ++r) {   // (first 0 but on the A3 path)
        spark_due_one(j.req[r]);
        j.done_n.fetch_add(1, std::memory_order_release);   // req[r] is the render thread's from here
    }
}

// the frame's own tick's build drawn (joined from the helper, or built here), the newest tick's started there
void Effects::sparks_due_build(b3gfx::Device& dev, const FrameEffects& fx, const ContactFx& c) {
    if (sparks_cut_on()) {   // effects.h sparks_due: the reworked path (the cut on)
        sparks_due2_build(dev, fx, c);
        return;
    }
    if (!spark_helper_) {
        spark_helper_ = std::make_unique<SideWorker>("sfx", "B3NATIVE_SPARKS_DUE_CORE", "23", "B3NATIVE_SPARKS_DUE_PRIO", -2);
        spark_due_ = std::make_unique<SparkDueJob>();
        std::fprintf(stderr, "[b3live] SPARKS-1 sparks due (B3NATIVE_SPARKS_DUE 1): %s\n",
                     spark_helper_->ok() ? "the spark build on its own helper, each frame's own tick's build joined by the frame"
                                         : "NO HELPER: each new tick's sparks built on the render thread");
    }
    if (spark_job_.valid()) spark_job_.wait();   // (none: the perf1 path is not taken with sparks_due)
    SparkDueJob& j = *spark_due_;
    SparkDueReq& r = j.req[0];   // (SPARKS-2 A2's struct: this path one request, n 1 as made)
    if (!c.sparks_valid) {
        spark_cached_ = false;
        spark_key_ = SparkKey{};
    } else if (!spark_key_.same(c, fx.spark_cam914, sparks)) {
        if (j.on && r.key.same(c, fx.spark_cam914, sparks)) {   // started for this tick: joined (here when not begun)
            const std::uint64_t t0 = b3live::clock_ns();
            std::uint64_t wns = 0;
            const bool helper = spark_helper_->join(&wns);
            j.on = false;
            if (helper) {
                ++sdl_.helper;
                sdl_.wait_ns += wns;
                sdl_.wait_max = std::max(sdl_.wait_max, wns);
            } else {
                ++sdl_.back;
                sdl_.here_ns += b3live::clock_ns() - t0;
            }
        } else {
            if (j.on) {   // another tick's build: not drawn (not run when not started)
                const std::uint64_t s0 = b3live::clock_ns();   // stale_ns
                if (!spark_helper_->take_back()) spark_helper_->wait();
                j.on = false;
                ++sdl_.stale;
                sdl_.stale_ns += b3live::clock_ns() - s0;
            }
            const std::uint64_t t0 = b3live::clock_ns();   // nothing started for this tick: built here now
            set_spark_key(r.key, c, fx.spark_cam914, sparks);
            r.cc = c;
            std::memcpy(r.cam, fx.spark_cam914, sizeof r.cam);
            r.level = sparks;
            spark_due_run(&j);
            ++sdl_.here;
            sdl_.here_ns += b3live::clock_ns() - t0;
        }
        sdl_.build_us += std::uint64_t(r.us);
        sdl_.build_us_max = std::max<std::uint64_t>(sdl_.build_us_max, std::uint64_t(r.us));
        const SparkKey k = r.key;
        sparks_apply(dev, r.out, k);
        r.cc = ContactFx{};   // the tick's arrays released
    }
    // the newest tick's build started on the helper (it runs while this frame and the next are made)
    const SparkTickIn& nx = fx.spark_next;
    if (!j.on && nx.valid && spark_helper_->ok()) {
        ContactFx nc;
        nc.sparks_valid = true;
        std::memcpy(nc.spark_statics, nx.statics, sizeof nc.spark_statics);
        std::memcpy(nc.spark_d1e31a20, nx.d1e31a20, sizeof nc.spark_d1e31a20);
        nc.cam_index = nx.cam_index;
        nc.history_valid = nx.history_valid;
        nc.history = nx.history;
        for (int a = 0; a < 6; ++a) nc.sparks[a] = nx.sparks[a];
        if (!spark_key_.same(nc, nx.cam914, sparks)) {
            set_spark_key(r.key, nc, nx.cam914, sparks);
            r.cc = std::move(nc);
            std::memcpy(r.cam, nx.cam914, sizeof r.cam);
            r.level = sparks;
            j.on = true;
            ++sdl_.kicked;
            spark_helper_->kick(&Effects::spark_due_run, &j);
        }
    }
}

// effects.h sparks_due: the due path with the cut on. The SPARKS-1 scheme stays (the frame draws its own tick's build:
// never another tick's, never a reprojection), with what made it slow taken out
void Effects::sparks_due2_build(b3gfx::Device& dev, const FrameEffects& fx, const ContactFx& c) {
    if (!spark_helper_) {
        spark_helper_ = std::make_unique<SideWorker>("sfx", "B3NATIVE_SPARKS_DUE_CORE", "23", "B3NATIVE_SPARKS_DUE_PRIO", 1);
        spark_due_ = std::make_unique<SparkDueJob>();
        const char* pe = std::getenv("B3NATIVE_SPARKS_DUE_PRIO");
        std::fprintf(stderr, "[b3live] SPARKS-2 sparks due (A2: B3NATIVE_SPARKS_DUE 1 with B3NATIVE_SPARKS_CUT 1): %s; helper priority step %s "
                     "(B3NATIVE_SPARKS_DUE_PRIO; default +1, below the render thread), up to 2 requests a job, spark buffers sized at 4096 quads "
                     "first, grown 1.5x past that\n",
                     spark_helper_->ok() ? "the cut spark build on its own helper, each frame's own tick's build taken, joined or built here"
                                         : "NO HELPER: each new tick's sparks built on the render thread",
                     pe && *pe ? pe : "+1");
    }
    if (spark_job_.valid()) spark_job_.wait();   // (none: the perf1 path is not taken with sparks_due)
    SparkDueJob& j = *spark_due_;
    bool tick_frame = false;   // this frame drew a new tick's build
    const bool s60 = sparks60;   // A3, effects.h sparks60; off: everything below as A2 made it
    static const bool half_check = [] { const char* e = std::getenv("B3_SPARK_HALF_CHECK"); return e && *e == '1'; }();
    if (!c.sparks_valid) {
        spark_cached_ = false;
        spark_key_ = SparkKey{};
        s2a_.gap_open = false;   // (a tick with no spark state: no gap to count)
    } else if (!spark_key_.same(c, fx.spark_cam914, sparks)) {
        tick_frame = true;
        const bool after_gap = s2a_.gap_open;
        int hit = -1;
        bool stale = false;   // this frame took the stale path (no build here)
        if (!j.on) {   // (1) built earlier for this tick (the job joined: its requests are the render thread's)
            for (int q = 0; q < 2 && hit < 0; ++q)
                if (j.req[q].built && j.req[q].key.same(c, fx.spark_cam914, sparks)) hit = q;
            if (hit >= 0) ++s2a_.ready;
        } else {
            const int n = std::min(std::max(j.n, 1), 2);
            // the job runs req[first .. n); a request outside that range is the render thread's (a built one kept at
            // the kick): taken as (1), the job left running. Off: first 0, req[1] never used: nothing here
            const int first = s60 ? std::min(std::max(j.first, 0), 1) : 0;
            if (s60)
                for (int q = 0; q < 2 && hit < 0; ++q)
                    if ((q < first || q >= n) && j.req[q].built && j.req[q].key.same(c, fx.spark_cam914, sparks)) hit = q;
            if (hit >= 0) {
                ++s2a_.ready;
            } else {
                for (int q = first; q < n && hit < 0; ++q)   // (the keys: written before the kick, never by the helper)
                    if (j.req[q].key.same(c, fx.spark_cam914, sparks)) hit = q;
                if (hit >= 0) {   // (2) the job holds it
                    const std::uint64_t t0 = b3live::clock_ns();
                    if (spark_helper_->take_back()) {   // not started: only this request, here (the other not run)
                        j.on = false;
                        spark_due_one(j.req[hit]);
                        ++sdl_.back;
                        sdl_.here_ns += b3live::clock_ns() - t0;
                        if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpSparkHere, b3live::clock_ns() - t0);
                    } else {   // started (or done): waited for, every request of it built
                        const std::uint64_t wns = spark_helper_->wait();
                        j.on = false;
                        ++sdl_.helper;
                        sdl_.wait_ns += wns;
                        sdl_.wait_max = std::max(sdl_.wait_max, wns);
                        if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpSparkWait, wns);
                    }
                } else if (spark_cached_ && fx_stale_allowed(fxs_.spark_run)) {   // B3NATIVE_FX_DUE_STALE: not built here
                    stale = true;
                    if (!spark_helper_->take_back()) {   // started: waited for, its newest request drawn (one tick off)
                        const std::uint64_t wns = spark_helper_->wait();
                        if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpSparkWait, wns);
                        for (int q = n - 1; q >= first && hit < 0; --q)
                            if (j.req[q].built) hit = q;
                    }
                    j.on = false;
                    if (hit >= 0) ++fxs_.spark_old;
                    else ++fxs_.spark_last;   // (not begun: dropped, the last build drawn again)
                } else {   // (3) another tick's job: not drawn now (not run when not started), its wait timed
                    const std::uint64_t s0 = b3live::clock_ns();
                    if (!spark_helper_->take_back()) spark_helper_->wait();
                    j.on = false;
                    const std::uint64_t sns = b3live::clock_ns() - s0;
                    if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpSparkWait, sns);
                    ++sdl_.stale;
                    sdl_.stale_ns += sns;
                    s2a_.stale_max = std::max(s2a_.stale_max, sns);
                }
            }   // (A3's own-request branch)
        }
        if (hit < 0 && !stale && spark_cached_ && fx_stale_allowed(fxs_.spark_run)) {   // none started: the last build again
            stale = true;
            ++fxs_.spark_last;
        }
        if (stale) ++fxs_.spark_run;
        else fxs_.spark_run = 0;
        if (hit < 0 && !stale && fx_due_stale_env() && b3live::audio_scene::crash().load(std::memory_order_relaxed)) ++fxs_.spark_here;
        if (hit < 0 && stale) {
            // nothing applied: spark_ / spark_key_ as the last frame drew them
        } else {
        if (hit < 0) {   // (4) nothing for this tick: built here now (j.on is false here: req[0] is free to write)
            SparkDueReq& r = j.req[0];
            if (r.built) ++s2a_.dropped;   // (a build never drawn)
            const std::uint64_t t0 = b3live::clock_ns();
            set_spark_key(r.key, c, fx.spark_cam914, sparks);
            r.cc = c;
            std::memcpy(r.cam, fx.spark_cam914, sizeof r.cam);
            r.level = sparks;
            spark_due_one(r);
            ++sdl_.here;
            sdl_.here_ns += b3live::clock_ns() - t0;
            if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpSparkHere, b3live::clock_ns() - t0);
            if (after_gap) ++s2a_.gap_here;
            hit = 0;
        }
        SparkDueReq& r = j.req[hit];
        sdl_.build_us += std::uint64_t(r.us);
        sdl_.build_us_max = std::max<std::uint64_t>(sdl_.build_us_max, std::uint64_t(r.us));
        const SparkKey k = r.key;
        sparks_apply(dev, r.out, k);
        if (s60 && half_check) sparks60_check(c, fx.spark_cam914, 0u, spark_, spark_cached_);   // the bytes SPARKS60 0 draws
        r.built = false;
        r.cc = ContactFx{};   // the tick's arrays released
        }   // (the stale redraw's else)
    }
    const SparkTickIn& nx = fx.spark_next;
    if (tick_frame) {   // the caught-up gap: no next tick known on the tick's first frame
        if (!nx.valid) ++s2a_.gap;
        s2a_.gap_open = !nx.valid;
        // (the frame's own half request is kicked here, next tick or not: sparks60_kick below)
    }
    if (s60) {   // an in-between frame takes its tick's half build; then the job [H(i), T(i+1)] started
        ++s60_.frame;
        const std::uint32_t hb = c.sparks_valid ? spark_half_bits(c) : 0u;
        if (particle_between && c.sparks_valid) sparks60_between(dev, fx, c, hb);
        sparks60_kick(fx, c, hb, tick_frame);
        return;
    }
    // the newest tick's build started on the helper (it runs while this frame and the next are made)
    if (!j.on && nx.valid && spark_helper_->ok()) {
        ContactFx nc;
        nc.sparks_valid = true;
        std::memcpy(nc.spark_statics, nx.statics, sizeof nc.spark_statics);
        std::memcpy(nc.spark_d1e31a20, nx.d1e31a20, sizeof nc.spark_d1e31a20);
        nc.cam_index = nx.cam_index;
        nc.history_valid = nx.history_valid;
        nc.history = nx.history;
        for (int a = 0; a < 6; ++a) nc.sparks[a] = nx.sparks[a];
        bool have = spark_key_.same(nc, nx.cam914, sparks);   // drawn already
        for (int q = 0; q < 2 && !have; ++q) have = j.req[q].built && j.req[q].key.same(nc, nx.cam914, sparks);   // built already
        if (!have) {
            for (SparkDueReq& q : j.req)
                if (q.built) {   // built for a tick not drawn: dropped (its arrays released)
                    ++s2a_.dropped;
                    q.built = false;
                    q.cc = ContactFx{};
                }
            SparkDueReq& r = j.req[0];
            set_spark_key(r.key, nc, nx.cam914, sparks);
            r.cc = std::move(nc);
            std::memcpy(r.cam, nx.cam914, sizeof r.cam);
            r.level = sparks;
            const int n = 1;   // (A3 kicks its two-request jobs in sparks60_kick instead)
            j.n = n;
            if (n == 2) ++s2a_.two;
            if (s2a_.gap_open && !tick_frame) ++s2a_.gap_late;
            s2a_.gap_open = false;
            j.on = true;
            ++sdl_.kicked;
            spark_helper_->kick(&Effects::spark_due_run, &j);
        }
    }
}

// an in-between frame's half build. Taken, in order: (0) the half build applied already (an earlier frame of the tick);
// (1) a request built for it and not running (the joined job's, or kept at a kick)
void Effects::sparks60_between(b3gfx::Device& dev, const FrameEffects& fx, const ContactFx& c, std::uint32_t hb) {
    static const std::uint64_t wait_ns = [] {
        const char* e = std::getenv("B3NATIVE_SPARKS60_WAIT_US");
        long v = e && *e ? std::atol(e) : 3000L;
        if (v < 0) v = 0;
        if (v > 50000) v = 50000;   // (a frame's budget: never more than 50 ms)
        return std::uint64_t(v) * 1000u;
    }();
    ++s60_.between;
    s60_.any_between = true;
    s60_.last_between = s60_.frame;
    if (hb == 0u) {   // a held clock (or no whole history): no half build, the tick's drawn
        ++s60_.held_zero;
        return;
    }
    if (spark_half_key_.same(c, fx.spark_cam914, sparks, hb)) {
        ++s60_.current;
        ++s60_.drawn;
        spark_draw_half_ = true;
        return;
    }
    SparkDueJob& j = *spark_due_;
    const int n = std::min(std::max(j.n, 1), 2), first = std::min(std::max(j.first, 0), 1);
    int hit = -1;
    bool running = false;   // hit is one of the running job's requests (else the render thread's)
    for (int q = 0; q < 2 && hit < 0; ++q) {
        if (j.on && q >= first && q < n) {   // (the key: written before the kick, never by the helper)
            if (j.req[q].key.same(c, fx.spark_cam914, sparks, hb)) { hit = q; running = true; }
        } else if (j.req[q].built && j.req[q].key.same(c, fx.spark_cam914, sparks, hb)) {
            hit = q;
        }
    }
    if (hit >= 0 && !running) {
        ++s60_.ready;
        sparks_half_apply(dev, j.req[hit], c, fx.spark_cam914);
        return;
    }
    if (hit >= 0) {
        const int need = hit - first + 1;   // done_n once this request is built
        if (j.done_n.load(std::memory_order_acquire) >= need) {   // built: the helper is on the other request (or done)
            ++s60_.early;
            sparks_half_apply(dev, j.req[hit], c, fx.spark_cam914);
            return;
        }
        const std::uint64_t t0 = b3live::clock_ns();
        if (spark_helper_->take_back()) {   // not started: this one here, the other kicked again alone
            j.on = false;
            spark_due_one(j.req[hit]);
            ++s60_.back;
            s60_.back_ns += b3live::clock_ns() - t0;
            int other = -1;
            for (int q = first; q < n; ++q)
                if (q != hit) other = q;
            if (other >= 0) {   // (not built: the job never started)
                j.first = other;
                j.n = other + 1;
                j.done_n.store(0, std::memory_order_relaxed);
                j.on = true;
                ++s60_.rekick;
                spark_helper_->kick(&Effects::spark_due_run, &j);
            }
            sparks_half_apply(dev, j.req[hit], c, fx.spark_cam914);
            return;
        }
        std::uint64_t wns = 0;   // started: waited for, bounded
        const bool done = spark_helper_->wait_for(wait_ns, &wns);
        if (done) j.on = false;
        ++s60_.joined;
        s60_.join_ns += wns;
        s60_.join_max = std::max(s60_.join_max, wns);
        if (done || j.done_n.load(std::memory_order_acquire) >= need) {
            sparks_half_apply(dev, j.req[hit], c, fx.spark_cam914);
            return;
        }
        ++s60_.held_wait;   // still building: the tick's drawn this frame (the job left running)
        return;
    }
    if (!j.on && !spark_helper_->ok()) {   // no helper: built here (into a request holding no build)
        SparkDueReq& r = j.req[j.req[0].built && !j.req[1].built ? 1 : 0];
        if (r.built) ++s60_.dropped;
        const std::uint64_t t0 = b3live::clock_ns();
        set_spark_key(r.key, c, fx.spark_cam914, sparks, hb);
        r.cc = c;
        std::memcpy(r.cam, fx.spark_cam914, sizeof r.cam);
        r.level = sparks;
        spark_due_one(r);
        ++s60_.here;
        s60_.here_ns += b3live::clock_ns() - t0;
        sparks_half_apply(dev, r, c, fx.spark_cam914);
        return;
    }
    ++s60_.held_none;   // no job holds it: started by sparks60_kick
}

// the job started on the helper when it is free: [H(i), T(i+1)] -- this tick's half request when an in-between frame of
// it is to come
void Effects::sparks60_kick(const FrameEffects& fx, const ContactFx& c, std::uint32_t hb, bool tick_frame) {
    SparkDueJob& j = *spark_due_;
    if (j.on || !spark_helper_->ok()) return;
    bool want_h = false;
    if (hb != 0u && c.sparks_valid && !spark_half_key_.same(c, fx.spark_cam914, sparks, hb)) {
        if (particle_between) {
            want_h = true;
        } else if (tick_frame) {
            const bool recent = s60_.any_between && s60_.frame - s60_.last_between <= 8u;
            const bool paced = p60_shown_only && (p60_plan == 1 || p60_plan == 2);
            const bool shown = !paced || (p60_plan == 2 && fx.ticks_ahead < 2);
            want_h = recent && shown;
            if (!want_h) ++s60_.skipped;
        }
    }
    const SparkTickIn& nx = fx.spark_next;
    ContactFx nc;
    bool want_t = false;
    if (nx.valid) {
        nc.sparks_valid = true;
        std::memcpy(nc.spark_statics, nx.statics, sizeof nc.spark_statics);
        std::memcpy(nc.spark_d1e31a20, nx.d1e31a20, sizeof nc.spark_d1e31a20);
        nc.cam_index = nx.cam_index;
        nc.history_valid = nx.history_valid;
        nc.history = nx.history;
        for (int a = 0; a < 6; ++a) nc.sparks[a] = nx.sparks[a];
        want_t = !spark_key_.same(nc, nx.cam914, sparks);   // (not drawn already)
    }
    if (!want_h && !want_t) return;
    bool keep[2] = {false, false};
    for (int q = 0; q < 2; ++q) {
        const SparkDueReq& r = j.req[q];
        if (!r.built) continue;
        if (want_h && r.key.same(c, fx.spark_cam914, sparks, hb)) { keep[q] = true; want_h = false; }
        else if (want_t && r.key.same(nc, nx.cam914, sparks)) { keep[q] = true; want_t = false; }
    }
    if (!want_h && !want_t) return;   // (both built already)
    int slot[2] = {0, 1}, nfree = 0;
    for (int q = 0; q < 2; ++q) {
        if (keep[q]) continue;
        SparkDueReq& r = j.req[q];
        if (r.built) {   // built for a frame not drawn: dropped (its arrays released)
            if (r.key.half) ++s60_.dropped; else ++s2a_.dropped;
            r.built = false;
            r.cc = ContactFx{};
        }
        slot[nfree++] = q;
    }
    const int need = (want_h ? 1 : 0) + (want_t ? 1 : 0);
    if (nfree < need) return;   // (cannot happen: a kept slot stands for one of the two)
    int k = 0;
    if (want_h) {   // H first: the in-between frame needs it before the next tick frame needs T
        SparkDueReq& r = j.req[slot[k++]];
        set_spark_key(r.key, c, fx.spark_cam914, sparks, hb);
        r.cc = ContactFx{};   // the spark fields only (the scrapes / popcorn / particles not copied)
        r.cc.sparks_valid = c.sparks_valid;
        std::memcpy(r.cc.spark_statics, c.spark_statics, sizeof r.cc.spark_statics);
        std::memcpy(r.cc.spark_d1e31a20, c.spark_d1e31a20, sizeof r.cc.spark_d1e31a20);
        r.cc.cam_index = c.cam_index;
        r.cc.history_valid = c.history_valid;
        r.cc.history = c.history;
        for (int a = 0; a < 6; ++a) r.cc.sparks[a] = c.sparks[a];
        r.cc.spark_dt_valid = c.spark_dt_valid;
        r.cc.spark_dt = c.spark_dt;
        std::memcpy(r.cam, fx.spark_cam914, sizeof r.cam);
        r.level = sparks;
        ++s60_.kicked;
    }
    if (want_t) {
        SparkDueReq& r = j.req[slot[k++]];
        set_spark_key(r.key, nc, nx.cam914, sparks);
        r.cc = std::move(nc);
        std::memcpy(r.cam, nx.cam914, sizeof r.cam);
        r.level = sparks;
        if (s2a_.gap_open && !tick_frame) ++s2a_.gap_late;
        s2a_.gap_open = false;
    }
    j.first = slot[0];   // (need 2: slots 0 and 1; need 1: the one slot)
    j.n = slot[k - 1] + 1;
    if (need == 2) ++s2a_.two;
    j.done_n.store(0, std::memory_order_relaxed);
    j.on = true;
    ++sdl_.kicked;
    spark_helper_->kick(&Effects::spark_due_run, &j);
}

// a half request's build taken in: into spark_half_ (its own sized buffers), drawn this frame
void Effects::sparks_half_apply(b3gfx::Device& dev, SparkDueReq& r, const ContactFx& c, const std::uint32_t cam[4]) {
    static const bool half_check = [] { const char* e = std::getenv("B3_SPARK_HALF_CHECK"); return e && *e == '1'; }();
    SparkBuild& b = r.out;
    spark_half_.verts.swap(b.verts);
    spark_half_.idx.swap(b.idx);
    spark_half_cached_ = b.ok;
    spark_half_quads_ = b.quads;
    if (b.ok) sparks_upload_sized(dev, spark_half_, s60_.vcap, s60_.icap, "half spark");
    spark_half_key_ = r.key;
    spark_draw_half_ = true;
    ++s60_.drawn;
    ++s60_.builds;
    s60_.build_us += std::uint64_t(std::max(0LL, r.us));
    s60_.build_us_max = std::max<std::uint64_t>(s60_.build_us_max, std::uint64_t(std::max(0LL, r.us)));
    const std::uint64_t q = std::uint64_t(std::max(0, b.quads));
    s60_.quads_sum += q;
    s60_.quads_max = std::max(s60_.quads_max, q);
    s60_.vis_max = std::max<std::uint64_t>(s60_.vis_max, std::uint64_t(std::max(0, b.st.vis_max)));
    if (half_check) sparks60_check(c, cam, r.key.half, spark_half_, spark_half_cached_);
    r.built = false;
    r.cc = ContactFx{};   // the tick's arrays released
}

// B3_SPARK_HALF_CHECK=1; a PC proof aid: one more build on the render thread each time: the drawn buffer `t` (`ok`:
// cached) against build_sparks on the frame's own state at `hb`
void Effects::sparks60_check(const ContactFx& c, const std::uint32_t cam[4], std::uint32_t hb, const Trail& t, bool ok) {
    std::vector<b3gfx::Vertex> v;
    std::vector<std::uint32_t> ix;
    const bool r = build_sparks(c, cam, v, ix, nullptr, sparks, hb);
    bool same = r == ok;
    if (same && ok) {
        same = v.size() == t.verts.size() && ix.size() == t.idx.size();
        if (same && !v.empty()) same = std::memcmp(v.data(), t.verts.data(), v.size() * sizeof(b3gfx::Vertex)) == 0;
        if (same && !ix.empty()) same = std::memcmp(ix.data(), t.idx.data(), ix.size() * sizeof(std::uint32_t)) == 0;
    }
    std::uint64_t& checked = hb ? s60_.checked_half : s60_.checked_tick;
    std::uint64_t& bad = hb ? s60_.bad_half : s60_.bad_tick;
    ++checked;
    if (!same && bad++ < 20)
        std::fprintf(stderr, "[b3live] SPARKS-2 half check: %s build %llu differs (drawn ok %d, %zu vertices; rebuilt ok %d, %zu vertices; h 0x%08X)\n",
                     hb ? "half" : "tick", static_cast<unsigned long long>(checked), ok ? 1 : 0, t.verts.size(), r ? 1 : 0, v.size(), unsigned(hb));
}

// the line (with the A2 line)
void Effects::sparks60_line(bool at_exit) {
    const std::uint64_t held = s60_.held_wait + s60_.held_none + s60_.held_zero;
    const double nb = double(std::max<std::uint64_t>(1, s60_.builds));
    std::fprintf(stderr,
                 "[b3live] SPARKS-2 sparks60 (A3%s): %llu in-between frames, %llu drew the half build (%llu applied earlier in the tick, "
                 "%llu built ahead, %llu taken from the running job, %llu taken back and built here %.3f ms avg (%llu other requests "
                 "kicked again), %llu built here with no helper; %llu bounded waits avg %.3f max %.2f ms), held the tick's %llu (%llu "
                 "not done within the wait, %llu none started, %llu h 0); half requests kicked %llu, tick frames without one %llu, built "
                 "halves dropped %llu; half builds %llu: ms avg %.2f max %.2f, quads avg %.0f max %llu, vis max %llu; half buffers sized "
                 "%zu vertices / %zu indices; B3_SPARK_HALF_CHECK tick builds %llu (%llu differ), half builds %llu (%llu differ)\n",
                 at_exit ? ", at exit" : "", static_cast<unsigned long long>(s60_.between), static_cast<unsigned long long>(s60_.drawn),
                 static_cast<unsigned long long>(s60_.current), static_cast<unsigned long long>(s60_.ready),
                 static_cast<unsigned long long>(s60_.early), static_cast<unsigned long long>(s60_.back),
                 s60_.back ? double(s60_.back_ns) / 1e6 / double(s60_.back) : 0.0, static_cast<unsigned long long>(s60_.rekick),
                 static_cast<unsigned long long>(s60_.here), static_cast<unsigned long long>(s60_.joined),
                 s60_.joined ? double(s60_.join_ns) / 1e6 / double(s60_.joined) : 0.0, double(s60_.join_max) / 1e6,
                 static_cast<unsigned long long>(held), static_cast<unsigned long long>(s60_.held_wait),
                 static_cast<unsigned long long>(s60_.held_none), static_cast<unsigned long long>(s60_.held_zero),
                 static_cast<unsigned long long>(s60_.kicked), static_cast<unsigned long long>(s60_.skipped),
                 static_cast<unsigned long long>(s60_.dropped), static_cast<unsigned long long>(s60_.builds),
                 double(s60_.build_us) / 1000.0 / nb, double(s60_.build_us_max) / 1000.0, double(s60_.quads_sum) / nb,
                 static_cast<unsigned long long>(s60_.quads_max), static_cast<unsigned long long>(s60_.vis_max), s60_.vcap, s60_.icap,
                 static_cast<unsigned long long>(s60_.checked_tick), static_cast<unsigned long long>(s60_.bad_tick),
                 static_cast<unsigned long long>(s60_.checked_half), static_cast<unsigned long long>(s60_.bad_half));
    if (!at_exit) {   // the window's tallies restarted (the checks' totals, the frame state and the sizes kept)
        Sparks60 k;
        k.checked_tick = s60_.checked_tick;
        k.bad_tick = s60_.bad_tick;
        k.checked_half = s60_.checked_half;
        k.bad_half = s60_.bad_half;
        k.frame = s60_.frame;
        k.last_between = s60_.last_between;
        k.any_between = s60_.any_between;
        k.vcap = s60_.vcap;
        k.icap = s60_.icap;
        s60_ = k;
    }
}

// spark_'s build uploaded into buffers sized for it. The first upload makes them max(needed, 4096 quads) (16384
// vertices, 24576 indices: a crash's sparks with the cut, so the pool is not grown at every new peak of a crash's ramp)
void Effects::sparks_upload_sized(b3gfx::Device& dev, Trail& t, std::size_t& vcap, std::size_t& icap, const char* what) {
    const std::size_t kQuads = std::max<std::size_t>(4096, sparks_presize_quads());   // SPARKS_PRESIZE: the first size
    const std::size_t nv = t.verts.size(), ni = t.idx.size();
    // (first: no buffer, or one this path has not sized yet -- made by another spark path, or after a clear(): the caps
    // 0)
    const bool vnew = t.vb == b3gfx::kNone || vcap == 0, inew = t.ib == b3gfx::kNone || icap == 0;
    const bool vgrow = vnew || nv > vcap, igrow = inew || ni > icap;
    const std::size_t vcap0 = vnew ? 0 : vcap, icap0 = inew ? 0 : icap;
    std::uint64_t padded = 0;
    if (vgrow) {
        const std::size_t cap = std::max(nv, vnew ? 4 * kQuads : vcap + vcap / 2);
        t.verts.resize(cap);   // value-initialised: zero vertices past the build
        dev.update_vertex_buffer(t.vb, t.verts.data(), cap);
        t.verts.resize(nv);    // (the capacity kept)
        vcap = cap;
        padded += std::uint64_t(cap) * sizeof(b3gfx::Vertex);
    } else {
        dev.update_vertex_buffer(t.vb, t.verts.data(), nv);
        s2a_.upload_bytes += std::uint64_t(nv) * sizeof(b3gfx::Vertex);
    }
    if (igrow) {
        const std::size_t cap = std::max(ni, inew ? 6 * kQuads : icap + icap / 2);
        t.idx.resize(cap);     // index 0 past the build
        dev.update_index_buffer(t.ib, t.idx.data(), cap);
        t.idx.resize(ni);
        icap = cap;
        padded += std::uint64_t(cap) * 4u;
    } else {
        dev.update_index_buffer(t.ib, t.idx.data(), ni);
        s2a_.upload_bytes += std::uint64_t(ni) * 4u;
    }
    s2a_.uploads += 2;
    s2a_.upload_bytes += padded;
    if (t.vb == b3gfx::kNone || t.ib == b3gfx::kNone) {   // the device's pool refused it: no grow, retried next build
        if (t.vb == b3gfx::kNone) vcap = 0;
        if (t.ib == b3gfx::kNone) icap = 0;
        static bool said[2] = {false, false};
        bool& once = said[&t == &spark_ ? 0 : 1];
        if (!once) {
            once = true;
            std::fprintf(stderr, "[b3live] SPARKS-2 %s buffer: the device made no buffer for %zu vertices / %zu indices (pool full?)\n", what,
                         vgrow ? std::max(nv, std::size_t(4 * kQuads)) : nv, igrow ? std::max(ni, std::size_t(6 * kQuads)) : ni);
        }
    } else if (vgrow || igrow) {
        ++s2a_.grows;
        s2a_.grow_bytes += padded;
        std::fprintf(stderr, "[b3live] SPARKS-2 %s buffer grow %llu: %zu quads (%zu vertices, %zu indices); vertex buffer %zu -> %zu, "
                     "index buffer %zu -> %zu (%.3f MB written padded)\n", what, static_cast<unsigned long long>(s2a_.grows), nv / 4, nv, ni,
                     vcap0, vcap, icap0, icap, double(padded) / 1048576.0);
    }
}

// the due path's line
void Effects::sparks_due2_line(bool at_exit) {
    const double fr = double(std::max<std::uint64_t>(1, sdl_.frames));
    std::fprintf(stderr,
                 "[b3live] SPARKS-2 due (A2%s): %llu frames; %llu started on the helper (%llu with two requests); taken: %llu built ahead, "
                 "%llu joined (waited avg %.3f max %.2f ms), %llu taken back and built here, %llu built here with none started; stale %llu "
                 "(%.2f ms, max %.2f); caught-up gaps %llu tick frames (%llu started later in the tick, %llu next ticks built here); "
                 "%llu built requests dropped; spark buffer writes %llu (%.3f MB a frame; DYNBUF 2 fence copies at most these), grows %llu "
                 "since the start (%.3f MB padded), sized %zu vertices / %zu indices\n",
                 at_exit ? ", at exit" : "", static_cast<unsigned long long>(sdl_.frames), static_cast<unsigned long long>(sdl_.kicked),
                 static_cast<unsigned long long>(s2a_.two), static_cast<unsigned long long>(s2a_.ready), static_cast<unsigned long long>(sdl_.helper),
                 sdl_.helper ? double(sdl_.wait_ns) / 1e6 / double(sdl_.helper) : 0.0, double(sdl_.wait_max) / 1e6,
                 static_cast<unsigned long long>(sdl_.back), static_cast<unsigned long long>(sdl_.here), static_cast<unsigned long long>(sdl_.stale),
                 double(sdl_.stale_ns) / 1e6, double(s2a_.stale_max) / 1e6, static_cast<unsigned long long>(s2a_.gap),
                 static_cast<unsigned long long>(s2a_.gap_late), static_cast<unsigned long long>(s2a_.gap_here),
                 static_cast<unsigned long long>(s2a_.dropped), static_cast<unsigned long long>(s2a_.uploads), double(s2a_.upload_bytes) / 1048576.0 / fr,
                 static_cast<unsigned long long>(s2a_.grows), double(s2a_.grow_bytes) / 1048576.0, s2a_.vcap, s2a_.icap);
    if (sparks60) sparks60_line(at_exit);
    if (!at_exit) {   // the window's tallies restarted (the grows, the gap state and the sizes kept)
        SparkDue2 k;
        k.grows = s2a_.grows;
        k.grow_bytes = s2a_.grow_bytes;
        k.gap_open = s2a_.gap_open;
        k.vcap = s2a_.vcap;
        k.icap = s2a_.icap;
        s2a_ = k;
    }
}

namespace {
// the newest last-spawn time of the six arrays (+0x44 normal bank, +0x90 crash bank); false: none finite
bool spark_newest_spawn(const std::shared_ptr<const SparkArrayState> (&arr)[6], float& t) {
    bool any = false;
    for (const auto& s : arr) {
        if (!s) continue;
        for (int off : {0x44, 0x90}) {
            float f;
            std::memcpy(&f, s->head + off, 4);
            if (!std::isfinite(f)) continue;
            if (!any || f > t) t = f;
            any = true;
        }
    }
    return any;
}
}  // namespace

// a new spawn's delay, from the VBlank of the tick that first holds it (its poll: the spawn came in that tick's Update
// before it) to the first frame drawing a build that holds it
void Effects::sparks_delay_frame(const FrameEffects& fx, const ContactFx& c) {
    if (!async_sparks) return;   // the live window only (offline / shots draw each tick's own build)
    ++sdl_.frames;
    float t = 0;
    if (c.sparks_valid && spark_newest_spawn(c.sparks, t) && t > 0.0f && (!sdl_.have_seen || t > sdl_.seen)) {
        if (sdl_.have_seen && !sdl_.pending) {   // a new spawn (the first one seen only sets the base)
            sdl_.pending = true;
            sdl_.pend_t = t;
            sdl_.pend_vb = fx.tick_vblank;
            sdl_.pend_ns = b3live::clock_ns();
        }
        sdl_.seen = t;
        sdl_.have_seen = true;
    }
    float d = 0;
    if (sdl_.pending && spark_cached_ && spark_key_.valid && spark_newest_spawn(spark_key_.arrays, d) && d >= sdl_.pend_t) {
        const double ms = double(b3live::clock_ns() - sdl_.pend_ns) / 1e6;
        const double vb_now = sparks_vblank_now ? double(sparks_vblank_now()) : double(fx.tick_vblank) + ms * 60.0 / 1001.0;
        if (sdl_.vb.size() < 4096) {
            sdl_.vb.push_back(float(vb_now - double(sdl_.pend_vb)));
            sdl_.ms.push_back(float(ms));
        }
        ++sdl_.events;
        sdl_.pending = false;
    }
    if (sdl_.frames % 600 == 0) sparks_delay_line(false);
}

void Effects::sparks_delay_line(bool at_exit) {
    if (!async_sparks || sdl_.frames == 0 || (at_exit && sdl_.frames % 600 == 0)) return;
    if (sparks2_on()) sparks2_line(at_exit);   // first (it reads these tallies before they restart)
    auto pct = [](std::vector<float> v, int p) -> double {
        if (v.empty()) return 0.0;
        const std::size_t k = std::min(v.size() - 1, v.size() * std::size_t(p) / 100);
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(k), v.end());
        return double(v[k]);
    };
    auto mx = [](const std::vector<float>& v) -> double { return v.empty() ? 0.0 : double(*std::max_element(v.begin(), v.end())); };
    const double n = double(std::max<std::uint64_t>(1, sdl_.here + sdl_.helper + sdl_.back));
    std::fprintf(stderr,
                 "[b3live] SPARKS-1 sparks (B3NATIVE_SPARKS_DUE %d%s): %llu frames, %llu new spawns drawn: spawn VBlank (its tick's poll) to "
                 "first drawn VBlank p50 %.1f p90 %.1f max %.1f (ms from its tick's first frame p50 %.1f p90 %.1f max %.1f); %llu builds drawn",
                 sparks_due ? 1 : 0, at_exit ? ", at exit" : "", static_cast<unsigned long long>(sdl_.frames), static_cast<unsigned long long>(sdl_.events),
                 pct(sdl_.vb, 50), pct(sdl_.vb, 90), mx(sdl_.vb), pct(sdl_.ms, 50), pct(sdl_.ms, 90), mx(sdl_.ms),
                 static_cast<unsigned long long>(sdl_.builds));
    if (sparks_due)
        std::fprintf(stderr, " (%.2f ms a build, max %.2f): %llu started on the helper; joined %llu run by the helper (waited %.3f ms each, max %.2f), "
                     "%llu taken back and built here, %llu built here with none started, %llu started for another tick (dropped); %.3f ms a frame here",
                     double(sdl_.build_us) / 1000.0 / n, double(sdl_.build_us_max) / 1000.0, static_cast<unsigned long long>(sdl_.kicked),
                     static_cast<unsigned long long>(sdl_.helper), sdl_.helper ? double(sdl_.wait_ns) / 1e6 / double(sdl_.helper) : 0.0,
                     double(sdl_.wait_max) / 1e6, static_cast<unsigned long long>(sdl_.back), static_cast<unsigned long long>(sdl_.here),
                     static_cast<unsigned long long>(sdl_.stale), double(sdl_.here_ns) / 1e6 / double(std::max<std::uint64_t>(1, sdl_.frames)));
    std::fprintf(stderr, "\n");
    if (sparks_due && sparks_cut_on()) sparks_due2_line(at_exit);   // before the tallies restart
    if (!at_exit) {   // the window's tallies restarted (the spawn state kept)
        SparkDelay k;
        k.have_seen = sdl_.have_seen;
        k.seen = sdl_.seen;
        k.pending = sdl_.pending;
        k.pend_t = sdl_.pend_t;
        k.pend_vb = sdl_.pend_vb;
        k.pend_ns = sdl_.pend_ns;
        sdl_ = std::move(k);
    }
}

// effects.h: the measurement line's switch, tallies and line
bool Effects::sparks2_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_SPARKS2_LINE"); return (e && *e == '1') || sparks_cut_on(); }();
    return on;
}

// one build taken in to be drawn (every path; `here`: built on the render thread by the synchronous path; the due
// path's own builds here are its SPARKS-1 tallies); the buffers are spark_'s (the build was swapped in or built there)
void Effects::sparks2_build(const SparkStats& st, long long us, bool ok, bool here) {
    ++s2_.builds;
    if (here) ++s2_.here;
    if (s2_.build_ms.size() < 4096) s2_.build_ms.push_back(float(double(us) / 1000.0));
    s2_.vis_sum += std::uint64_t(std::max(0, st.vis_max));
    s2_.vis_max = std::max<std::uint64_t>(s2_.vis_max, std::uint64_t(std::max(0, st.vis_max)));
    s2_.work += std::uint64_t(std::max(0LL, st.work));
    s2_.kept += std::uint64_t(std::max(0LL, st.kept));
    if (ok) {
        const std::uint64_t bytes = std::uint64_t(spark_.verts.size()) * sizeof(b3gfx::Vertex) + std::uint64_t(spark_.idx.size()) * 4u;
        s2_.upload += bytes;
        s2_.upload_max = std::max(s2_.upload_max, bytes);
        if (spark_.verts.size() > s2_.peak_verts) {
            s2_.peak_verts = spark_.verts.size();
            ++s2_.peaks;
        }
    }
}

void Effects::sparks2_frame(const FrameEffects& fx, const ContactFx& c) {
    ++s2_.frames;
    const std::uint64_t drawn = spark_cached_ ? std::uint64_t(std::max(0, spark_quads_)) : 0u;
    s2_.quads_sum += drawn;
    s2_.quads_max = std::max(s2_.quads_max, drawn);
    float tnow = 0;
    const int live_n = spark_live_arrays(c, &tnow);
    const bool now_ok = live_n >= 0;
    const bool live = live_n > 0;
    const std::uint64_t ns = b3live::clock_ns();
    if (s2_.live_prev && !live && !s2_.end_pending) {   // the game's sparks ended this tick
        s2_.end_pending = true;
        s2_.end_vb = fx.tick_vblank;
        s2_.end_ns = ns;
        s2_.end_t = tnow;
        s2_.end_t_ok = now_ok;
    }
    if (s2_.end_pending && live) {   // back before the drawn ones went
        s2_.end_pending = false;
        ++s2_.relit;
    }
    if (s2_.end_pending && drawn == 0) {   // the first frame drawing none
        const double ms = double(ns - s2_.end_ns) / 1e6;
        const double vb_now = sparks_vblank_now ? double(sparks_vblank_now()) : double(s2_.end_vb) + ms * 60.0 / 1001.0;
        if (s2_.lag_vb.size() < 4096) {
            s2_.lag_vb.push_back(float(vb_now - double(s2_.end_vb)));
            s2_.lag_ms.push_back(float(ms));
            s2_.lag_game.push_back(now_ok && s2_.end_t_ok ? (tnow - s2_.end_t) * 1000.0f : 0.0f);
        }
        ++s2_.ends;
        s2_.end_pending = false;
    }
    s2_.live_prev = live;
    if (drawn && spark_key_.valid && spark_key_.history && c.sparks_valid && c.history) {   // the drawn build's tick
        ++s2_.behind_seen;
        if (spark_key_.history != c.history) {
            ++s2_.behind;
            const double d = double(spark_history_time(*c.history) - spark_history_time(*spark_key_.history)) * 1000.0;
            s2_.behind_ms_sum += d;
            s2_.behind_ms_max = std::max(s2_.behind_ms_max, d);
        }
    }
    if (!async_sparks && s2_.frames % 600 == 0) sparks2_line(false);   // (live window: with the SPARKS-1 line)
}

void Effects::sparks2_line(bool at_exit) {
    if (s2_.frames == 0 || (at_exit && s2_.frames % 600 == 0)) return;
    auto pct = [](std::vector<float> v, int p) -> double {
        if (v.empty()) return 0.0;
        const std::size_t k = std::min(v.size() - 1, v.size() * std::size_t(p) / 100);
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(k), v.end());
        return double(v[k]);
    };
    auto mx = [](const std::vector<float>& v) -> double { return v.empty() ? 0.0 : double(*std::max_element(v.begin(), v.end())); };
    auto avg = [](const std::vector<float>& v) -> double {
        double s = 0;
        for (float f : v) s += double(f);
        return v.empty() ? 0.0 : s / double(v.size());
    };
    const bool due = async_sparks && sparks_due;
    const double fr = double(std::max<std::uint64_t>(1, s2_.frames));
    const double nb = double(std::max<std::uint64_t>(1, s2_.builds));
    const std::uint64_t here = s2_.here + (due ? sdl_.here + sdl_.back : 0u);
    const std::uint64_t here_ns = s2_.here_ns + (due ? sdl_.here_ns : 0u);
    std::fprintf(stderr,
                 "[b3live] SPARKS-2 (CUT %d DUE %d async %d%s): %llu frames; spawn->drawn VBlanks p50 %.1f p90 %.1f max %.1f (%llu spawns, live window); "
                 "end lag %llu ends (%llu re-lit): VBlanks p50 %.1f max %.1f, wall ms p50 %.1f max %.1f, game ms p50 %.1f max %.1f; "
                 "behind %llu of %llu frames (game ms avg %.1f max %.1f); ",
                 sparks_cut_on() ? 1 : 0, sparks_due ? 1 : 0, async_sparks ? 1 : 0, at_exit ? ", at exit" : "",
                 static_cast<unsigned long long>(s2_.frames), pct(sdl_.vb, 50), pct(sdl_.vb, 90), mx(sdl_.vb),
                 static_cast<unsigned long long>(sdl_.events), static_cast<unsigned long long>(s2_.ends), static_cast<unsigned long long>(s2_.relit),
                 pct(s2_.lag_vb, 50), mx(s2_.lag_vb), pct(s2_.lag_ms, 50), mx(s2_.lag_ms), pct(s2_.lag_game, 50), mx(s2_.lag_game),
                 static_cast<unsigned long long>(s2_.behind), static_cast<unsigned long long>(s2_.behind_seen),
                 s2_.behind ? s2_.behind_ms_sum / double(s2_.behind) : 0.0, s2_.behind_ms_max);
    std::fprintf(stderr,
                 "builds %llu: ms avg %.2f p99 %.2f max %.2f; join wait avg %.3f max %.2f ms (%llu joined); here %llu builds, %.3f ms a frame; "
                 "stale %llu (%.2f ms); quads a frame avg %.0f max %llu; vis avg %.2f max %llu; block-intervals a build held %.0f built %.0f; "
                 "upload %.3f MB a frame, max %.3f MB a build, %llu new peaks (%zu vertices)\n",
                 static_cast<unsigned long long>(s2_.builds), avg(s2_.build_ms), pct(s2_.build_ms, 99), mx(s2_.build_ms),
                 due && sdl_.helper ? double(sdl_.wait_ns) / 1e6 / double(sdl_.helper) : 0.0, due ? double(sdl_.wait_max) / 1e6 : 0.0,
                 static_cast<unsigned long long>(due ? sdl_.helper : 0u), static_cast<unsigned long long>(here), double(here_ns) / 1e6 / fr,
                 static_cast<unsigned long long>(due ? sdl_.stale : 0u), due ? double(sdl_.stale_ns) / 1e6 : 0.0,
                 double(s2_.quads_sum) / fr, static_cast<unsigned long long>(s2_.quads_max), double(s2_.vis_sum) / nb,
                 static_cast<unsigned long long>(s2_.vis_max), double(s2_.work) / nb, double(s2_.kept) / nb, double(s2_.upload) / 1048576.0 / fr,
                 double(s2_.upload_max) / 1048576.0, static_cast<unsigned long long>(s2_.peaks), s2_.peak_verts);
    if (!at_exit) {   // the window's tallies restarted (the end / peak state kept)
        Sparks2 k;
        k.live_prev = s2_.live_prev;
        k.end_pending = s2_.end_pending;
        k.end_t = s2_.end_t;
        k.end_t_ok = s2_.end_t_ok;
        k.end_vb = s2_.end_vb;
        k.end_ns = s2_.end_ns;
        k.peak_verts = s2_.peak_verts;
        s2_ = std::move(k);
    }
}

void Effects::draw_sparks(b3gfx::Device& dev, const FrameEffects& fx, std::vector<b3gfx::DrawItem>& out, EffectStats* stats) {
    static const bool sparks_off = [] {   // effects.h: B3NATIVE_SPARKS_OFF=1, the no-spark baseline
        const char* e = std::getenv("B3NATIVE_SPARKS_OFF");
        const bool on = e && *e == '1';
        if (on) std::fprintf(stderr, "[b3live] SPARKS-2 B3NATIVE_SPARKS_OFF 1: no spark is built or drawn (debug baseline)\n");
        return on;
    }();
    if (sparks_off) return;
    sync(dev);   // ids from before a Device::clear_resources are dropped
    spark_draw_half_ = false;   // set by the A3 path for this frame only
    if (!fx.valid || !fx.effects_on || !particles || !sparks) return;   // SPARKS
    const ContactFx& c = fx.contact;
    if (sparks60) {   // only on the A2 path (said once when it is not taken)
        static bool said = false;
        if (!said && !(async_sparks && sparks_due && sparks_cut_on())) {
            said = true;
            std::fprintf(stderr, "[b3live] SPARKS-2 B3NATIVE_SPARKS60 1 ignored here: needs the live window with B3NATIVE_SPARKS_DUE 1 and "
                                 "B3NATIVE_SPARKS_CUT 1 (async %d, DUE %d, CUT %d): every frame draws its tick's build\n",
                         async_sparks ? 1 : 0, sparks_due ? 1 : 0, sparks_cut_on() ? 1 : 0);
        }
    }
    if (async_sparks && sparks_due) {   // this frame's own tick's sparks by its deadline (effects.h sparks_due)
        sparks_due_build(dev, fx, c);
    } else if (async_sparks) {   // the worker's finished build in, a new tick's build out; draw what is uploaded
        if (spark_job_.valid() && spark_job_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            SparkBuild b = spark_job_.get();
            spark_.verts.swap(b.verts);
            spark_.idx.swap(b.idx);
            spark_cached_ = b.ok;
            spark_quads_ = b.quads;
            if (b.ok) {
                dev.update_vertex_buffer(spark_.vb, spark_.verts.data(), spark_.verts.size());
                dev.update_index_buffer(spark_.ib, spark_.idx.data(), spark_.idx.size());
            }
            spark_key_ = spark_job_key_;
            ++sdl_.builds;
            if (sparks2_on()) sparks2_build(b.st, b.us, b.ok, false);
        }
        if (!c.sparks_valid) { spark_cached_ = false; spark_key_ = SparkKey{}; }
        else if (!spark_key_.same(c, fx.spark_cam914, sparks) && !spark_job_.valid()) {
            set_spark_key(spark_job_key_, c, fx.spark_cam914, sparks);
            std::uint32_t cam[4];
            std::memcpy(cam, fx.spark_cam914, sizeof cam);
            const int level = sparks;
            auto job = [c, cam, level]() {   // the tick's objects are shared_ptrs: copied, kept alive
                SparkBuild b;
                SparkStats ss;
                const std::uint64_t t0 = b3live::clock_ns();   // the build's time (the line)
                b.ok = build_sparks(c, cam, b.verts, b.idx, &ss, level);
                b.us = static_cast<long long>((b3live::clock_ns() - t0) / 1000);
                b.quads = ss.quads;
                b.st = ss;
                return b;
            };
            FxWorker* w = fx_worker();   // dlworld fix 2
            spark_job_ = w ? w->submit(std::move(job)) : std::async(std::launch::async, std::move(job));
        }
    } else if (!c.sparks_valid || !spark_key_.same(c, fx.spark_cam914, sparks)) {   // a new tick's sparks (else the uploaded ones)
        spark_.verts.clear();
        spark_.idx.clear();
        SparkStats ss;
        const std::uint64_t t0 = b3live::clock_ns();
        spark_cached_ = build_sparks(c, fx.spark_cam914, spark_.verts, spark_.idx, &ss, sparks);
        const std::uint64_t t1 = b3live::clock_ns();
        spark_quads_ = ss.quads;
        if (spark_cached_) {
            dev.update_vertex_buffer(spark_.vb, spark_.verts.data(), spark_.verts.size());
            dev.update_index_buffer(spark_.ib, spark_.idx.data(), spark_.idx.size());
        }
        set_spark_key(spark_key_, c, fx.spark_cam914, sparks);
        ++sdl_.builds;
        if (sparks2_on()) {   // built here (the render thread)
            sparks2_build(ss, static_cast<long long>((t1 - t0) / 1000), spark_cached_, true);
            s2_.here_ns += t1 - t0;
        }
    }
    if (sparks2_on()) sparks2_frame(fx, c);   // before the SPARKS-1 line (which prints this one)
    sparks_delay_frame(fx, c);   // the delay line (every path)
    const bool half = spark_draw_half_;
    if (half ? !spark_half_cached_ : !spark_cached_) return;
    const Trail& st = half ? spark_half_ : spark_;
    if (stats) stats->sparks = half ? spark_half_quads_ : spark_quads_;
    const char* spark_name = spark_texture_name();
    const b3gfx::TextureId tex = texture_memo(dev, spark_tex_, spark_name, std::strlen(spark_name));
    b3live::fx_vb_note(half ? b3live::kFxVbSparksHalf : b3live::kFxVbSparks, st.vb);   // RACE-60 crash windows (b)
    b3gfx::DrawItem d;
    d.vertices = st.vb;
    d.indices = st.ib;
    d.index_count = std::uint32_t(st.idx.size());
    d.texture = tex;
    d.textured = tex != b3gfx::kNone;
    d.blend = b3gfx::Blend::kAlpha;
    d.shading = b3gfx::Shading::kTrack;   // MODULATE on GS colours, as the other effects
    d.track_type = 0;
    d.gs_test = 0x71001;                  // ATE, ATST NEVER, AFAIL FB_ONLY, ZTE, ZTST GREATER
    d.lighting = 0;
    d.effect = true;
    d.post_fog = true;                    // after CB3Fog::Render, unfogged
    d.gs_alpha = 0x48;                    // Cs As + Cd
    d.clamp_uv = true;                    // CLAMP_1 5
    d.night_glow = true;                  // night mode: sparks stay bright
    out.push_back(d);
}

namespace {
// B3_POPCORN_FAST (default on in a native build, off in the exact one; 1 / 0 sets it): build_popcorn_fast, the same
// bytes; B3_POPCORN_HW (default 1; 0 = ref's operations): its particle and fade passes on the float unit
bool popcorn_fast_on() {
    static const bool fast = [] {
        const char* e = std::getenv("B3_POPCORN_FAST");
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        return !(e && *e == '0');
#else
        return e && *e && *e != '0';
#endif
    }();
    return fast;
}
bool popcorn_hw_on() {
    static const bool hw = [] { const char* e = std::getenv("B3_POPCORN_HW"); return !(e && *e == '0'); }() && b3asset::popcorn_hw_available();
    return hw;
}
}  // namespace

int Effects::popcorn_build(const FrameEffects& fx, const Camera& game, const Camera& view, bool fast, bool hw) {
    const ContactFx& c = fx.contact;
    popcorn_.verts.clear();
    popcorn_.idx.clear();
    popcorn_draws_.clear();
    return fast ? build_popcorn_fast(c, game, fx.trail_cam, fx.now, view, popcorn_.verts, popcorn_.idx, popcorn_draws_, popcorn, fx.tick_dt, popcorn_scratch_, hw)
                : build_popcorn(c, game, fx.trail_cam, fx.now, view, popcorn_.verts, popcorn_.idx, popcorn_draws_, popcorn, fx.tick_dt);
}

void Effects::popcorn_job(void* self) {
    Effects& e = *static_cast<Effects*>(self);
    const std::uint64_t t0 = b3perf::now_ns();
    if (e.psplit_on_) e.popcorn_split_claim(true);   // the helper's arrays
    else e.pk_.n = e.popcorn_build(*e.pk_.fx, *e.pk_.game, *e.pk_.view, e.pk_.fast, e.pk_.hw);
    e.pk_.ns = b3perf::now_ns() - t0;
}

namespace {
// B3NATIVE_POPCORN_SPLIT (default 1; 0: the helper builds the whole set as WP-K)
bool popcorn_split_env() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_POPCORN_SPLIT"); return !(e && *e == '0'); }();
    return on;
}
// effects.h PopcornDirectStats: B3NATIVE_POPCORN_DIRECT 0 / 1 / 2 (2: each build also joined and compared). Off while
// B3_POPCORN_CHECK or B3_POPCORN_ASYNC_CHECK is on (both compare the joined popcorn_ arrays).
int popcorn_direct_env() {
    static const int mode = [] {
        const char* e = std::getenv("B3NATIVE_POPCORN_DIRECT");
        int m = e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
        const char* c1 = std::getenv("B3_POPCORN_CHECK");
        const char* c2 = std::getenv("B3_POPCORN_ASYNC_CHECK");
        const bool other = (c1 && std::atoi(c1) > 0) || (c2 && std::atoi(c2) > 0);
        if (m > 0) {
            std::printf("[b3live] RACE-60 WP-1 B3NATIVE_POPCORN_DIRECT %d%s\n", m,
                        other ? ": OFF (B3_POPCORN_CHECK / B3_POPCORN_ASYNC_CHECK compare the joined arrays)"
                              : (m == 2 ? ": the split popcorn build queued from its parts, every build also joined and compared"
                                        : ": the split popcorn build queued from its parts (no join)"));
            std::fflush(stdout);
        }
        return other ? 0 : m;
    }();
    return mode;
}
bool popcorn_direct_wait_env() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_POPCORN_DIRECT_WAIT"); return e && *e && *e != '0'; }();
    return on;
}
}  // namespace

// the four parts joined into popcorn_ (the WP-T join's vertices and indices; its draws are made by the caller)
void Effects::popcorn_join_parts() {
    std::vector<b3gfx::Vertex>& vs = popcorn_.verts;
    std::vector<std::uint32_t>& is = popcorn_.idx;
    vs.clear();
    is.clear();
    std::size_t nv = 0, ni = 0;
    for (const PopcornPart& p : pparts_) { nv += p.verts.size(); ni += p.idx.size(); }
    vs.reserve(nv);
    is.reserve(ni);
    for (int a = 0; a < 4; ++a) {
        const PopcornPart& p = pparts_[a];
        const std::uint32_t vb = std::uint32_t(vs.size());
        vs.insert(vs.end(), p.verts.begin(), p.verts.end());
        const std::size_t i0 = is.size();
        is.resize(i0 + p.idx.size());
        for (std::size_t k = 0; k < p.idx.size(); ++k) is[i0 + k] = p.idx[k] + vb;
    }
}

void Effects::popcorn_direct_log(bool at_exit) const {
    if (!pds_.splits) return;
    const double s = double(pds_.splits), b = pds_.builds ? double(pds_.builds) : 1.0;
    std::printf("[b3live] RACE-60 WP-1 popcorn direct (B3NATIVE_POPCORN_DIRECT %d, WAIT %d)%s: %llu split builds, %llu with sprites: %llu direct "
                "writes, %llu fallbacks (joined, as before); T0 wait %.3f ms a build (%.1f ms in all), T0 take-back + own arrays %.3f ms a build, "
                "the queued writes %.3f ms a build with sprites; %llu waited without building; check %llu compared, %llu differ\n",
                popcorn_direct_env(), popcorn_direct_wait_env() ? 1 : 0, at_exit ? " at exit" : "", (unsigned long long)pds_.splits,
                (unsigned long long)pds_.builds, (unsigned long long)pds_.direct, (unsigned long long)pds_.fallback, double(pds_.wait_ns) * 1e-6 / s,
                double(pds_.wait_ns) * 1e-6, double(pds_.here_ns) * 1e-6 / s, double(pds_.write_ns) * 1e-6 / b, (unsigned long long)pds_.waited_only,
                (unsigned long long)pds_.checked, (unsigned long long)pds_.bad);
    std::fflush(stdout);
}

// effects.h PopcornPart: take arrays until none is left; each built alone into its own vectors
void Effects::popcorn_split_claim(bool helper) {
    PopcornScratch& w = helper ? popcorn_scratch_h_ : popcorn_scratch_;
    const FrameEffects& fx = *pk_.fx;
    for (;;) {
        const int k = psplit_next_.v.fetch_add(1, std::memory_order_acq_rel);
        if (k >= 4) break;
        const int a = psplit_order_[k];
        PopcornPart& p = pparts_[a];
        p.verts.clear();
        p.idx.clear();
        p.draws.clear();
        p.n = build_popcorn_fast_array(a, fx.contact, *pk_.game, fx.trail_cam, fx.now, *pk_.view, p.verts, p.idx, p.draws, popcorn, fx.tick_dt, w, pk_.hw);
        if (helper) psplit_helper_arrays_.v.fetch_add(1, std::memory_order_relaxed);
    }
}

void Effects::popcorn_kick(const FrameEffects& fx, const Camera& game, const Camera& view, bool gpu_kick_site) {
    static const bool on = [] {
        const char* e = std::getenv("B3NATIVE_POPCORN_ASYNC");
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        return !(e && *e == '0');
#else
        return e && *e && *e != '0';
#endif
    }();
    if (!on || pk_.on || pgk_.on) return;
    if (pg_dev_ok_) {   // the GPU expands the popcorn (no build to start)
        if (gpu_kick_site && popcorn_gpu_kick_env() > 0) popcorn_gpu_kick(fx);   // a new tick's pack started instead
        return;
    }
    const ContactFx& c = fx.contact;
    if (!fx.valid || !fx.effects_on || !particles || !popcorn || !c.popcorn_valid || !c.scrapes_valid || !c.scrape_gate) return;
    if (!popcorn_helper_) popcorn_helper_ = std::make_unique<SideWorker>("popcorn", "B3NATIVE_POPCORN_CORE", "23", "B3NATIVE_POPCORN_PRIO", 0);
    if (!popcorn_helper_->ok()) return;
    b3rmark::M rm(b3rmark::kPopKick);
    pk_.fx = &fx;
    pk_.game = &game;
    pk_.view = &view;
    pk_.fast = popcorn_fast_on();
    pk_.hw = popcorn_hw_on();
    pk_.n = 0;
    pk_.ns = 0;
    pk_.on = true;
    psplit_on_ = pk_.fast && popcorn_split_env();
    if (psplit_on_) {   // the arrays largest-first by the last build (the helper starts on the largest)
        int o[4] = {0, 1, 2, 3};
        std::stable_sort(o, o + 4, [this](int x, int y) { return psplit_last_[x] > psplit_last_[y]; });
        for (int k = 0; k < 4; ++k) psplit_order_[k] = o[k];
        psplit_next_.v.store(0, std::memory_order_relaxed);
        psplit_helper_arrays_.v.store(0, std::memory_order_relaxed);
    }
    popcorn_helper_->kick(&Effects::popcorn_job, this);
    ++pks_.kicks;
}

void Effects::popcorn_settle() {
    popcorn_gpu_kick_settle();   // CRASH60-D C (nothing when none started)
    if (!pk_.on) return;
    if (!popcorn_helper_->take_back()) popcorn_helper_->wait();
    pk_.on = false;
    ++pks_.dropped;
}

void Effects::popcorn_kick_log(bool at_exit) const {
    if (!pks_.kicks) return;
    const double h = pks_.helper ? double(pks_.helper) : 1.0, t = pks_.taken ? double(pks_.taken) : 1.0;
    std::printf("[b3live] WP-K popcorn helper (B3NATIVE_POPCORN_ASYNC)%s: %llu builds started: %llu on the helper (render thread waited %.3f ms a "
                "build, helper %.3f ms a build), %llu taken back (%.3f ms a build here), %llu dropped, %llu not matched; check %llu compared, %llu differ\n",
                at_exit ? " at exit" : "", (unsigned long long)pks_.kicks, (unsigned long long)pks_.helper, double(pks_.wait_ns) * 1e-6 / h,
                double(pks_.helper_ns) * 1e-6 / h, (unsigned long long)pks_.taken, double(pks_.taken_ns) * 1e-6 / t, (unsigned long long)pks_.dropped,
                (unsigned long long)pks_.missed, (unsigned long long)pks_.checked, (unsigned long long)pks_.bad);
    if (pks_.split_builds) {
        const double b = double(pks_.split_builds);
        std::printf("[b3live] WP-T popcorn split (B3NATIVE_POPCORN_SPLIT)%s: %llu builds: arrays built on the helper %llu, here %llu; the render thread "
                    "%.3f ms a build building, the join %.3f ms a build; sprites a build by array %.1f / %.1f / %.1f / %.1f\n",
                    at_exit ? " at exit" : "", (unsigned long long)pks_.split_builds, (unsigned long long)pks_.arrays_helper,
                    (unsigned long long)pks_.arrays_here, double(pks_.here_ns) * 1e-6 / b, double(pks_.join_ns) * 1e-6 / b, double(pks_.sprites[0]) / b,
                    double(pks_.sprites[1]) / b, double(pks_.sprites[2]) / b, double(pks_.sprites[3]) / b);
    }
    std::fflush(stdout);
}

// Popcorn: RenderPostFogEffects 0x261E00 draws the four CB3PopcornArray first, only while the player's crash flag
// (gWorld + 0x12C63A = the view race car +0x18EA) is set.
void Effects::draw_popcorn(b3gfx::Device& dev, const FrameEffects& fx, const Camera& game, const Camera& view, std::vector<b3gfx::DrawItem>& out,
                           EffectStats* stats) {
    sync(dev);   // ids from before a Device::clear_resources are dropped
    fx_prio_crash();   // CRASH60 WP-D item B (B3NATIVE_FX_PRIO_CRASH; nothing when 0)
    const ContactFx& c = fx.contact;
    const bool want = fx.valid && fx.effects_on && particles && popcorn && c.popcorn_valid && c.scrapes_valid && c.scrape_gate;
    if (popcorn_gpu_env() == 1) {   // CRASH60 WP-A (B3NATIVE_POPCORN_GPU 1)
        pg_dev_ok_ = dev.popcorn_gpu_ok();
        if (pg_dev_ok_) {
            if (pk_.on) popcorn_settle();   // (a build started before the device said yes)
            if (want) draw_popcorn_gpu(dev, fx, game, view, out, stats);
            return;
        }
        ++pg_.dev_off;   // (the device has no popcorn_v program: the CPU build below)
    }
    bool kicked = false, built = false;
    // B3NATIVE_FX_DUE_STALE: this frame's build not made here (none started for it, or the helper has not begun it):
    // the last frame's sprites drawn again (popcorn_.vb / popcorn_draws_ as they are)
    const bool pop_stale = want && !popcorn_draws_.empty() && fx_stale_allowed(fxs_.pop_run);
    const bool pop_crash = want && fx_due_stale_env() && b3live::audio_scene::crash().load(std::memory_order_relaxed);
    bool pop_redraw = false;
    const int dmode = popcorn_direct_env();   // RACE-60 WP-1 (B3NATIVE_POPCORN_DIRECT)
    bool direct_pending = false;              // (the four parts not joined: queued from pparts_ at the upload below)
    if (pk_.on) {   // the build started on the helper (popcorn_kick), if it is this one
        if (want && pk_.fx == &fx && pk_.game == &game && pk_.view == &view && pop_stale && popcorn_helper_->take_back()) {
            pk_.on = false;   // the helper has not begun it: not built here (the last sprites drawn again below)
            pop_redraw = true;
        } else if (want && pk_.fx == &fx && pk_.game == &game && pk_.view == &view) {
            B3PERF_SCOPE(kFxPopcorn);
            if (psplit_on_) {   // the arrays the helper has not taken built here, then the four joined
                const std::uint64_t h0 = b3perf::now_ns();
                const bool took = popcorn_helper_->take_back();
                // B3NATIVE_POPCORN_DIRECT_WAIT: the helper has started: it takes every array (its claim loop runs until
                // none is left), the render thread only waits
                const bool wait_only = dmode > 0 && !took && popcorn_direct_wait_env();
                if (wait_only) {
                    ++pds_.waited_only;
                } else {
                    b3rmark::M rm(b3rmark::kPopTake);
                    popcorn_split_claim(false);
                }
                const std::uint64_t h1 = b3perf::now_ns();
                if (dmode > 0) pds_.here_ns += h1 - h0;
                pks_.here_ns += h1 - h0;
                if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpPopBack, h1 - h0);   // RACE-60 WP-1 (built here)
                if (took) {
                    ++pks_.taken;
                    pks_.taken_ns += h1 - h0;
                } else {
                    b3rmark::M rm(b3rmark::kPopWait);
                    const std::uint64_t wns = popcorn_helper_->wait();
                    pks_.wait_ns += wns;
                    if (dmode > 0) pds_.wait_ns += wns;
                    if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpPopWait, wns);
                    ++pks_.helper;
                    pks_.helper_ns += pk_.ns;
                    kicked = true;
                    pks_.arrays_helper += std::uint64_t(psplit_helper_arrays_.v.load(std::memory_order_relaxed));
                }
                const std::uint64_t j0 = b3perf::now_ns();
                if (dmode > 0) {   // the draws and the tallies as the join below makes them; the arrays stay in pparts_
                    popcorn_draws_.clear();
                    std::uint32_t ib = 0;
                    int total = 0;
                    for (int a = 0; a < 4; ++a) {
                        const PopcornPart& p = pparts_[a];
                        for (PopcornDraw d : p.draws) {
                            d.first += ib;
                            popcorn_draws_.push_back(d);
                        }
                        ib += std::uint32_t(p.idx.size());
                        total += p.n;
                        pks_.sprites[a] += std::uint64_t(p.n);
                        psplit_last_[a] = p.n;
                    }
                    pk_.n = total;
                    ++pks_.split_builds;
                    pks_.arrays_here += 4 - (took ? 0 : std::uint64_t(psplit_helper_arrays_.v.load(std::memory_order_relaxed)));
                    pks_.join_ns += b3perf::now_ns() - j0;
                    ++pds_.splits;
                    direct_pending = true;
                } else {
                std::vector<b3gfx::Vertex>& vs = popcorn_.verts;
                std::vector<std::uint32_t>& is = popcorn_.idx;
                vs.clear();
                is.clear();
                popcorn_draws_.clear();
                std::size_t nv = 0, ni = 0;
                for (const PopcornPart& p : pparts_) { nv += p.verts.size(); ni += p.idx.size(); }
                vs.reserve(nv);
                is.reserve(ni);
                int total = 0;
                for (int a = 0; a < 4; ++a) {
                    const PopcornPart& p = pparts_[a];
                    const std::uint32_t vb = std::uint32_t(vs.size()), ib = std::uint32_t(is.size());
                    vs.insert(vs.end(), p.verts.begin(), p.verts.end());
                    const std::size_t i0 = is.size();
                    is.resize(i0 + p.idx.size());
                    for (std::size_t k = 0; k < p.idx.size(); ++k) is[i0 + k] = p.idx[k] + vb;
                    for (PopcornDraw d : p.draws) {
                        d.first += ib;
                        popcorn_draws_.push_back(d);
                    }
                    total += p.n;
                    pks_.sprites[a] += std::uint64_t(p.n);
                    psplit_last_[a] = p.n;
                }
                pk_.n = total;
                ++pks_.split_builds;
                pks_.arrays_here += 4 - (took ? 0 : std::uint64_t(psplit_helper_arrays_.v.load(std::memory_order_relaxed)));
                pks_.join_ns += b3perf::now_ns() - j0;
                }
            } else if (popcorn_helper_->take_back()) {
                b3rmark::M rm(b3rmark::kPopTake);
                popcorn_job(this);
                ++pks_.taken;
                pks_.taken_ns += pk_.ns;
                if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpPopBack, pk_.ns);   // RACE-60 WP-1 (taken back)
            } else {
                b3rmark::M rm(b3rmark::kPopWait);
                const std::uint64_t wns = popcorn_helper_->wait();
                pks_.wait_ns += wns;
                if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpPopWait, wns);
                ++pks_.helper;
                pks_.helper_ns += pk_.ns;
                kicked = true;
            }
            pk_.on = false;
            built = true;
            if (kicked && ((pks_.helper + pks_.taken) % 600) == 0) popcorn_kick_log(false);
        } else {
            popcorn_settle();
            ++pks_.missed;
        }
    }
    if (!want) return;
    if (!built && pop_stale) pop_redraw = true;   // none started for this frame: not built here either
    if (pop_redraw) {
        ++fxs_.pop_last;
        ++fxs_.pop_run;
        popcorn_emit(dev, out);
        return;
    }
    fxs_.pop_run = 0;
    if (!built && pop_crash) ++fxs_.pop_here;
    // B3_POPCORN_CHECK=<n>: every n-th build is made both ways (fast / ref) and the vertex / index / draw bytes
    // compared
    const bool fast = popcorn_fast_on(), hw = popcorn_hw_on();
    static const int check_every = [] { const char* e = std::getenv("B3_POPCORN_CHECK"); return e ? std::max(0, std::atoi(e)) : 0; }();
    static const int async_check = [] { const char* e = std::getenv("B3_POPCORN_ASYNC_CHECK"); return e ? std::max(0, std::atoi(e)) : 0; }();
    static const bool log_on = [] { const char* e = std::getenv("B3_POPCORN_LOG"); return e && *e == '1'; }();
    std::vector<PopcornDraw>& draws = popcorn_draws_;
    int n;
    if (built) {   // (on the helper, or taken back and run above)
        n = pk_.n;
    } else {
        B3PERF_SCOPE(kFxPopcorn);   // the popcorn build's share of dl_world (its uploads below are kUpload)
        const bool lf = b3live::longframe_split_on();   // none started: built here (as a build taken back)
        const std::uint64_t lf0 = lf ? b3perf::now_ns() : 0;
        n = popcorn_build(fx, game, view, fast, hw);
        if (lf) b3live::loop_phase_add(b3live::kLpPopBack, b3perf::now_ns() - lf0);
    }
    b3perf::count(b3perf::kPopcorn, std::uint64_t(n));
    ++popcorn_builds_;
    if (kicked && async_check > 0 && pks_.helper % std::uint64_t(async_check) == 0) {   // the helper's build made again here
        std::vector<b3gfx::Vertex> v2;
        std::vector<std::uint32_t> i2;
        std::vector<PopcornDraw> d2;
        const int n2 = fast ? build_popcorn_fast(c, game, fx.trail_cam, fx.now, view, v2, i2, d2, popcorn, fx.tick_dt, popcorn_scratch_, hw)
                            : build_popcorn(c, game, fx.trail_cam, fx.now, view, v2, i2, d2, popcorn, fx.tick_dt);
        bool same = n2 == n && v2.size() == popcorn_.verts.size() && i2.size() == popcorn_.idx.size() && d2.size() == draws.size();
        if (same && !v2.empty()) same = std::memcmp(v2.data(), popcorn_.verts.data(), v2.size() * sizeof v2[0]) == 0;
        if (same && !i2.empty()) same = std::memcmp(i2.data(), popcorn_.idx.data(), i2.size() * sizeof i2[0]) == 0;
        for (std::size_t k = 0; same && k < d2.size(); ++k)
            same = d2[k].array == draws[k].array && d2[k].alpha == draws[k].alpha && d2[k].texture == draws[k].texture &&
                   d2[k].first == draws[k].first && d2[k].count == draws[k].count;
        ++pks_.checked;
        pks_.bad += !same;
        if (!same || pks_.checked % 300 == 1)
            std::printf("[b3live] WP-K popcorn helper check (B3_POPCORN_ASYNC_CHECK %d): %llu builds compared, %llu differ%s\n", async_check,
                        (unsigned long long)pks_.checked, (unsigned long long)pks_.bad, same ? "" : ": this one DIFFERS");
    }
    if (check_every > 0 && popcorn_builds_ % std::uint64_t(check_every) == 0) {
        std::vector<b3gfx::Vertex> v2;
        std::vector<std::uint32_t> i2;
        std::vector<PopcornDraw> d2;
        const int n2 = fast ? build_popcorn(c, game, fx.trail_cam, fx.now, view, v2, i2, d2, popcorn, fx.tick_dt)
                            : build_popcorn_fast(c, game, fx.trail_cam, fx.now, view, v2, i2, d2, popcorn, fx.tick_dt, popcorn_scratch_, hw);
        bool same = n2 == n && v2.size() == popcorn_.verts.size() && i2.size() == popcorn_.idx.size() && d2.size() == draws.size();
        if (same && !v2.empty()) same = std::memcmp(v2.data(), popcorn_.verts.data(), v2.size() * sizeof v2[0]) == 0;
        if (same && !i2.empty()) same = std::memcmp(i2.data(), popcorn_.idx.data(), i2.size() * sizeof i2[0]) == 0;
        for (std::size_t k = 0; same && k < d2.size(); ++k)
            same = d2[k].array == draws[k].array && d2[k].alpha == draws[k].alpha && d2[k].texture == draws[k].texture &&
                   d2[k].first == draws[k].first && d2[k].count == draws[k].count;
        ++popcorn_checked_;
        popcorn_sprites_checked_ += std::uint64_t(n);
        if (!same && popcorn_bad_++ < 20)
            std::fprintf(stderr, "[b3live] popcorn check (S84): build %llu differs: %d / %d sprites, %zu / %zu vertices, %zu / %zu draws (fast %d, hw %d)\n",
                         static_cast<unsigned long long>(popcorn_builds_), n, n2, popcorn_.verts.size(), v2.size(), draws.size(), d2.size(), int(fast), int(hw));
        if (popcorn_checked_ % 600 == 0) popcorn_totals();
    } else if (log_on && popcorn_builds_ % 1200 == 0) {
        popcorn_totals();
    }
    if (stats) stats->popcorn = n;
    if (popcorn_gpu_env() == 2 && popcorn_builds_ % 30 == 0) popcorn_gpu_check(fx, game, view);   // CRASH60 WP-A check
    if (draws.empty()) return;
    if (direct_pending) {   // B3NATIVE_POPCORN_DIRECT: the parts queued as the joined arrays' two jobs
        const std::uint64_t w0 = b3perf::now_ns();
        ++pds_.builds;
        b3gfx::Device::GatherSpan vsp[4], isp[4];
        std::uint32_t vbase = 0;
        for (int a = 0; a < 4; ++a) {
            const PopcornPart& p = pparts_[a];
            vsp[a].data = p.verts.data();
            vsp[a].count = p.verts.size();
            vsp[a].add = 0;
            isp[a].data = p.idx.data();
            isp[a].count = p.idx.size();
            isp[a].add = vbase;   // (the join's `+ vb`: the vertices of the arrays before this one)
            vbase += std::uint32_t(p.verts.size());
        }
        const bool check = dmode == 2;
        bool joined = false, same = true, compared = false;
        if (check) {   // the old join, to compare the queued bytes with
            popcorn_join_parts();
            joined = true;
        }
        const void* wrote = nullptr;
        if (!dev.update_vertex_gather(popcorn_.vb, vsp, 4, &wrote)) {
            if (!joined) popcorn_join_parts();
            dev.update_vertex_buffer(popcorn_.vb, popcorn_.verts.data(), popcorn_.verts.size());
            dev.update_index_buffer(popcorn_.ib, popcorn_.idx.data(), popcorn_.idx.size());
            ++pds_.fallback;
        } else {
            compared = check;
            if (check) {   // (compared now: the queued bytes move with the next call on the device)
                const std::size_t vb = popcorn_.verts.size() * sizeof(b3gfx::Vertex);
                same = vbase == std::uint32_t(popcorn_.verts.size()) && (vb == 0 || (wrote && std::memcmp(wrote, popcorn_.verts.data(), vb) == 0));
            }
            wrote = nullptr;
            if (!dev.update_index_gather(popcorn_.ib, isp, 4, &wrote)) {
                if (!joined) popcorn_join_parts();
                dev.update_index_buffer(popcorn_.ib, popcorn_.idx.data(), popcorn_.idx.size());
                ++pds_.fallback;
            } else {
                ++pds_.direct;
                if (check) {
                    std::size_t ni = 0;
                    for (const PopcornPart& p : pparts_) ni += p.idx.size();
                    const std::size_t ib = popcorn_.idx.size() * sizeof(std::uint32_t);
                    same = same && ni == popcorn_.idx.size() && (ib == 0 || (wrote && std::memcmp(wrote, popcorn_.idx.data(), ib) == 0));
                }
            }
        }
        pds_.write_ns += b3perf::now_ns() - w0;
        if (compared) {
            ++pds_.checked;
            pds_.bad += same ? 0u : 1u;
            if ((!same && pds_.bad <= 20) || pds_.checked % 300 == 0)
                std::printf("[b3live] RACE-60 WP-1 popcorn direct check (B3NATIVE_POPCORN_DIRECT 2): %llu builds compared, %llu differ%s\n",
                            (unsigned long long)pds_.checked, (unsigned long long)pds_.bad, same ? "" : ": this one DIFFERS");
        }
        if (pds_.builds % 600 == 0) popcorn_direct_log(false);
    } else {
    dev.update_vertex_buffer(popcorn_.vb, popcorn_.verts.data(), popcorn_.verts.size());
    dev.update_index_buffer(popcorn_.ib, popcorn_.idx.data(), popcorn_.idx.size());
    }
    popcorn_emit(dev, out);
}

namespace {
// the popcorn draw's GS state as a DrawItem (CRASH60 WP-A's take the same)
b3gfx::DrawItem popcorn_item(b3gfx::TextureId tex, std::uint32_t alpha, const char* texture) {
    b3gfx::DrawItem d;
    d.texture = tex;
    d.textured = tex != b3gfx::kNone;
    d.blend = b3gfx::Blend::kAlpha;
    d.shading = b3gfx::Shading::kTrack;
    d.track_type = 0;
    d.gs_test = 0x53001;              // ATE, ATST NEVER, AFAIL RGB_ONLY, ZTE, ZTST GEQUAL
    d.lighting = 0;
    d.effect = true;
    d.post_fog = true;
    d.gs_alpha = std::uint8_t(alpha & 0xFF);
    if (((d.gs_alpha >> 4) & 3) == 2) d.blend_fix = float((alpha >> 24) & 0xFF) / 128.0f;
    d.clamp_uv = true;                // CLAMP_1 5
    d.night_glow = std::strstr(texture, "spark") != nullptr;   // night mode: the crash's sparks glow, its debris does not
    return d;
}
}  // namespace

// the popcorn's items from popcorn_.vb / ib and popcorn_draws_ as they stand (a new build uploaded, or CRASH60 WP-B's
// redraw of the last one)
void Effects::popcorn_emit(b3gfx::Device& dev, std::vector<b3gfx::DrawItem>& out) {
    if (popcorn_draws_.empty()) return;
    b3live::fx_vb_note(b3live::kFxVbPopcorn, popcorn_.vb);   // RACE-60 crash windows (b)
    for (const PopcornDraw& pd : popcorn_draws_) {
        const b3gfx::TextureId tex = pd.array >= 0 && pd.array < 4 ? texture_memo(dev, popcorn_tex_[pd.array], pd.texture, std::strlen(pd.texture))
                                                                   : texture(dev, pd.texture);
        b3gfx::DrawItem d = popcorn_item(tex, pd.alpha, pd.texture);
        d.vertices = popcorn_.vb;
        d.indices = popcorn_.ib;
        d.first_index = pd.first;
        d.index_count = pd.count;
        out.push_back(d);
    }
}

// ---- CRASH60 WP-A POPCORN-GPU (effects.h) ----
namespace {
// the calling thread's CPU time (ns): the Vita's runClocks (us; it moves only when the thread is switched out, so only
// means are read), elsewhere 0
std::uint64_t pack_thread_cpu_ns() {
#if defined(__vita__)
    SceKernelThreadInfo info{};
    info.size = sizeof info;
    return sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) >= 0 ? std::uint64_t(info.runClocks) * 1000u : 0;
#else
    return 0;
#endif
}
// the frames a pack serves: two ticks of game time (at least 1/30 s)
float popcorn_gpu_window(float tick_dt) { return std::max(2.0f * tick_dt, 1.0f / 30.0f); }
// the pack's lower bound for array lifetime L at `now`: a slot born before now - L is dead for every later frame (a
// hair of margin for the float rounding of now - L)
float popcorn_gpu_lo(float now, float L) { return (now - L) - (std::fabs(now) + std::fabs(L)) * 1e-6f - 1e-6f; }
// the four arrays packed for `now` and window w at `level` into verts (cleared first): each array's first sprite and
// count, the arrays' slot capacity
std::uint32_t popcorn_gpu_pack(const ContactFx& c, float now, float w, int level, std::vector<b3gfx::Vertex>& verts, std::uint32_t first[4],
                               std::uint32_t count[4], std::uint32_t& slots_cap) {
    verts.clear();
    slots_cap = 0;
    std::uint32_t total = 0;
    for (int a = 0; a < 4; ++a) {
        first[a] = total;
        count[a] = 0;
        PopcornGpuArrayInfo info;
        if (!popcorn_gpu_array_info(a, c, info)) continue;
        slots_cap += std::uint32_t(c.popcorn[a]->rec.size() / 0x90 * 4);
        count[a] = std::uint32_t(pack_popcorn_gpu_array(a, c, popcorn_gpu_lo(now, info.lifetime), now + w, level, verts, nullptr));
        total += count[a];
    }
    return total;
}
}  // namespace

bool Effects::pg_same(const FrameEffects& fx) const {
    const float now = fx.now;
    bool same = pg_.packed && pg_.level == popcorn && now >= pg_.now_lo && now <= pg_.now_hi;
    for (int a = 0; a < 4 && same; ++a) same = pg_.key[a] == fx.contact.popcorn[a];
    return same;
}

// effects.h PopcornGpuKick: the pack draw_popcorn_gpu would make for this frame, started on the popcorn helper
void Effects::popcorn_gpu_kick(const FrameEffects& fx) {
    const ContactFx& c = fx.contact;
    if (pgk_.on || !fx.valid || !fx.effects_on || !particles || !popcorn || !c.popcorn_valid || !c.scrapes_valid || !c.scrape_gate) return;
    if (pg_same(fx)) return;   // (the packed tick serves this frame: nothing to pack)
    if (!popcorn_helper_) popcorn_helper_ = std::make_unique<SideWorker>("popcorn", "B3NATIVE_POPCORN_CORE", "23", "B3NATIVE_POPCORN_PRIO", 0);
    if (!popcorn_helper_->ok()) return;
    pgk_.fx = &fx;
    pgk_.now = fx.now;
    pgk_.w = popcorn_gpu_window(fx.tick_dt);
    pgk_.level = popcorn;
    for (int a = 0; a < 4; ++a) pgk_.key[a] = c.popcorn[a];
    pgk_.ns = 0;
    pgk_.on = true;
    ++pgk_.kicks;
    popcorn_helper_->kick(&Effects::popcorn_gpu_kick_job, this);
}

void Effects::popcorn_gpu_kick_job(void* self) {
    PopcornGpuKick& k = static_cast<Effects*>(self)->pgk_;
    const std::uint64_t t0 = b3perf::now_ns();
    k.total = popcorn_gpu_pack(k.fx->contact, k.now, k.w, k.level, k.verts, k.first, k.count, k.slots_cap);
    k.ns = b3perf::now_ns() - t0;
}

bool Effects::popcorn_gpu_kick_join(const FrameEffects& fx, float w, std::uint32_t& total) {
    const ContactFx& c = fx.contact;
    bool match = pgk_.fx == &fx && pgk_.now == fx.now && pgk_.w == w && pgk_.level == popcorn;
    for (int a = 0; a < 4 && match; ++a) match = pgk_.key[a] == c.popcorn[a];
    if (!match) {   // (another frame's inputs: dropped, packed here as today)
        popcorn_gpu_kick_settle();
        ++pgk_.missed;
        return false;
    }
    if (popcorn_helper_->take_back()) {   // not begun: packed here as today
        pgk_.on = false;
        ++pgk_.taken;
        return false;
    }
    const std::uint64_t ns = popcorn_helper_->wait();
    pgk_.on = false;
    ++pgk_.used;
    pgk_.wait_ns += ns;
    pgk_.job_ns += pgk_.ns;
    if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpPopWait, ns);
    std::swap(pg_.verts, pgk_.verts);
    for (int a = 0; a < 4; ++a) {
        pg_.first[a] = pgk_.first[a];
        pg_.count[a] = pgk_.count[a];
    }
    pg_.slots_cap = pgk_.slots_cap;
    total = pgk_.total;
    if (popcorn_gpu_kick_env() == 2) {   // the check: packed again here, compared
        std::uint32_t f2[4], n2[4], cap2 = 0;
        const std::uint32_t t2 = popcorn_gpu_pack(c, fx.now, w, popcorn, pgk_.chk, f2, n2, cap2);
        const bool same = t2 == total && cap2 == pg_.slots_cap && std::memcmp(f2, pg_.first, sizeof f2) == 0 &&
                          std::memcmp(n2, pg_.count, sizeof n2) == 0 && pgk_.chk.size() == pg_.verts.size() &&
                          (pg_.verts.empty() || std::memcmp(pgk_.chk.data(), pg_.verts.data(), pg_.verts.size() * sizeof(b3gfx::Vertex)) == 0);
        ++pgk_.checked;
        if (!same) {
            ++pgk_.bad;
            std::printf("[b3live] POPCORN-GPU kick check: a pack differs (%u / %u sprites; %llu of %llu)\n", total, t2,
                        (unsigned long long)pgk_.bad, (unsigned long long)pgk_.checked);
        }
    }
    return true;
}

void Effects::popcorn_gpu_kick_settle() {
    if (!pgk_.on) return;
    if (!popcorn_helper_->take_back()) popcorn_helper_->wait();
    pgk_.on = false;
    ++pgk_.dropped;
}

void Effects::draw_popcorn_gpu(b3gfx::Device& dev, const FrameEffects& fx, const Camera& game, const Camera& view,
                               std::vector<b3gfx::DrawItem>& out, EffectStats* stats) {
    B3PERF_SCOPE(kFxPopcorn);
    const ContactFx& c = fx.contact;
    const float now = fx.now;
    const bool same = pg_same(fx);
    if (same) popcorn_gpu_kick_settle();   // CRASH60-D C (none is started for a frame the pack serves: nothing then)
    if (!same) {   // a new tick (or the window left): the slots packed and uploaded once
        std::uint64_t t0 = b3perf::now_ns();
        std::uint64_t c0 = pack_thread_cpu_ns();   // the pack's CPU beside its wall time
        const float w = popcorn_gpu_window(fx.tick_dt);
        std::uint32_t total = 0;
        bool kicked = false;
        if (pgk_.on) {   // the helper's pack (its wait in kLpPopWait), else packed here as today
            kicked = popcorn_gpu_kick_join(fx, w, total);
            t0 = b3perf::now_ns();
            c0 = pack_thread_cpu_ns();
        }
        if (!kicked) total = popcorn_gpu_pack(c, now, w, popcorn, pg_.verts, pg_.first, pg_.count, pg_.slots_cap);
        for (int a = 0; a < 4; ++a) pg_.key[a] = c.popcorn[a];
        pg_.level = popcorn;
        pg_.now_lo = now;
        pg_.now_hi = now + w;
        pg_.packed = true;
        if (total > 0) {
            if (total > pg_.ib_sprites) {   // the quad pattern 0 1 2 2 1 3 (+4 a sprite), grown only
                std::size_t n = std::max<std::size_t>(1024, pg_.ib_sprites * 2);
                while (n < total) n *= 2;
                if (firstuse_log_on())   // a grow in a race (B3NATIVE_EFFECTS_PRESIZE_POP's size)
                    std::printf("[b3live] FIRST-USE: popcorn GPU buffers grow to %zu sprites (%zu asked)\n", n, std::size_t(total));
                std::vector<std::uint32_t> idx(6 * n);
                for (std::size_t k = 0; k < n; ++k) {
                    const std::uint32_t b = std::uint32_t(4 * k);
                    std::uint32_t* t = idx.data() + 6 * k;
                    t[0] = b; t[1] = b + 1; t[2] = b + 2; t[3] = b + 2; t[4] = b + 1; t[5] = b + 3;
                }
                dev.update_index_buffer(pg_.ib, idx.data(), idx.size());
                pg_.ib_sprites = n;
            }
            dev.update_vertex_buffer(pg_.vb, pg_.verts.data(), pg_.verts.size());
        }
        ++pg_.packs;
        pg_.pack_sprites += total;
        pg_.pack_bytes += std::uint64_t(pg_.verts.size()) * sizeof(b3gfx::Vertex);
        pg_.pack_ns += b3perf::now_ns() - t0;
        if (const std::uint64_t c1 = pack_thread_cpu_ns(); c1 >= c0) pg_.pack_cpu_ns += c1 - c0;
        if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpPopBack, b3perf::now_ns() - t0);   // (the pack, in the popcorn's bin)
    }
    ++pg_.frames;
    int listed = 0;
    for (int a = 0; a < 4; ++a) {
        if (!pg_.count[a]) continue;
        PopcornGpuArrayInfo info;
        float u[32];
        if (!popcorn_gpu_array_info(a, c, info) || !popcorn_gpu_uniforms(a, c, game, fx.trail_cam, now, view, popcorn, fx.tick_dt, u)) continue;
        const b3gfx::TextureId tex = texture_memo(dev, popcorn_tex_[a], info.texture, std::strlen(info.texture));
        b3gfx::DrawItem d = popcorn_item(tex, info.alpha, info.texture);
        d.shading = b3gfx::Shading::kPopcornGpu;
        d.vertices = pg_.vb;
        d.indices = pg_.ib;
        d.first_index = 6 * pg_.first[a];
        d.index_count = 6 * pg_.count[a];
        std::memcpy(&d.car_mut().zone[0][0], u, sizeof u);   // (zone[0], zone[1]: popcorn_v.cg's uniforms)
        out.push_back(d);
        listed += int(pg_.count[a]);
        ++pg_.draws;
    }
    if (listed) b3live::fx_vb_note(b3live::kFxVbPopcorn, pg_.vb);   // class 14
    if (stats) stats->popcorn = listed;   // (the packed slots: the GPU drops the dead / clipped ones)
    if (pg_.frames % 600 == 0) popcorn_gpu_log(false);
}

// B3NATIVE_POPCORN_GPU=2: the CPU build of each array (build_popcorn_fast_array, its slots from the scratch) against
// the packed slots run through popcorn_v.cg's mirror, sprite for sprite
void Effects::popcorn_gpu_check(const FrameEffects& fx, const Camera& game, const Camera& view) {
    const ContactFx& c = fx.contact;
    const float now = fx.now;
    const float w = popcorn_gpu_window(fx.tick_dt);
    const float hw_px = view.half_w > 0 ? 480.0f / view.half_w : 0.0f, hh_px = view.half_h > 0 ? 272.0f / view.half_h : 0.0f;
    std::vector<b3gfx::Vertex> rv, pv;
    std::vector<std::uint32_t> ri, pslots;
    std::vector<PopcornDraw> rd;
    for (int a = 0; a < 4; ++a) {
        PopcornGpuArrayInfo info;
        float u[32];
        if (!popcorn_gpu_array_info(a, c, info) || !popcorn_gpu_uniforms(a, c, game, fx.trail_cam, now, view, popcorn, fx.tick_dt, u)) continue;
        rv.clear();
        ri.clear();
        rd.clear();
        const int n = build_popcorn_fast_array(a, c, game, fx.trail_cam, now, view, rv, ri, rd, popcorn, fx.tick_dt, pg_.chk_scratch, popcorn_hw_on());
        std::map<std::uint32_t, int> cpu;   // slot -> sprite
        for (int k = 0; k < n && std::size_t(k) < pg_.chk_scratch.keep.size(); ++k)
            cpu[pg_.chk_scratch.live[pg_.chk_scratch.keep[std::size_t(k)]].slot] = k;
        pv.clear();
        pslots.clear();
        const int m = pack_popcorn_gpu_array(a, c, popcorn_gpu_lo(now, info.lifetime), now + w, popcorn, pv, &pslots);
        std::size_t matched = 0;
        for (int s = 0; s < m; ++s) {
            PopcornGpuVertex g[4];
            for (int v = 0; v < 4; ++v) popcorn_gpu_eval(u, pv[std::size_t(4 * s + v)], g[v]);
            const auto it = cpu.find(pslots[std::size_t(s)]);
            if (g[0].live != (it != cpu.end())) {   // a set difference: near a test's edge?
                const b3gfx::Vertex& q = pv[std::size_t(4 * s)];
                float vw;
                std::memcpy(&vw, &q.rgba, 4);
                const float ts = q.uv[0], aa = ts - u[0], dd = ts - u[1];
                float p[4] = {q.pos[0] - q.normal[0] * aa, q.pos[1] - q.normal[1] * aa + u[2] * aa * aa, q.pos[2] - q.normal[2] * aa,
                              q.uv[1] - vw * aa + u[2] * aa * aa};
                p[1] = std::max(p[1], p[3]);
                const float depth = (p[0] - u[16]) * u[20] + (p[1] - u[17]) * u[21] + (p[2] - u[18]) * u[22];
                const float sc = std::max(1.0f, std::fabs(ts));
                const bool edge = std::fabs(aa) <= 1e-4f * sc || std::fabs(dd) <= 1e-4f * sc || std::fabs(depth - u[19]) <= 1e-4f * std::max(1.0f, depth) ||
                                  std::fabs(depth - u[23]) <= 1e-4f * std::max(1.0f, u[23]);
                ++pg_.set_diff;
                pg_.set_edge += edge;
                continue;
            }
            if (it == cpu.end()) continue;
            ++matched;
            const b3gfx::Vertex* r = rv.data() + 4 * std::size_t(it->second);
            float dv[3] = {g[0].pos[0] - u[16], g[0].pos[1] - u[17], g[0].pos[2] - u[18]};
            const float depth = std::max(1e-3f, dv[0] * u[20] + dv[1] * u[21] + dv[2] * u[22]);
            for (int v = 0; v < 4; ++v) {
                const float e[3] = {r[v].pos[0] - g[v].pos[0], r[v].pos[1] - g[v].pos[1], r[v].pos[2] - g[v].pos[2]};
                const double ex = std::fabs(double(e[0] * u[24] + e[1] * u[25] + e[2] * u[26])) / depth * hw_px;
                const double ey = std::fabs(double(e[0] * u[28] + e[1] * u[29] + e[2] * u[30])) / depth * hh_px;
                pg_.err_max = std::max(pg_.err_max, std::max(ex, ey));
            }
            int cd = 0;
            for (int ch = 0; ch < 4; ++ch) cd = std::max(cd, std::abs(int((r[0].rgba >> (8 * ch)) & 0xFF) - int((g[0].rgba >> (8 * ch)) & 0xFF)));
            pg_.col_diff += cd > 0;
            pg_.col_max = std::max(pg_.col_max, cd);
            pg_.st_diff += r[0].uv[0] != g[0].uv[0] || r[0].uv[1] != g[0].uv[1];
        }
        for (const auto& e : cpu)
            if (!std::binary_search(pslots.begin(), pslots.end(), e.first)) ++pg_.set_diff;   // (pslots ascend: the pack's slot order)
        pg_.chk_sprites += std::uint64_t(n);
    }
    ++pg_.checks;
    if (pg_.checks % 20 == 0) popcorn_gpu_log(false);
}

void Effects::popcorn_gpu_log(bool at_exit) const {
    const int env = popcorn_gpu_env();
    if (env <= 0) return;
    if (env == 2) {
        if (!pg_.checks) return;
        const bool pass = pg_.set_diff == pg_.set_edge && pg_.err_max < 0.25 && pg_.col_max <= 1;
        std::printf("[b3live] POPCORN-GPU check (B3NATIVE_POPCORN_GPU 2)%s: %llu checks (%llu CPU sprites): set differences %llu (%llu within 1e-4 of "
                    "a test's edge), max corner error %.4f px, sprites with a colour byte differing %llu (max %d), ST parity differing %llu: %s\n",
                    at_exit ? " at exit" : "", (unsigned long long)pg_.checks, (unsigned long long)pg_.chk_sprites, (unsigned long long)pg_.set_diff,
                    (unsigned long long)pg_.set_edge, pg_.err_max, (unsigned long long)pg_.col_diff, pg_.col_max, (unsigned long long)pg_.st_diff,
                    pass ? "PASS" : "FAIL");
    } else {
        if (!pg_.frames && !pg_.dev_off) return;
        const double packs = pg_.packs ? double(pg_.packs) : 1.0;
        std::printf("[b3live] POPCORN-GPU (B3NATIVE_POPCORN_GPU 1)%s: %llu ticks packed (%.1f KB a pack, %.0f slots of capacity %u), %llu frames "
                    "drawn from them (%llu items), %.3f ms a pack, %.3f ms CPU a pack; %llu frames with the device off (CPU build)\n",
                    at_exit ? " at exit" : "", (unsigned long long)pg_.packs, double(pg_.pack_bytes) / packs / 1024.0, double(pg_.pack_sprites) / packs,
                    pg_.slots_cap, (unsigned long long)pg_.frames, (unsigned long long)pg_.draws, double(pg_.pack_ns) / packs / 1e6,
                    double(pg_.pack_cpu_ns) / packs / 1e6, (unsigned long long)pg_.dev_off);
        if (const int k = popcorn_gpu_kick_env(); k > 0) {
            const double u = pgk_.used ? double(pgk_.used) : 1.0;
            std::printf("[b3live] POPCORN-GPU kick (B3NATIVE_POPCORN_GPU_KICK %d)%s: %llu packs started on the helper: %llu joined (helper %.3f ms a "
                        "pack, the render thread waited %.3f ms a join), %llu taken back (packed here), %llu not matched, %llu dropped\n", k,
                        at_exit ? " at exit" : "", (unsigned long long)pgk_.kicks, (unsigned long long)pgk_.used, double(pgk_.job_ns) / u / 1e6,
                        double(pgk_.wait_ns) / u / 1e6, (unsigned long long)pgk_.taken, (unsigned long long)pgk_.missed, (unsigned long long)pgk_.dropped);
            if (k == 2)
                std::printf("[b3live] POPCORN-GPU kick check: %llu compared, %llu differ\n", (unsigned long long)pgk_.checked,
                            (unsigned long long)pgk_.bad);
        }
    }
    std::fflush(stdout);
}

// ---- CRASH60 WP-B FX-STALE / WP-D item B (effects.h) ----
bool Effects::fx_stale_allowed(int run) const {
    if (!fx_due_stale_env() || !b3live::audio_scene::crash().load(std::memory_order_relaxed)) return false;
    return run < fx_due_stale_max();
}

void Effects::fx_stale_log(bool at_exit) const {
    if (!fx_due_stale_env() || !fxs_.frames) return;
    std::printf("[b3live] FX-STALE (B3NATIVE_FX_DUE_STALE 1, MAX %d)%s over %llu frames: particles: %llu drawn one tick old, %llu last build again, "
                "%llu built here; sparks: %llu one tick old, %llu last again, %llu built here; popcorn: %llu last again, %llu built here\n",
                fx_due_stale_max(), at_exit ? " at exit" : "", (unsigned long long)fxs_.frames, (unsigned long long)fxs_.part_old,
                (unsigned long long)fxs_.part_last, (unsigned long long)fxs_.part_here, (unsigned long long)fxs_.spark_old,
                (unsigned long long)fxs_.spark_last, (unsigned long long)fxs_.spark_here, (unsigned long long)fxs_.pop_last,
                (unsigned long long)fxs_.pop_here);
    std::fflush(stdout);
}

void Effects::fx_prio_crash() {
    if (fx_due_stale_env()) {   // (FX-STALE's frame count and its 600-frame line ride here: draw_popcorn runs every race frame)
        ++fxs_.frames;
        if (fxs_.frames % 600 == 0) fx_stale_log(false);
    }
    if (!SideWorker::prio_crash_step()) return;
    const bool cr = b3live::audio_scene::crash().load(std::memory_order_relaxed);
    SideWorker* const ws[3] = {popcorn_helper_.get(), spark_helper_.get(), due_helper_.get()};
    for (SideWorker* w : ws)
        if (w && w->crash_prio(cr))
            std::printf("[b3live] CRASH60 FX_PRIO_CRASH (B3NATIVE_FX_PRIO_CRASH %d): %s helper at priority %d (%s; %llu changes)\n",
                        SideWorker::prio_crash_step(), w->label(), w->prio_now(), cr ? "crashed" : "crash over",
                        (unsigned long long)w->prio_changes());
}

namespace {
bool particle_flat_job_on() {
    static const bool v = [] { const char* e = std::getenv("B3_PARTICLE_FLAT_JOB"); return !(e && *e == '0'); }();
    return v;
}
bool particle_flat_check_on() {
    static const bool v = [] { const char* e = std::getenv("B3_PARTICLE_FLAT_CHECK"); return e && *e == '1'; }();
    return v;
}
// B3NATIVE_SIXTY_PARTICLES60_WAIT (default 1): a frame whose build is not done waits for it; 0 draws the last taken in
bool p60_wait_on() {
    static const bool v = [] { const char* e = std::getenv("B3NATIVE_SIXTY_PARTICLES60_WAIT"); return e && *e && *e != '0'; }();   // default off
    return v;
}
// an in-between build against the tick's build of the same arrays (how many vertices moved, how far, when the same
// particles are alive in both)
int p60_check_every() {
    static const int n = [] { const char* e = std::getenv("B3_PARTICLES60_CHECK"); return e ? std::atoi(e) : 0; }();
    return n;
}
struct P60Check {
    std::atomic<unsigned long long> n{0}, tick{0}, bad{0}, half{0}, half_same{0}, verts{0}, moved{0};
    std::atomic<long long> max_mm{0}, sum_mm{0};
};
P60Check& p60_check() {
    static P60Check c;
    return c;
}
ContactFx particle_contact(const ParticleTickIn& in) {   // the particle fields only (what build_particles reads)
    ContactFx c;
    c.particles_valid = true;
    c.particle_skip = in.skip;
    c.particle_prog = in.prog;
    c.particle_cam = in.cam;
    for (int a = 0; a < 24; ++a) c.particles[a] = in.arrays[a];
    return c;
}
std::uint32_t p60_fbits(float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return u; }
float p60_bitsf(std::uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }
long long p60_us_since(b3live::FastClock::time_point t0) {
    return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(b3live::FastClock::now() - t0).count());
}
}  // namespace

Effects::ParticleKey Effects::particle_key_of(const ParticleTickIn& in, int smoke_lv, int debris_lv, float dt) {
    ParticleKey k;
    for (int a = 0; a < 24; ++a) k.arrays[a] = in.arrays[a];
    k.cam = in.cam;
    k.crash = in.crash;
    k.skip = in.skip;
    k.smoke = smoke_lv;
    k.debris = debris_lv;
    k.dt = dt != 0.0f ? p60_fbits(dt) : 0u;
    k.valid = true;
    return k;
}

bool Effects::particle_key_same(const ParticleKey& k, const ParticleKey& want, bool with_dt) {
    if (!k.valid || k.cam != want.cam || k.crash != want.crash || k.skip != want.skip || k.smoke != want.smoke || k.debris != want.debris) return false;
    if (with_dt && k.dt != want.dt) return false;
    for (int a = 0; a < 24; ++a) if (k.arrays[a] != want.arrays[a]) return false;
    return true;
}

// The particle build (the game's program on the tick's arrays, then r9C's flatten); `time_add` : seconds added to the
// arrays' update time (0: the tick's own build)
Effects::ParticleBuild Effects::particle_build(const ContactFx& cc, bool cr, int sl, int dl, b3asset::ParticleVu* vu,
                                               std::vector<b3gfx::Vertex>&& spare, float time_add) {
    ParticleBuild b;
    b.flat = std::move(spare);
    // RACE-60 crash windows (c) (sparks.h): B3VITA_FX_FILL / B3VITA_FX_TRIM (both off: no ParticleTrimIn)
    ParticleTrimIn ti;
    std::vector<b3gfx::Vertex> fx_ref;
    const bool fx_any = b3live::fx_fill_on() || b3live::fx_trim_on() || b3live::fx_smoke_cap() > 0.0f;
    if (fx_any) {
        ti.cap = b3live::fx_smoke_cap();   // RACE-60 r2 B3VITA_FX_SMOKE_CAP
        ti.fill = b3live::fx_fill_on();
        ti.trim = b3live::fx_trim_on() && !b3live::g_fx_trim_dead.load(std::memory_order_relaxed);
        if (const int every = b3live::fx_trim_verify_every(); ti.trim && every > 0 && particle_flat_job_on() && !particle_flat_check_on()) {
            static std::atomic<unsigned long long> seen{0}, due{0};
            const unsigned long long n = seen.fetch_add(1, std::memory_order_relaxed);
            const bool first = due.load(std::memory_order_relaxed) == 0;
            if ((first && (cr || n >= 600)) || (!first && n % static_cast<unsigned long long>(every) == 0)) {
                due.fetch_add(1, std::memory_order_relaxed);
                ti.ref = &fx_ref;
            }
        }
    }
    const ParticleTrimIn* tip = fx_any ? &ti : nullptr;
    const auto t0 = b3live::FastClock::now();
    b.ok = (time_add != 0.0f || tip) ? build_particles(cc, cr, sl, dl, *vu, b.verts, b.idx, b.draws, &b.stats, time_add, tip)
                                     : build_particles(cc, cr, sl, dl, *vu, b.verts, b.idx, b.draws, &b.stats);
    long long us = p60_us_since(t0);
    if (const int every = p60_check_every(); every > 0 && b.ok) {
        P60Check& k = p60_check();
        if (k.n.fetch_add(1) % static_cast<unsigned long long>(every) == 0) {
            std::vector<b3gfx::Vertex> v2;
            std::vector<std::uint32_t> i2;
            std::vector<ParticleDraw> d2;
            ParticleBuildStats s2;
            ParticleTrimIn ti2 = ti;   // trimmed alike (a verify build: left-out sprites kept alike)
            std::vector<b3gfx::Vertex> ref2;
            if (ti.ref) ti2.ref = &ref2;
            const bool ok2 = tip ? build_particles(cc, cr, sl, dl, *vu, v2, i2, d2, &s2, 0.0f, &ti2)
                                 : build_particles(cc, cr, sl, dl, *vu, v2, i2, d2, &s2);
            if (time_add == 0.0f) {
                bool same = ok2 && v2.size() == b.verts.size() && i2.size() == b.idx.size() && d2.size() == b.draws.size() &&
                            (v2.empty() || std::memcmp(v2.data(), b.verts.data(), v2.size() * sizeof v2[0]) == 0) &&
                            (i2.empty() || std::memcmp(i2.data(), b.idx.data(), i2.size() * sizeof i2[0]) == 0);
                for (std::size_t i = 0; same && i < d2.size(); ++i)
                    same = d2[i].array == b.draws[i].array && d2[i].bank == b.draws[i].bank && d2[i].texture == b.draws[i].texture &&
                           d2[i].alpha == b.draws[i].alpha && d2[i].test == b.draws[i].test && d2[i].first == b.draws[i].first &&
                           d2[i].count == b.draws[i].count;
                ++k.tick;
                if (!same) {
                    ++k.bad;
                    std::fprintf(stderr, "[b3live] WP-V particles60 check: a tick build differs (%zu / %zu vertices, %zu / %zu indices)\n",
                                 b.verts.size(), v2.size(), b.idx.size(), i2.size());
                }
            } else {
                ++k.half;
                if (ok2 && v2.size() == b.verts.size()) {   // the same particles drawn in both: the vertices one for one
                    ++k.half_same;
                    long long mx = 0, sum = 0;
                    unsigned long long moved = 0;
                    for (std::size_t i = 0; i < v2.size(); ++i) {
                        const float dx = b.verts[i].pos[0] - v2[i].pos[0], dy = b.verts[i].pos[1] - v2[i].pos[1], dz = b.verts[i].pos[2] - v2[i].pos[2];
                        const long long mm = static_cast<long long>(std::sqrt(dx * dx + dy * dy + dz * dz) * 1000.0f);
                        if (mm > 0) ++moved;
                        sum += mm;
                        if (mm > mx) mx = mm;
                    }
                    k.verts += v2.size();
                    k.moved += moved;
                    k.sum_mm += sum;
                    long long cur = k.max_mm.load();
                    while (mx > cur && !k.max_mm.compare_exchange_weak(cur, mx)) {
                    }
                }
            }
        }
    }
    const auto t1 = b3live::FastClock::now();
    if (b.ok && ti.ref && fx_ref.size() == b.verts.size()) {   // the verify build (flat job, no flat check)
        b.flat.clear();
        b.flat.reserve(2 * b.idx.size());
        for (ParticleDraw& d : b.draws) {   // each draw's triangles trimmed, then the same untrimmed
            const std::uint32_t nf = std::uint32_t(b.flat.size());
            for (std::uint32_t i = d.first; i < d.first + d.count; ++i) b.flat.push_back(b.verts[b.idx[i]]);
            for (std::uint32_t i = d.first; i < d.first + d.count; ++i) b.flat.push_back(fx_ref[b.idx[i]]);
            d.first = nf;
        }
        b.flat_done = true;
        b.verify = true;
        // (c2 review) the backend's "D trimmed draws" counts every particle draw of the verify build, cut or not (1706:
        // checks with nothing cut)
        const ParticleFill& vf = b.stats.fill;
        std::printf("[b3live] FX-TRIM verify build (%s): sprites cut %u, left out %u; strip quads cut %u, left out %u\n",
                    cr ? "crash" : "driving", unsigned(vf.trimmed), unsigned(vf.dropped), unsigned(vf.qtrimmed), unsigned(vf.qdropped));
        std::vector<b3gfx::Vertex>().swap(b.verts);
        std::vector<std::uint32_t>().swap(b.idx);
    } else if (b.ok && particle_flat_job_on()) {   // the same expansion apply does
        b.flat.resize(b.idx.size());
        b3gfx::Vertex* o = b.flat.data();
        for (std::uint32_t i : b.idx) *o++ = b.verts[i];
        b.flat_done = true;
        if (!particle_flat_check_on()) {
            std::vector<b3gfx::Vertex>().swap(b.verts);   // (freed here, not on the render thread)
            std::vector<std::uint32_t>().swap(b.idx);
        }
    }
    b.us = us + p60_us_since(t1);   // the program and the flatten (not the check's second build)
    return b;
}

// a build for `in` at `dt` started on the fx worker unless it is taken in or started already; false: none (no worker,
// too many started)
bool Effects::particles60_ensure(const ParticleTickIn& in, float dt, int smoke_lv, int debris_lv, bool prefetch) {
    const ParticleKey k = particle_key_of(in, smoke_lv, debris_lv, dt);
    if (particle_key_same(particle_key_, k)) return true;
    for (const P60Job& j : p60_jobs_)
        if (!j.stale && particle_key_same(j.key, k)) return true;
    if (p60_jobs_.size() >= 6) return false;
    FxWorker* w = fx_worker();
    if (!w) return false;
    b3asset::ParticleVu* vu = &particle_vu_;
    auto cancel = std::make_shared<std::atomic<bool>>(false);   // set when the build goes stale before it starts
    auto job = [cc = particle_contact(in), crash = in.crash, smoke_lv, debris_lv, vu, spare = std::move(particle_spare_), dt, cancel]() mutable {
        if (cancel->load(std::memory_order_acquire)) {
            ParticleBuild b;
            b.flat = std::move(spare);
            b.cancelled = true;
            return b;
        }
        return particle_build(cc, crash, smoke_lv, debris_lv, vu, std::move(spare), dt);
    };   // the tick's objects are shared_ptrs: copied, kept alive
    P60Job j;
    j.key = k;
    j.cancel = cancel;
    j.fut = w->submit(std::move(job));
    p60_jobs_.push_back(std::move(j));
    ++p60_.builds;
    if (dt != 0.0f) ++p60_.builds_half;
    if (prefetch) ++p60_.prefetched;
    return true;
}

// the live window's frame (async_sparks): its build taken in (waited for when not done), the builds of the frames to
// come started on the fx worker
void Effects::particles60_draw(b3gfx::Device& dev, const FrameEffects& fx, const ParticleKey& want, const ParticleTickIn& cur, int smoke_lv,
                               int debris_lv, const std::function<void(ParticleBuild&)>& apply) {
    (void)dev;
    ++p60_frame_;
    ++p60_.frames;
    if (particle_between) {
        ++p60_.between;
        p60_between_at_ = p60_frame_;
    } else ++p60_.tick;
    // in-between frames drawn lately (not reprojected): their builds are made ahead
    const bool half_on = p60_between_at_ != 0 && p60_frame_ - p60_between_at_ <= 16;
    const ParticleTickIn& nx = fx.particle_next;
    const bool next_ok = nx.valid && nx.prog == particle_prog_;
    ParticleKey next_k;
    if (next_ok) next_k = particle_key_of(nx, smoke_lv, debris_lv, 0.0f);
    // builds of another tick than this frame's and the next one's are not drawn: dropped once done
    for (P60Job& j : p60_jobs_)
        if (!particle_key_same(j.key, want, false) && !(next_ok && particle_key_same(j.key, next_k, false))) {
            j.stale = true;
            if (p60_shown_only && j.cancel) j.cancel->store(true, std::memory_order_release);   // not run if not started
        }
    auto taken = [&](const ParticleBuild& b) {
        p60_.build_us += b.us;
        if (b.us > p60_.build_us_max) p60_.build_us_max = b.us;
    };
    if (!particle_key_same(particle_key_, want)) {
        auto find = [&]() -> std::size_t {
            for (std::size_t i = 0; i < p60_jobs_.size(); ++i)
                if (!p60_jobs_[i].stale && particle_key_same(p60_jobs_[i].key, want)) return i;
            return p60_jobs_.size();
        };
        std::size_t ji = find();
        if (ji == p60_jobs_.size()) {   // not started ahead (the first frames, a tick the frame before did not know)
            particles60_ensure(cur, want.dt ? p60_bitsf(want.dt) : 0.0f, smoke_lv, debris_lv, false);
            ++p60_.late;
            ji = find();
        }
        if (ji < p60_jobs_.size()) {
            P60Job& j = p60_jobs_[ji];
            const bool ready = j.fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
            if (!ready && !p60_wait_on()) ++p60_.stale;   // the last build taken in stays
            else {
                B3PERF_SCOPE(kFxApply);   // (the wait counts here too)
                if (!ready) {
                    const auto w0 = b3live::FastClock::now();
                    j.fut.wait();
                    const long long us = p60_us_since(w0);
                    ++p60_.waited;
                    p60_.wait_us += us;
                    if (us > p60_.wait_us_max) p60_.wait_us_max = us;
                }
                ParticleBuild b = j.fut.get();
                p60_jobs_.erase(p60_jobs_.begin() + std::ptrdiff_t(ji));
                taken(b);
                const auto a0 = b3live::FastClock::now();
                apply(b);
                p60_.apply_us += p60_us_since(a0);
                ++p60_.applied;
                particle_key_ = want;
            }
        } else ++p60_.stale;
    }
    for (std::size_t i = 0; i < p60_jobs_.size();) {   // finished dropped builds: their vectors kept for the next build
        P60Job& j = p60_jobs_[i];
        if (j.stale && j.fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            ParticleBuild b = j.fut.get();
            if (b.cancelled) ++p60_.cancelled;   // WP-C step 7 (no build time)
            else taken(b);
            if (b.flat.capacity() > particle_spare_.capacity()) particle_spare_ = std::move(b.flat);
            ++p60_.dropped;
            p60_jobs_.erase(p60_jobs_.begin() + std::ptrdiff_t(i));
        } else ++i;
    }
    // ahead, in the order their frames come: this tick's in-between build, the next tick's build and its in-between
    // build (paced: only the builds of the frames that will come; see p60_shown_only)
    const bool paced = p60_shown_only && (p60_plan == 1 || p60_plan == 2);
    if (half_on && !particle_between) {
        if (!paced || (p60_plan == 2 && fx.ticks_ahead < 2)) particles60_ensure(cur, 0.5f * cur.tick_dt, smoke_lv, debris_lv, true);
        else ++p60_.skipped_half;
    }
    if (next_ok) {
        particles60_ensure(nx, 0.0f, smoke_lv, debris_lv, true);
        if (half_on && !paced) particles60_ensure(nx, 0.5f * nx.tick_dt, smoke_lv, debris_lv, true);
    }
    particles60_log(false);
}

// the helper's job (or the caller's, taken back)
void Effects::due_run(void* p) {
    DueJob& j = *static_cast<DueJob*>(p);
    j.out = particle_build(j.cc, j.crash, j.smoke, j.debris, &j.self->particle_vu_, std::move(j.spare), 0.0f);
}

// this frame's own tick's particles by its deadline, the newest tick's build started on the helper. False: no helper
// (the caller takes the fx worker path)
bool Effects::particles_due_draw(const FrameEffects& fx, const ParticleKey& want, const ContactFx& c, bool crash, int smoke_lv, int debris_lv,
                                 const std::function<void(ParticleBuild&)>& apply) {
    if (!due_helper_) {
        due_helper_ = std::make_unique<SideWorker>("pfx", "B3NATIVE_PARTICLES_DUE_CORE", "23", "B3NATIVE_PARTICLES_DUE_PRIO", -2);
        due_ = std::make_unique<DueJob>();
        due_->self = this;
        std::fprintf(stderr, "[b3live] PLAY-2 particles due (B3NATIVE_PARTICLES_DUE 1): %s\n",
                     due_helper_->ok() ? "the particle build on its own helper, each frame's own tick's build joined by the frame" : "NO HELPER: the fx worker as before");
    }
    if (!due_helper_->ok()) return false;
    DueJob& j = *due_;
    j.self = this;
    play_fresh_frame(want);
    auto finish = [&](std::uint64_t kicked_ns) {
        apply(j.out);
        particle_key_ = want;
        ++fresh_.taken;
        fresh_.drawn = true;
        fresh_.drawn_seq = fresh_.seq;
        fresh_.drawn_ns = kicked_ns;
        fresh_.build_us += j.out.us;
        fresh_.build_us_max = std::max(fresh_.build_us_max, j.out.us);
        if (fresh_.wait_ms.size() < 600) fresh_.wait_ms.push_back(float(double(b3live::clock_ns() - kicked_ns) / 1e6));
    };
    if (!particle_key_same(particle_key_, want)) {
        if (j.on && particle_key_same(j.key, want)) {   // its build was started: joined
            const std::uint64_t t0 = b3live::clock_ns();
            std::uint64_t wns = 0;
            const bool helper = due_helper_->join(&wns);
            j.on = false;
            if (helper) {
                ++fresh_.due_helper;
                fresh_.due_wait_ns += wns;
                fresh_.due_wait_max = std::max(fresh_.due_wait_max, wns);
                if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpPartWait, wns);
            } else {
                ++fresh_.due_back;
                const std::uint64_t here = b3live::clock_ns() - t0;
                fresh_.due_here_ns += here;
                if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpPartHere, here);   // RACE-60 WP-1 (taken back)
            }
            finish(j.ns);
            fxs_.part_run = 0;   // CRASH60 WP-B
        } else if (fresh_.drawn && fx_stale_allowed(fxs_.part_run)) {   // B3NATIVE_FX_DUE_STALE: not built here
            ++fxs_.part_run;
            if (j.on && !due_helper_->take_back()) {   // another tick's job, started
                const std::uint64_t wns = due_helper_->wait();
                j.on = false;
                if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpPartWait, wns);
                apply(j.out);
                particle_key_ = j.key;
                ++fxs_.part_old;
            } else {   // not begun (dropped) or none: the last build drawn again
                if (j.on) {
                    j.on = false;
                    ++fresh_.due_stale;
                    if (j.spare.capacity() > particle_spare_.capacity()) particle_spare_ = std::move(j.spare);
                }
                ++fxs_.part_last;
            }
        } else {
            if (fx_due_stale_env() && b3live::audio_scene::crash().load(std::memory_order_relaxed)) ++fxs_.part_here;   // CRASH60 WP-B
            fxs_.part_run = 0;
            if (j.on) {   // another tick's build: not drawn (not run when not started)
                if (!due_helper_->take_back()) due_helper_->wait();
                j.on = false;
                ++fresh_.due_stale;
                if (j.out.flat.capacity() > particle_spare_.capacity()) particle_spare_ = std::move(j.out.flat);
            }
            const std::uint64_t t0 = b3live::clock_ns();   // nothing started for this tick: built here now
            j.cc = c;
            j.crash = crash;
            j.smoke = smoke_lv;
            j.debris = debris_lv;
            j.spare = std::move(particle_spare_);
            due_run(&j);
            ++fresh_.due_late;
            const std::uint64_t here = b3live::clock_ns() - t0;
            fresh_.due_here_ns += here;
            if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpPartHere, here);   // RACE-60 WP-1 (none started)
            finish(t0);
        }
    }
    // the newest tick's build started on the helper (it runs while this frame and the next are made)
    const ParticleTickIn& nx = fx.particle_next;
    if (!j.on && nx.valid && nx.prog == particle_prog_) {
        const ParticleKey nk = particle_key_of(nx, smoke_lv, debris_lv, 0.0f);
        if (!particle_key_same(nk, particle_key_)) {
            j.key = nk;
            j.cc = particle_contact(nx);
            j.crash = nx.crash;
            j.smoke = smoke_lv;
            j.debris = debris_lv;
            j.spare = std::move(particle_spare_);
            j.ns = b3live::clock_ns();
            j.on = true;
            ++fresh_.due_kicked;
            due_helper_->kick(&Effects::due_run, &j);
        }
    }
    if (fresh_.drawn) {   // what this frame draws
        const float behind = float(double(fresh_.seq) - double(fresh_.drawn_seq));
        if (fresh_.behind.size() < 600) fresh_.behind.push_back(behind);
        if (fresh_.age_ms.size() < 600) fresh_.age_ms.push_back(float(double(b3live::clock_ns() - fresh_.drawn_ns) / 1e6));
        if (behind >= 3.0f) ++fresh_.old3;
    }
    play_fresh_line();
    return true;
}

// ---- RACE-60 WP-2 (effects.h fx_early_kick) ----
namespace {
bool fx_early_kick_on() {
    static const bool on = [] {
        const char* e = std::getenv("B3NATIVE_FX_EARLY_KICK");
        const bool v = e && *e && *e != '0';
        if (v) {
            std::printf("[b3live] RACE-60 WP-2 B3NATIVE_FX_EARLY_KICK 1: the frame's own tick's particle and spark builds started on their "
                        "helpers at the top of the list when nothing was started for them\n");
            std::fflush(stdout);
        }
        return v;
    }();
    return on;
}
// effects.h fx_early_kick: B3NATIVE_FX_EARLY_RETAKE=1 (default 0)
bool fx_early_retake_on() {
    static const bool on = [] {
        const char* e = std::getenv("B3NATIVE_FX_EARLY_RETAKE");
        const bool v = e && *e && *e != '0';
        if (v) {
            std::printf("[b3live] RACE-LIMIT T0 item 3 B3NATIVE_FX_EARLY_RETAKE 1: a particle / spark job of another tick dropped at the top of "
                        "the list when its helper has not started it (or has finished it), and this tick's build started there%s\n",
                        fx_early_kick_on() ? "" : " (NO EFFECT: B3NATIVE_FX_EARLY_KICK is 0)");
            std::fflush(stdout);
        }
        return v;
    }();
    return on;
}
}  // namespace

void Effects::fx_early_kick(const FrameEffects& fx) {
    if (!fx_early_kick_on()) return;
    ++fek_.calls;
    const ContactFx& c = fx.contact;
    // the particles: draw_particles' gates, inputs and key on its PLAY-2 due path (no half step); its "nothing started
    // for this tick: built here now" case started on the helper instead (the same DueJob fields)
    static const bool part_off = [] { const char* e = std::getenv("B3_PARTICLES"); return e && !std::strcmp(e, "off"); }();
    static const bool part_full = [] { const char* e = std::getenv("B3_PARTICLES"); return e && !std::strcmp(e, "full"); }();
    if (async_sparks && particles_due && !particles60 && due_helper_ && due_helper_->ok() && due_ && !part_off && fx.valid && fx.effects_on &&
        particles && c.particles_valid && c.particle_prog && c.particle_cam && particle_prog_ == c.particle_prog && particle_vu_.loaded()) {
        const bool crash = c.scrapes_valid && c.scrape_gate;
        const int smoke_lv = particle_layer_level(sparks, part_full), debris_lv = particle_layer_level(popcorn, part_full);
        ParticleTickIn cur;
        cur.valid = true;
        cur.skip = c.particle_skip;
        cur.crash = crash;
        cur.tick_dt = fx.tick_dt;
        cur.prog = c.particle_prog;
        cur.cam = c.particle_cam;
        for (int a = 0; a < 24; ++a) cur.arrays[a] = c.particles[a];
        const ParticleKey want = particle_key_of(cur, smoke_lv, debris_lv, 0.0f);
        DueJob& j = *due_;
        // another tick's job (draw_particles would drop it below: not drawn, not run when not started) dropped now as
        // its stale path does when the helper has not started it or has finished it
        if (!particle_key_same(particle_key_, want) && j.on && fx_early_retake_on() && !particle_key_same(j.key, want)) {
            const bool back = due_helper_->take_back();
            if (back || due_helper_->finished()) {
                if (!back) due_helper_->wait();   // (done: at once)
                j.on = false;
                ++fresh_.due_stale;
                if (j.out.flat.capacity() > particle_spare_.capacity()) particle_spare_ = std::move(j.out.flat);
                ++(back ? fek_.part_back : fek_.part_done);
            } else {
                ++fek_.part_running;
            }
        }
        if (particle_key_same(particle_key_, want)) {
            ++fek_.part_drawn;
        } else if (j.on) {
            ++fek_.part_busy;
        } else {
            j.self = this;
            j.key = want;
            j.cc = c;
            j.crash = crash;
            j.smoke = smoke_lv;
            j.debris = debris_lv;
            j.spare = std::move(particle_spare_);
            j.ns = b3live::clock_ns();
            j.on = true;
            ++fek_.part_kicks;
            due_helper_->kick(&Effects::due_run, &j);
        }
    }
    // the sparks: draw_sparks' gates on the SPARKS-2 A2 path; sparks_due2_build's case (4) "nothing for this tick:
    // built here now" (into req[0]) started on the helper instead, so the draw finds it as case (2)
    static const bool sparks_off = [] { const char* e = std::getenv("B3NATIVE_SPARKS_OFF"); return e && *e == '1'; }();
    if (async_sparks && sparks_due && sparks_cut_on() && !sparks60 && !sparks_off && spark_helper_ && spark_helper_->ok() && spark_due_ &&
        fx.valid && fx.effects_on && particles && sparks && c.sparks_valid) {
        SparkDueJob& j = *spark_due_;
        // a job holding no request for this frame's key (sparks_due2_build's case (3) with sparks60 off: first 0; the
        // draw drops it, then builds here in (4)) dropped now when the helper has not started it or has finished it
        if (!spark_key_.same(c, fx.spark_cam914, sparks) && j.on && fx_early_retake_on()) {
            const int n = std::min(std::max(j.n, 1), 2);
            bool holds = false;
            for (int q = 0; q < n && !holds; ++q) holds = j.req[q].key.same(c, fx.spark_cam914, sparks);
            if (!holds) {
                const std::uint64_t s0 = b3live::clock_ns();
                const bool back = spark_helper_->take_back();
                if (back || spark_helper_->finished()) {
                    if (!back) spark_helper_->wait();   // (done: at once)
                    j.on = false;
                    const std::uint64_t sns = b3live::clock_ns() - s0;
                    ++sdl_.stale;
                    sdl_.stale_ns += sns;
                    s2a_.stale_max = std::max(s2a_.stale_max, sns);
                    for (SparkDueReq& q : j.req)
                        if (q.built) {   // (built for a tick not drawn: dropped, its arrays released)
                            ++s2a_.dropped;
                            q.built = false;
                            q.cc = ContactFx{};
                        }
                    ++(back ? fek_.spark_back : fek_.spark_done);
                } else {
                    ++fek_.spark_running;
                }
            }
        }
        if (spark_key_.same(c, fx.spark_cam914, sparks)) {
            ++fek_.spark_drawn;
        } else if (j.on) {
            ++fek_.spark_busy;
        } else if (j.req[0].built || j.req[1].built) {
            ++fek_.spark_held;
        } else {
            SparkDueReq& r = j.req[0];
            set_spark_key(r.key, c, fx.spark_cam914, sparks);
            r.cc = c;
            std::memcpy(r.cam, fx.spark_cam914, sizeof r.cam);
            r.level = sparks;
            j.n = 1;
            j.first = 0;
            j.done_n.store(0, std::memory_order_relaxed);
            j.on = true;
            ++fek_.spark_kicks;
            spark_helper_->kick(&Effects::spark_due_run, &j);
        }
    }
    if (fek_.calls % 1800 == 0) fx_early_log(false);
}

void Effects::fx_early_log(bool at_exit) const {
    if (!fek_.calls) return;
    std::printf("[b3live] RACE-60 WP-2 fx early kick (B3NATIVE_FX_EARLY_KICK 1)%s: %llu frames; particles: %llu started early, %llu already "
                "started, %llu drawn already; sparks: %llu started early, %llu already started, %llu with a build in hand, %llu drawn already\n",
                at_exit ? " at exit" : "", (unsigned long long)fek_.calls, (unsigned long long)fek_.part_kicks, (unsigned long long)fek_.part_busy,
                (unsigned long long)fek_.part_drawn, (unsigned long long)fek_.spark_kicks, (unsigned long long)fek_.spark_busy,
                (unsigned long long)fek_.spark_held, (unsigned long long)fek_.spark_drawn);
    if (fx_early_retake_on())
        std::printf("[b3live] RACE-LIMIT T0 item 3 fx early retake (B3NATIVE_FX_EARLY_RETAKE 1)%s: another tick's job dropped at the top of "
                    "the list: particles %llu taken back unstarted, %llu finished, %llu left running; sparks %llu taken back unstarted, %llu "
                    "finished, %llu left running\n",
                    at_exit ? " at exit" : "", (unsigned long long)fek_.part_back, (unsigned long long)fek_.part_done,
                    (unsigned long long)fek_.part_running, (unsigned long long)fek_.spark_back, (unsigned long long)fek_.spark_done,
                    (unsigned long long)fek_.spark_running);
    std::fflush(stdout);
}

// ---- SIXTY-OPT Batch 2 #1 (effects.h feed_kick) ----
bool Effects::feed_kick_on() {
    static const bool on = [] {
        const char* e = std::getenv("B3NATIVE_SPARKS_FEED_KICK");
        const bool v = e && *e && *e != '0';
        if (v) {
            std::printf("[b3live] SIXTY-OPT FEED_KICK (B3NATIVE_SPARKS_FEED_KICK 1, exact): the decoded next tick's spark and particle builds "
                        "started on their helpers before the frame goes to the pipe (the caught-up gap: no next tick in the timeline)\n");
            std::fflush(stdout);
        }
        return v;
    }();
    return on;
}

void Effects::feed_kick(const SparkTickIn& sn, const ParticleTickIn& pn) {
    if (!feed_kick_on()) return;
    ++sfk_.calls;
    // the sparks: draw_sparks' gates on the SPARKS-2 A2 path (one request a job), sparks_due2_build's "the newest
    // tick's build started on the helper" with this tick's inputs
    static const bool sparks_off = [] { const char* e = std::getenv("B3NATIVE_SPARKS_OFF"); return e && *e == '1'; }();
    if (!sn.valid) {
        ++sfk_.spark_none;
    } else if (async_sparks && sparks_due && sparks_cut_on() && !sparks60 && !sparks_off && spark_helper_ && spark_helper_->ok() && spark_due_ &&
               particles && sparks) {
        SparkDueJob& j = *spark_due_;
        ContactFx nc;
        nc.sparks_valid = true;
        std::memcpy(nc.spark_statics, sn.statics, sizeof nc.spark_statics);
        std::memcpy(nc.spark_d1e31a20, sn.d1e31a20, sizeof nc.spark_d1e31a20);
        nc.cam_index = sn.cam_index;
        nc.history_valid = sn.history_valid;
        nc.history = sn.history;
        for (int a = 0; a < 6; ++a) nc.sparks[a] = sn.sparks[a];
        bool have = spark_key_.same(nc, sn.cam914, sparks);   // drawn already
        for (int q = 0; q < 2 && !have; ++q) have = j.req[q].built && j.req[q].key.same(nc, sn.cam914, sparks);   // built already
        if (j.on) {
            ++sfk_.spark_busy;
        } else if (have) {
            ++sfk_.spark_have;
        } else {
            for (SparkDueReq& q : j.req)
                if (q.built) {   // built for a tick not drawn: dropped (its arrays released), as the A2 kick does
                    ++s2a_.dropped;
                    q.built = false;
                    q.cc = ContactFx{};
                }
            SparkDueReq& r = j.req[0];
            set_spark_key(r.key, nc, sn.cam914, sparks);
            r.cc = std::move(nc);
            std::memcpy(r.cam, sn.cam914, sizeof r.cam);
            r.level = sparks;
            j.n = 1;
            j.first = 0;
            j.done_n.store(0, std::memory_order_relaxed);
            j.on = true;
            ++sdl_.kicked;
            ++sfk_.spark_kicks;
            spark_helper_->kick(&Effects::spark_due_run, &j);
        }
    }
    // the particles: draw_particles' gates on its PLAY-2 due path, particles_due_draw's "the newest tick's build
    // started on the helper" with this tick's inputs
    static const bool part_off = [] { const char* e = std::getenv("B3_PARTICLES"); return e && !std::strcmp(e, "off"); }();
    static const bool part_full = [] { const char* e = std::getenv("B3_PARTICLES"); return e && !std::strcmp(e, "full"); }();
    if (!pn.valid) {
        ++sfk_.part_none;
    } else if (async_sparks && particles_due && !particles60 && due_helper_ && due_helper_->ok() && due_ && !part_off && particles &&
               pn.prog && pn.prog == particle_prog_ && particle_vu_.loaded()) {
        DueJob& j = *due_;
        const int smoke_lv = particle_layer_level(sparks, part_full), debris_lv = particle_layer_level(popcorn, part_full);
        const ParticleKey nk = particle_key_of(pn, smoke_lv, debris_lv, 0.0f);
        if (j.on) {
            ++sfk_.part_busy;
        } else if (particle_key_same(nk, particle_key_)) {
            ++sfk_.part_have;
        } else {
            j.self = this;
            j.key = nk;
            j.cc = particle_contact(pn);
            j.crash = pn.crash;
            j.smoke = smoke_lv;
            j.debris = debris_lv;
            j.spare = std::move(particle_spare_);
            j.ns = b3live::clock_ns();
            j.on = true;
            ++fresh_.due_kicked;
            ++sfk_.part_kicks;
            due_helper_->kick(&Effects::due_run, &j);
        }
    }
    if (sfk_.calls % 1800 == 0) feed_kick_log(false);
}

void Effects::feed_kick_log(bool at_exit) const {
    if (!sfk_.calls) return;
    std::printf("[b3live] SIXTY-OPT FEED_KICK (B3NATIVE_SPARKS_FEED_KICK 1)%s: %llu frames with a decoded tick not drained; sparks: %llu "
                "started, %llu with a job running, %llu built / drawn already, %llu without sparks; particles: %llu started, %llu with a job "
                "running, %llu drawn already, %llu without particles\n",
                at_exit ? " at exit" : "", (unsigned long long)sfk_.calls, (unsigned long long)sfk_.spark_kicks,
                (unsigned long long)sfk_.spark_busy, (unsigned long long)sfk_.spark_have, (unsigned long long)sfk_.spark_none,
                (unsigned long long)sfk_.part_kicks, (unsigned long long)sfk_.part_busy, (unsigned long long)sfk_.part_have,
                (unsigned long long)sfk_.part_none);
    std::fflush(stdout);
}

// ---- SIXTY-OPT Batch 2 #4 (effects.h crash_levels) ----
void Effects::crash_levels(bool crashed, std::uint64_t tick_vblank) {
    struct Cfg { bool on = false; int s = 3, p = 3, hold = 30; };
    static const Cfg cfg = [] {
        Cfg c;
        const char* e = std::getenv("B3NATIVE_FX_CRASH_LEVELS");
        if (!(e && *e)) return c;
        int s = -1, p = -1, h = 30;
        const int n = std::sscanf(e, "%d,%d,%d", &s, &p, &h);
        if (n >= 2) {
            c.on = true;
            c.s = std::clamp(s, 0, 3);
            c.p = std::clamp(p, 0, 3);
            c.hold = std::clamp(n >= 3 ? h : 30, 1, 600);
        }
        std::printf("[b3live] SIXTY-OPT FX_CRASH_LEVELS (B3NATIVE_FX_CRASH_LEVELS %s, owner option, NOT exact: the picture only): %s; sparks %d, "
                    "crash debris %d while the player's crash flag is up (never above the setting), back after %d ticks without it\n",
                    e, c.on ? "on" : "off (expected <sparks>,<debris>[,<hold ticks>])", c.s, c.p, c.hold);
        std::fflush(stdout);
        return c;
    }();
    // CRASH60-D D (effects.h CrashLevels; B3NATIVE_FX_CRASH_SKID 1: the skid marks off while lowered, 2: the scrapes
    // too)
    static const int skid = [] {
        const char* e = std::getenv("B3NATIVE_FX_CRASH_SKID");
        const int v = e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
        if (v) {
            std::printf("[b3live] CRASH60-D FX_CRASH_SKID %d (owner option, NOT exact: the picture only): the skid marks%s off while the crash "
                        "levels are lowered, back with them after the hold\n", v, v == 2 ? " and the scrapes" : "");
            std::fflush(stdout);
        }
        return v;
    }();
    if (!cfg.on && !skid) return;
    CrashLevels& L = fcl_;
    ++L.frames;
    // the settings changed meanwhile (a write without settings_written: B3NATIVE_FX_LEVELS-style): the new setting.
    // likewise a skid mark / scrape setting turned on while this lowering holds it off
    if (L.lowered && (sparks != L.set_s || popcorn != L.set_p || (L.skid_low && (trails || (skid == 2 && scrapes))))) {
        if (L.skid_low) {   // what this lowering still holds off goes back (what was written stands)
            if (!trails) trails = L.base_t;
            if (skid == 2 && !scrapes) scrapes = L.base_sc;
            L.skid_low = false;
        }
        L.lowered = false;
    }
    const bool new_tick = tick_vblank != L.last_vb;
    L.last_vb = tick_vblank;
    if (crashed) {
        L.hold = 0;
        if (!L.lowered) {
            L.base_s = sparks;
            L.base_p = popcorn;
            L.set_s = cfg.on ? std::min(sparks, cfg.s) : sparks;
            L.set_p = cfg.on ? std::min(popcorn, cfg.p) : popcorn;
            sparks = L.set_s;
            popcorn = L.set_p;
            L.skid_low = skid > 0;
            if (L.skid_low) {
                L.base_t = trails;
                L.base_sc = scrapes;
                trails = false;
                if (skid == 2) scrapes = false;
            }
            L.lowered = true;
            ++L.lowers;
        }
    } else if (L.lowered && new_tick && ++L.hold >= cfg.hold) {
        sparks = L.base_s;
        popcorn = L.base_p;
        if (L.skid_low) {
            trails = L.base_t;
            if (skid == 2) scrapes = L.base_sc;
            L.skid_low = false;
        }
        L.lowered = false;
        ++L.restores;
    }
    if (L.lowered) ++L.frames_low;
    if (L.frames % 1800 == 0)
        std::printf("[b3live] SIXTY-OPT FX_CRASH_LEVELS %d,%d%s: %llu frames, %llu drawn lowered; lowered %llu times, restored %llu; now sparks %d "
                    "crash debris %d, skid marks %d, scrapes %d (FX_CRASH_SKID %d)\n", cfg.s, cfg.p, cfg.on ? "" : " (off)",
                    (unsigned long long)L.frames, (unsigned long long)L.frames_low, (unsigned long long)L.lowers, (unsigned long long)L.restores,
                    sparks, popcorn, trails ? 1 : 0, scrapes ? 1 : 0, skid);
}

// a frame's particle state counted when it differs from the last frame's (a new tick's arrays)
void Effects::play_fresh_frame(const ParticleKey& want) {
    if (!fresh_.have_last || !particle_key_same(fresh_.last_want, want)) {
        if (fresh_.have_last) ++fresh_.seq;
        fresh_.last_want = want;
        fresh_.have_last = true;
    }
    ++fresh_.frames;
}

// every 600 frames that drew particles, "[b3live] PLAY-2 particles ..."
void Effects::play_fresh_line() {
    if (fresh_.frames < 600) return;
    auto pct = [](std::vector<float> v, int p) -> double {
        if (v.empty()) return 0.0;
        const std::size_t k = std::min(v.size() - 1, v.size() * std::size_t(p) / 100);
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(k), v.end());
        return double(v[k]);
    };
    auto mx = [](const std::vector<float>& v) -> double { return v.empty() ? 0.0 : double(*std::max_element(v.begin(), v.end())); };
    std::fprintf(stderr,
                 "[b3live] PLAY-2 particles (B3NATIVE_PARTICLES_AHEAD %d): %llu frames; the build drawn: particle states behind the frame's "
                 "p50 %.0f p90 %.0f max %.0f (< 0: ahead; %llu frames 3+ behind), its inputs taken p50 %.1f p90 %.1f max %.1f ms before; "
                 "%llu builds taken in (%llu started for the newest tick in hand), %.2f ms a build on the fx worker (max %.2f), started to taken in p50 %.1f "
                 "p90 %.1f max %.1f ms\n",
                 particles_ahead ? 1 : 0, static_cast<unsigned long long>(fresh_.frames), pct(fresh_.behind, 50), pct(fresh_.behind, 90), mx(fresh_.behind),
                 static_cast<unsigned long long>(fresh_.old3), pct(fresh_.age_ms, 50), pct(fresh_.age_ms, 90), mx(fresh_.age_ms),
                 static_cast<unsigned long long>(fresh_.taken), static_cast<unsigned long long>(fresh_.ahead_builds),
                 fresh_.taken ? double(fresh_.build_us) / 1000.0 / double(fresh_.taken) : 0.0, double(fresh_.build_us_max) / 1000.0, pct(fresh_.wait_ms, 50),
                 pct(fresh_.wait_ms, 90), mx(fresh_.wait_ms));
    if (particles_due)
        std::fprintf(stderr, "[b3live] PLAY-2 particles due (B3NATIVE_PARTICLES_DUE 1): %llu builds started on the helper; frames that took one in: "
                             "%llu run by the helper (waited %.3f ms each, max %.2f), %llu taken back and built here; %llu built here with none started; "
                             "%llu started for another tick (dropped); %.3f ms a frame building here\n",
                     static_cast<unsigned long long>(fresh_.due_kicked), static_cast<unsigned long long>(fresh_.due_helper),
                     fresh_.due_helper ? double(fresh_.due_wait_ns) / 1e6 / double(fresh_.due_helper) : 0.0, double(fresh_.due_wait_max) / 1e6,
                     static_cast<unsigned long long>(fresh_.due_back), static_cast<unsigned long long>(fresh_.due_late),
                     static_cast<unsigned long long>(fresh_.due_stale), double(fresh_.due_here_ns) / 1e6 / double(fresh_.frames));
    fresh_.due_kicked = fresh_.due_helper = fresh_.due_back = fresh_.due_late = fresh_.due_stale = fresh_.due_wait_ns = fresh_.due_wait_max = 0;
    fresh_.due_here_ns = 0;
    fresh_.frames = fresh_.taken = fresh_.ahead_builds = fresh_.old3 = 0;
    fresh_.build_us = fresh_.build_us_max = 0;
    fresh_.behind.clear();
    fresh_.age_ms.clear();
    fresh_.wait_ms.clear();
}

void Effects::particles60_log(bool at_exit) {
    const P60Stats& s = p60_;
    const P60Check& k = p60_check();
    // every B3_PARTICLES60_LOG frames (default 1800) and at exit (the views that drew particles)
    static const unsigned long long every = [] { const char* e = std::getenv("B3_PARTICLES60_LOG"); const long long n = e ? std::atoll(e) : 0; return n > 0 ? static_cast<unsigned long long>(n) : 1800ull; }();
    if ((!s.frames && !(k.n.load() && particle_prog_)) || (!at_exit && s.frames % every != 0)) return;
    const unsigned long long taken = s.applied + s.dropped - s.cancelled;   // (the builds that ran)
    if (s.frames)
        std::fprintf(stderr,
                     "[b3live] WP-V particles60 (B3NATIVE_SIXTY_PARTICLES60, wait %d)%s: %llu frames (tick %llu, in-between %llu), %llu drew the "
                     "last build (not done); builds %llu (in-between %llu; ahead %llu, at their frame %llu) on the fx worker, %.2f ms a build (max "
                     "%.2f); %llu taken in (%.3f ms each), %llu dropped; the render thread waited on %llu frames, %.3f ms a frame (max %.2f)\n",
                     p60_wait_on() ? 1 : 0, at_exit ? " at exit" : "", static_cast<unsigned long long>(s.frames), static_cast<unsigned long long>(s.tick),
                     static_cast<unsigned long long>(s.between), static_cast<unsigned long long>(s.stale), static_cast<unsigned long long>(s.builds),
                     static_cast<unsigned long long>(s.builds_half), static_cast<unsigned long long>(s.prefetched),
                     static_cast<unsigned long long>(s.late), taken ? double(s.build_us) / 1000.0 / double(taken) : 0.0,
                     double(s.build_us_max) / 1000.0, static_cast<unsigned long long>(s.applied),
                     s.applied ? double(s.apply_us) / 1000.0 / double(s.applied) : 0.0, static_cast<unsigned long long>(s.dropped),
                     static_cast<unsigned long long>(s.waited), double(s.wait_us) / 1000.0 / double(s.frames), double(s.wait_us_max) / 1000.0);
    if (s.frames && p60_shown_only)
        std::fprintf(stderr, "[b3live] WP-C particles60 shown only (B3NATIVE_SIXTY_PARTICLES60_SHOWN 1)%s: %llu dropped builds not run (stale before they "
                             "started), %llu half-step builds not started (paced: no frame of that tick to come)\n", at_exit ? " at exit" : "",
                     static_cast<unsigned long long>(s.cancelled), static_cast<unsigned long long>(s.skipped_half));
    if (k.n.load())
        std::fprintf(stderr,
                     "[b3live] WP-V particles60 check (B3_PARTICLES60_CHECK): %llu tick builds compared, %llu differ; %llu in-between builds (%llu "
                     "with the tick's particles): %llu of %llu vertices moved, %.1f mm on average, max %.1f mm\n",
                     static_cast<unsigned long long>(k.tick.load()), static_cast<unsigned long long>(k.bad.load()),
                     static_cast<unsigned long long>(k.half.load()), static_cast<unsigned long long>(k.half_same.load()),
                     static_cast<unsigned long long>(k.moved.load()), static_cast<unsigned long long>(k.verts.load()),
                     k.verts.load() ? double(k.sum_mm.load()) / double(k.verts.load()) : 0.0, double(k.max_mm.load()));
}

// RACE-60 crash windows (c) (sparks.h B3VITA_FX_FILL / B3VITA_FX_TRIM): the drawn build's fill added per frame drawn
// with the particle layer, crash (the player's crash flag: the crash banks drawn) and driving frames apart
void Effects::fx_fill_frame(bool crash) {
    struct Acc {
        unsigned long long frames = 0;
        double scr[b3asset::kParticleArrays] = {}, trim[b3asset::kParticleArrays] = {};
        double sprites = 0, trimmed = 0, dropped = 0, lod = 0, nomask = 0, other = 0;
        double quads = 0, qtrimmed = 0, qdropped = 0, qlod = 0, qnomask = 0, qother = 0, tris = 0;   // (c2)
    };
    static Acc acc[2];
    static unsigned long long seen = 0;
    Acc& a = acc[crash ? 1 : 0];
    const ParticleFill& f = particle_fill_;
    ++a.frames;
    for (int k = 0; k < b3asset::kParticleArrays; ++k) {
        a.scr[k] += f.scr[k];
        a.trim[k] += f.trim[k];
    }
    a.sprites += f.sprites;
    a.trimmed += f.trimmed;
    a.dropped += f.dropped;
    a.lod += f.lod;
    a.nomask += f.nomask;
    a.other += f.other;
    a.quads += f.quads;
    a.qtrimmed += f.qtrimmed;
    a.qdropped += f.qdropped;
    a.qlod += f.qlod;
    a.qnomask += f.qnomask;
    a.qother += f.qother;
    a.tris += f.tris;
    if (++seen % 300 != 0) return;
    for (int c = 1; c >= 0; --c) {
        Acc& x = acc[c];
        if (!x.frames) continue;
        const double n = double(x.frames);
        double tot = 0, cut = 0;
        for (int k = 0; k < b3asset::kParticleArrays; ++k) { tot += x.scr[k]; cut += x.trim[k]; }
        int order[b3asset::kParticleArrays];
        for (int k = 0; k < b3asset::kParticleArrays; ++k) order[k] = k;
        std::sort(order, order + b3asset::kParticleArrays, [&x](int l, int r) { return x.scr[l] > x.scr[r]; });
        char top[512];
        int at = 0;
        top[0] = 0;
        for (int j = 0; j < 5 && at >= 0 && at < int(sizeof top); ++j) {
            const int k = order[j];
            if (!(x.scr[k] > 0.0)) break;
            at += std::snprintf(top + at, sizeof top - std::size_t(at), " %s %.3f (%.0f %%)", particle_fill_tex_[k].empty() ? "?" : particle_fill_tex_[k].c_str(),
                                x.scr[k] / n, 100.0 * x.trim[k] / x.scr[k]);
        }
        std::printf("[b3live] FX-FILL (B3VITA_FX_FILL %d, FX_TRIM %d%s) %s frames %llu: particles %.3f screens a frame (the game's view; "
                    "triangles unclipped), trimmable %.3f (%.1f %%)%s; sprites %.1f a frame: cut %.1f, left out %.1f, mip level > 2 %.1f, "
                    "no mask %.1f, other %.1f; strip quads %.1f a frame: cut %.1f, left out %.1f, mip level > 2 %.1f, no mask %.1f, "
                    "other %.1f; other triangles %.1f; top:%s; masks %zu KB\n",
                    b3live::fx_fill_on() ? 1 : 0, b3live::fx_trim_on() ? 1 : 0, b3live::g_fx_trim_dead.load() ? ", off after a verify" : "",
                    c ? "crash" : "driving", x.frames, tot / n, cut / n, tot > 0.0 ? 100.0 * cut / tot : 0.0,
                    b3live::fx_trim_on() && !b3live::g_fx_trim_dead.load() ? " [cut by the trim]" : "", x.sprites / n, x.trimmed / n,
                    x.dropped / n, x.lod / n, x.nomask / n, x.other / n, x.quads / n, x.qtrimmed / n, x.qdropped / n, x.qlod / n,
                    x.qnomask / n, x.qother / n, x.tris / n, top, fx_alpha_mask_bytes() / 1024);
        x = Acc{};
    }
    std::fflush(stdout);
}

// RACE-60 r2 user option B3VITA_FX_SMOKE_CAP (sparks.h FxCapStats; PICTURE CHANGE, default off): the drawn build's cap
// counts per frame drawn with the particle layer, crash and driving frames apart
void Effects::fx_cap_frame(bool crash) {
    struct Acc {
        unsigned long long frames = 0, capped = 0;
        double scr = 0, dropped = 0, units = 0, left_out = 0;
        unsigned max_alpha = 0;
    };
    static Acc acc[2];
    static unsigned long long seen = 0;
    Acc& a = acc[crash ? 1 : 0];
    const FxCapStats& s = particle_cap_;
    ++a.frames;
    a.scr += s.scr;
    a.dropped += s.dropped;
    a.units += s.units;
    a.left_out += s.left_out;
    if (s.left_out) ++a.capped;
    a.max_alpha = std::max(a.max_alpha, unsigned(s.max_alpha));
    if (++seen % 300 != 0) return;
    for (int c = 1; c >= 0; --c) {
        Acc& x = acc[c];
        if (!x.frames) continue;
        const double n = double(x.frames);
        std::printf("[b3live] FX-SMOKE-CAP (B3VITA_FX_SMOKE_CAP %.2f screens) %s frames %llu: built %.3f screens a frame, left out %.3f "
                    "(%.1f %%), drawn %.3f; units %.1f a frame, left out %.1f; frames capped %llu; largest alpha left out %u\n",
                    double(b3live::fx_smoke_cap()), c ? "crash" : "driving", x.frames, x.scr / n, x.dropped / n,
                    x.scr > 0.0 ? 100.0 * x.dropped / x.scr : 0.0, (x.scr - x.dropped) / n, x.units / n, x.left_out / n, x.capped, x.max_alpha);
        x = Acc{};
    }
    std::fflush(stdout);
}

// Particles: RenderPostFogEffects 0x261E00 draws the 24 CB3ParticleArray after the popcorn and before the coronas
// (CB3ParticleRenderer::BeginRender / RenderParticleArray / EndRender).
void Effects::draw_particles(b3gfx::Device& dev, const FrameEffects& fx, std::vector<b3gfx::DrawItem>& out, EffectStats* stats) {
    sync(dev);   // ids from before a Device::clear_resources are dropped
    // $B3_PARTICLES=off: this layer not drawn at all (the golden record's reference look; tools/golden/baseline.sh
    // exports it); `full` draws the whole set at High.
    static const bool env_off = [] { const char* e = std::getenv("B3_PARTICLES"); return e && !std::strcmp(e, "off"); }();
    const ContactFx& c = fx.contact;
    if (env_off || !fx.valid || !fx.effects_on || !particles || !c.particles_valid || !c.particle_prog || !c.particle_cam) return;
    if (particle_prog_ != c.particle_prog) {
        if (particle_job_.valid()) particle_job_.wait();   // the worker runs particle_vu_
        particle_job_ = {};
        for (P60Job& j : p60_jobs_) if (j.fut.valid()) j.fut.wait();
        p60_jobs_.clear();
        particle_prog_ = c.particle_prog;
        particle_vu_ = b3asset::ParticleVu();
        std::string why;
        if (!particle_vu_.load(c.particle_prog->data(), c.particle_prog->size(), &why)) std::fprintf(stderr, "particles: program: %s\n", why.c_str());
        particle_key_ = ParticleKey{};
        particle_job_key_ = ParticleKey{};
    }
    if (!particle_vu_.loaded()) return;
    const bool crash = c.scrapes_valid && c.scrape_gate;
    static const bool full = [] { const char* e = std::getenv("B3_PARTICLES"); return e && !std::strcmp(e, "full"); }();
    const int smoke_lv = particle_layer_level(sparks, full), debris_lv = particle_layer_level(popcorn, full);
    // the tick's inputs; an in-between frame's build is the same arrays half a game step later
    ParticleTickIn cur;
    cur.valid = true;
    cur.skip = c.particle_skip;
    cur.crash = crash;
    cur.tick_dt = fx.tick_dt;
    cur.prog = c.particle_prog;
    cur.cam = c.particle_cam;
    for (int a = 0; a < 24; ++a) cur.arrays[a] = c.particles[a];
    const float time_add = particles60 && particle_between ? 0.5f * fx.tick_dt : 0.0f;
    const ParticleKey want = particle_key_of(cur, smoke_lv, debris_lv, time_add);
    auto same = [&](const ParticleKey& k) { return particle_key_same(k, want); };
    // the finished build into the persistent buffer: one upload, the triangles expanded in index order (drawn with a
    // grow-only identity index buffer, no second copy pass)
    const bool flat_check = particle_flat_check_on();
    const bool fx_fill_any = b3live::fx_fill_on() || b3live::fx_trim_on();   // RACE-60 crash windows (c)
    const bool fx_cap_on = b3live::fx_smoke_cap() > 0.0f;                     // RACE-60 r2 B3VITA_FX_SMOKE_CAP
    auto apply = [&](ParticleBuild& b) {
        B3PERF_SCOPE(kFxApply);   // r9C: a new build taken in (its uploads are kUpload)
        particle_draws_.clear();
        if (fx_fill_any) {   // this build's fill and its arrays' textures
            particle_fill_ = b.ok ? b.stats.fill : ParticleFill{};
            if (b.ok)
                for (const ParticleDraw& d : b.draws)
                    if (d.array >= 0 && d.array < b3asset::kParticleArrays) particle_fill_tex_[d.array] = d.texture;
        }
        if (fx_cap_on) particle_cap_ = b.stats.cap;   // RACE-60 r2 B3VITA_FX_SMOKE_CAP
        if (b.ok) {
            for (const ParticleDraw& d : b.draws) {
                particle_draws_.push_back({d.texture, d.alpha, d.test, d.first, d.count});
                particle_draws_.back().alt = b.verify;   // RACE-60 crash windows (c)
            }
            if (b.flat_done) {   // r9C: flattened by the build (on the worker in the window)
                if (flat_check) {   // the old expansion of the kept lists against the build's
                    std::vector<b3gfx::Vertex> ref;
                    ref.reserve(b.idx.size());
                    for (std::uint32_t i : b.idx) ref.push_back(b.verts[i]);
                    const bool same = ref.size() == b.flat.size() && (ref.empty() || std::memcmp(ref.data(), b.flat.data(), ref.size() * sizeof ref[0]) == 0);
                    ++flat_checked_;
                    if (!same) std::fprintf(stderr, "[b3live] particle flat check: differs (%zu / %zu vertices) (%llu of %llu)\n", b.flat.size(), ref.size(),
                                            static_cast<unsigned long long>(++flat_bad_), static_cast<unsigned long long>(flat_checked_));
                    else if (flat_checked_ % 1000 == 0)
                        std::fprintf(stderr, "[b3live] particle flat check: %llu builds, %llu differ\n", static_cast<unsigned long long>(flat_checked_),
                                     static_cast<unsigned long long>(flat_bad_));
                }
                particle_flat_.swap(b.flat);
                particle_spare_ = std::move(b.flat);   // the next build's (its capacity reused)
            }
            else {
                particle_flat_.clear();
                particle_flat_.reserve(b.idx.size());
                for (std::uint32_t i : b.idx) particle_flat_.push_back(b.verts[i]);
            }
            if (!particle_flat_.empty()) {
                if (particle_flat_.size() > particle_ident_n_) {
                    std::size_t n = std::max<std::size_t>(std::size_t(4096), particle_ident_n_ * 2);
                    while (n < particle_flat_.size()) n *= 2;
                    if (firstuse_log_on())   // a grow (B3NATIVE_EFFECTS_PRESIZE_FLAT's size)
                        std::printf("[b3live] FIRST-USE: particle buffers grow to %zu vertices (%zu asked)\n", n, particle_flat_.size());
                    std::vector<std::uint32_t> id(n);
                    for (std::size_t i = 0; i < n; ++i) id[i] = std::uint32_t(i);
                    dev.update_index_buffer(particle_ident_, id.data(), id.size());
                    particle_ident_n_ = n;
                }
                dev.update_vertex_buffer(particle_.vb, particle_flat_.data(), particle_flat_.size());
            }
        }
        particle_prims_ = b.stats.quads + b.stats.triangles;
        static const bool log = std::getenv("B3PORT_PARTICLE_LOG") != nullptr;   // dev: one line per rebuilt tick with particles
        if (log && particle_prims_ > 0)
            std::fprintf(stderr, "particles: %lld us, %d quads, %d triangles, %zu draws, %llu kicks, %llu vertices, %llu unprojected-bad\n",
                         b.us, b.stats.quads, b.stats.triangles, b.draws.size(), static_cast<unsigned long long>(b.stats.vu.kicks),
                         static_cast<unsigned long long>(b.stats.vu.vertices), static_cast<unsigned long long>(b.stats.vu.unprojected_bad));
    };
    auto build = [](ContactFx cc, bool cr, int sl, int dl, b3asset::ParticleVu* vu, std::vector<b3gfx::Vertex>&& spare) {
        return particle_build(cc, cr, sl, dl, vu, std::move(spare), 0.0f);
    };
    // (B3_PARTICLES60_ASYNC=1, a proof aid: the bench and the shots take this path too, as the window does)
    static const bool p60_async = [] { const char* e = std::getenv("B3_PARTICLES60_ASYNC"); return e && *e == '1'; }();
    if (particles60 && (async_sparks || p60_async) && fx_worker()) {   // the frame's own build (started ahead on the fx worker)
        particles60_draw(dev, fx, want, cur, smoke_lv, debris_lv, apply);
    } else if (async_sparks && particles_due && particles_due_draw(fx, want, c, crash, smoke_lv, debris_lv, apply)) {
        // drawn by its deadline (particles_due_draw: the freshness sampled there)
    } else if (async_sparks) {   // the window: the worker's finished build in, a new tick's build out
        play_fresh_frame(want);
        if (particle_job_.valid() && particle_job_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            ParticleBuild b = particle_job_.get();
            apply(b);
            particle_key_ = particle_job_key_;
            ++fresh_.taken;   // its state, its inputs' time, its build and wait
            fresh_.drawn = true;
            fresh_.drawn_seq = fresh_.job_seq;
            fresh_.drawn_ns = fresh_.job_ns;
            fresh_.build_us += b.us;
            fresh_.build_us_max = std::max(fresh_.build_us_max, b.us);
            if (fresh_.wait_ms.size() < 600) fresh_.wait_ms.push_back(float(double(b3live::clock_ns() - fresh_.job_ns) / 1e6));
        }
        // B3NATIVE_PARTICLES_AHEAD: the build for the newest tick in hand (the timeline's next tick) when there is one
        const ParticleTickIn& nx = fx.particle_next;
        const bool ahead = particles_ahead && nx.valid && nx.prog == particle_prog_;
        const ParticleKey target = ahead ? particle_key_of(nx, smoke_lv, debris_lv, 0.0f) : want;
        if (!particle_key_same(particle_key_, target) && !particle_job_.valid()) {
            particle_job_key_ = target;
            fresh_.job_seq = fresh_.seq + (ahead && !particle_key_same(target, want) ? 1 : 0);
            fresh_.job_ns = b3live::clock_ns();
            if (ahead) ++fresh_.ahead_builds;
            FxWorker* w = fx_worker();   // dlworld fix 2
            b3asset::ParticleVu* vu = &particle_vu_;
            ContactFx cc = ahead ? particle_contact(nx) : c;
            const bool cr = ahead ? nx.crash : crash;
            auto job = [build, cc = std::move(cc), cr, smoke_lv, debris_lv, vu, spare = std::move(particle_spare_)]() mutable {
                return build(cc, cr, smoke_lv, debris_lv, vu, std::move(spare));
            };   // the tick's objects are shared_ptrs: copied, kept alive
            particle_job_ = w ? w->submit(std::move(job)) : std::async(std::launch::async, std::move(job));
        }
        if (fresh_.drawn) {   // what this frame draws
            const float behind = float(double(fresh_.seq) - double(fresh_.drawn_seq));
            if (fresh_.behind.size() < 600) fresh_.behind.push_back(behind);
            if (fresh_.age_ms.size() < 600) fresh_.age_ms.push_back(float(double(b3live::clock_ns() - fresh_.drawn_ns) / 1e6));
            if (behind >= 3.0f) ++fresh_.old3;
        }
        play_fresh_line();
    } else if (!same(particle_key_)) {   // offscreen: the tick's own build, in place (deterministic shots)
        ParticleBuild b = particle_build(c, crash, smoke_lv, debris_lv, &particle_vu_, std::move(particle_spare_), time_add);   // (0 on a tick frame)
        apply(b);
        particle_key_ = want;
    }
    if (stats) stats->particles = particle_prims_;
    b3live::fx_vb_note(b3live::kFxVbParticles, particle_.vb);   // RACE-60 crash windows (b)
    if (fx_fill_any) fx_fill_frame(crash);   // RACE-60 crash windows (c)
    if (fx_cap_on) fx_cap_frame(crash);      // RACE-60 r2 B3VITA_FX_SMOKE_CAP
    for (PDraw& pd : particle_draws_) {
        if (!pd.tex_set) {   // once per build (clear() drops the draws)
            pd.tex = texture(dev, pd.texture);
            pd.tex_set = true;
            if (fx_fill_any && !txd_.empty() && !fx_alpha_mask_known(pd.texture)) {   // its alpha mask, once
                b3asset::GsMemory gs;
                b3asset::DecodedRaster r;
                const bool ok = b3asset::find_txd_raster(b3asset::Bytes{txd_.data(), txd_.size()}, pd.texture, gs, r);
                fx_alpha_mask_make(pd.texture, ok ? &r : nullptr);
            }
        }
        const b3gfx::TextureId tex = pd.tex;
        b3gfx::DrawItem d;
        d.vertices = particle_.vb;
        d.indices = particle_ident_;
        d.first_index = pd.first;
        d.index_count = pd.count;
        d.texture = tex;
        d.textured = tex != b3gfx::kNone;
        d.blend = b3gfx::Blend::kAlpha;
        d.shading = b3gfx::Shading::kTrack;
        d.track_type = 0;
        d.gs_test = std::uint32_t(pd.test);
        d.lighting = 0;
        d.effect = true;
        d.post_fog = true;
        d.gs_alpha = std::uint8_t(pd.alpha & 0xFF);
        if (((d.gs_alpha >> 4) & 3) == 2) d.blend_fix = float((pd.alpha >> 32) & 0xFF) / 128.0f;
        d.clamp_uv = true;                // CLAMP_1 5
        d.fx_alt = pd.alt;                // the verify build's first frame (its untrimmed copy at first + count)
        pd.alt = false;
        // night mode: fire and flashes glow; smoke, dust, gravel, snow and glass are lit by the night like the rest
        d.night_glow = pd.texture.find("fire") != std::string::npos || pd.texture.find("flash") != std::string::npos ||
                       pd.texture.find("spark") != std::string::npos;
        out.push_back(d);
    }
}

// The crash explosion's full-screen flash.
// 0x399BA0 -> the full-screen colour fill 0x2276C0: one GS SPRITE over the viewport, TEST_1 0x33001 (alpha test NEVER,
// AFAIL RGB_ONLY, no Z test result kept), ALPHA_1 = table 0x4B9DF0 [1] = 0x48 (Cs As + Cd).] The quad sits just in
// front of the near plane (reverse-Z: it passes every depth test) and is oversized so it covers the view at any aspect.
int Effects::draw_explosion_flash(b3gfx::Device& dev, const FrameEffects& fx, const PostIn& post, bool crashed, const Camera& cam,
                                  float aspect, bool reduce, std::vector<b3gfx::DrawItem>& out) {
    sync(dev);   // ids from before a Device::clear_resources are dropped
    if (!fx.valid || !fx.effects_on || !crashed || !post.inputs || !post.has_crash_obj || (post.flags & 0x2000u) != 0 || !(post.crash_time > 0.0f) ||
        !cam.valid)
        return 0;
    const a11y::ExplosionFlash f = a11y::explosion_flash(fx.now - post.crash_time, reduce);
    if (!f.on || f.a == 0) return 0;
    const float d = std::max(0.05f, cam.znear) * 1.5f;
    const float hw = std::max(cam.half_w, aspect > 0 ? cam.half_h * aspect : 0.0f) * d * 1.1f, hh = cam.half_h * d * 1.1f;
    const float* right = cam.m.r[0];
    const float* up = cam.m.r[1];
    const float* at = cam.m.r[2];
    const float* pos = cam.m.r[3];
    flash_.verts.clear();
    flash_.idx.clear();
    for (int c = 0; c < 4; ++c) {
        const float sx = (c == 0 || c == 3) ? -1.0f : 1.0f, sy = c < 2 ? -1.0f : 1.0f;
        b3gfx::Vertex v;
        std::memset(&v, 0, sizeof v);
        for (int k = 0; k < 3; ++k) v.pos[k] = pos[k] + at[k] * d + right[k] * hw * sx + up[k] * hh * sy;
        v.normal[1] = 1;
        v.rgba = std::uint32_t(f.r) | std::uint32_t(f.g) << 8 | std::uint32_t(f.b) << 16 | std::uint32_t(f.a) << 24;
        flash_.verts.push_back(v);
    }
    for (std::uint32_t t : {0u, 1u, 2u, 0u, 2u, 3u}) flash_.idx.push_back(t);
    dev.update_vertex_buffer(flash_.vb, flash_.verts.data(), flash_.verts.size());
    dev.update_index_buffer(flash_.ib, flash_.idx.data(), flash_.idx.size());
    b3live::fx_vb_note(b3live::kFxVbFlash, flash_.vb);   // RACE-60 crash windows (b)
    b3gfx::DrawItem di;
    di.vertices = flash_.vb;
    di.indices = flash_.ib;
    di.index_count = 6;
    di.texture = b3gfx::kNone;
    di.textured = false;
    di.blend = b3gfx::Blend::kAlpha;
    di.shading = b3gfx::Shading::kTrack;
    di.track_type = 0;
    di.gs_test = 0x53001;
    di.lighting = 0;
    di.effect = true;
    di.post_fog = true;
    di.gs_alpha = 0x48;
    di.night_glow = true;
    out.push_back(di);
    return f.a;
}

}  // namespace b3replay

namespace b3replay {

// draw_headlights's quads (vehicle list order) into h (no device call)
void Effects::headlight_quads(const std::vector<Vehicle>& vehicles, const float shape[4], const float colour[3], const std::vector<float>* fades,
                              Trail& h) {
    h.verts.clear();
    h.idx.clear();
    const float range = shape[1], spread = shape[0];
    for (std::size_t n = 0; n < vehicles.size(); ++n) {
        const Vehicle& v = vehicles[n];
        if (v.kind == VehicleKind::kCrashed) continue;
        if (v.kind == VehicleKind::kTraffic && !(v.shadow.cast || v.corona.submit)) continue;
        const Vehicle::Shadow& s = v.shadow;
        // airborne: the light leaves the road (the shadow's lrHeightAboveOffset, over a longer fade)
        float a = 1.0f - std::clamp((s.dist - s.radius) / 2.5f, 0.0f, 1.0f);
        if (fades && n < fades->size()) a *= (*fades)[n];
        if (!(a > 0.01f)) continue;
        float nrm[3] = {s.normal[0], s.normal[1], s.normal[2]};
        float l = std::sqrt(nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2]);
        if (!(l > 0.1f)) { nrm[0] = 0; nrm[1] = 1; nrm[2] = 0; l = 1; }
        for (float& c : nrm) c /= l;
        const float* at = s.ess.r[2];
        const float fd = at[0] * nrm[0] + at[1] * nrm[1] + at[2] * nrm[2];
        float fw[3] = {at[0] - fd * nrm[0], at[1] - fd * nrm[1], at[2] - fd * nrm[2]};
        l = std::sqrt(fw[0] * fw[0] + fw[1] * fw[1] + fw[2] * fw[2]);
        if (!(l > 1e-3f)) continue;
        for (float& c : fw) c /= l;
        const float rt[3] = {nrm[1] * fw[2] - nrm[2] * fw[1], nrm[2] * fw[0] - nrm[0] * fw[2], nrm[0] * fw[1] - nrm[1] * fw[0]};
        // the ground under the car (where RenderAmbientShadow puts its strip), lifted 4 cm; the lamps at the box's
        // front
        const float lift = 0.04f;
        const float front = s.sup[2] > 0.5f ? s.sup[2] : 2.0f;
        const float half = std::clamp(0.8f * std::max(std::fabs(s.sup[0]), std::fabs(s.inf[0])), 0.4f, 1.4f);
        const float g[3] = {s.ess.r[3][0] + lift * nrm[0], s.ess.r[3][1] - s.dist + lift * nrm[1], s.ess.r[3][2] + lift * nrm[2]};
        const float far_half = half + range * spread;

        auto byte = [&](float c) { return std::uint32_t(std::clamp(c * a, 0.0f, 1.0f) * 255.0f + 0.5f); };
        const std::uint32_t rgba = byte(colour[0]) | byte(colour[1]) << 8 | byte(colour[2]) << 16 | 0xFF000000u;
        const std::uint32_t b = std::uint32_t(h.verts.size());
        const float corner[4][2] = {{-half, -0.25f}, {half, -0.25f}, {-far_half, range}, {far_half, range}};
        for (const auto& c : corner) {
            b3gfx::Vertex o;
            std::memset(&o, 0, sizeof o);
            const float along = front + c[1];
            for (int k = 0; k < 3; ++k) o.pos[k] = g[k] + fw[k] * along + rt[k] * c[0];
            o.normal[0] = half;   // light.frag: the half width at the lamps
            o.uv[0] = c[0];
            o.uv[1] = c[1];
            o.rgba = rgba;
            h.verts.push_back(o);
        }
        for (std::uint32_t t : {0u, 1u, 2u, 1u, 3u, 2u}) h.idx.push_back(b + t);
    }
}

void Effects::draw_headlights(b3gfx::Device& dev, const std::vector<Vehicle>& vehicles, const float shape[4], const float colour[3],
                              std::vector<b3gfx::DrawItem>& out, const std::vector<float>* fades) {
    Trail& h = headlight_;
    prefog_join();   // the quads kicked for these objects and values, else built here
    const PreFogIn& k = pf_.in;
    if (pf_.joined && pf_.lights_done && k.lights && k.vehicles == &vehicles && k.light_fades == fades && std::memcmp(k.shape, shape, sizeof k.shape) == 0 &&
        std::memcmp(k.colour, colour, sizeof k.colour) == 0)
        ++pfs_.lights_used;
    else headlight_quads(vehicles, shape, colour, fades, h);
    if (h.idx.empty()) return;
    dev.update_vertex_buffer(h.vb, h.verts.data(), h.verts.size());
    dev.update_index_buffer(h.ib, h.idx.data(), h.idx.size());
    b3gfx::DrawItem d;
    d.vertices = h.vb;
    d.indices = h.ib;
    d.index_count = std::uint32_t(h.idx.size());
    d.texture = b3gfx::kNone;
    d.textured = false;
    d.blend = b3gfx::Blend::kAlpha;
    d.shading = b3gfx::Shading::kSimple;
    d.lighting = 0;
    d.effect = true;
    d.post_fog = true;
    d.night_light = true;
    for (int k = 0; k < 4; ++k) d.night_shape[k] = shape[k];
    out.push_back(d);
}

}  // namespace b3replay
