#include "b3asset/particleshade.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "b3asset/fx_native.h"
#include "b3asset/vif.h"
#include "b3asset/vu1.h"
#include "b3host/fenv.h"
#include "b3host/ps2float.h"
#include "b3host/ps2float_hw.h"

// the program as C++ (tools/render/vu1_aot_particles.py; the interpreter's semantics with its timing settled per node).
#include "../../gen/native/vu1/particle_aot_gen.h"

namespace b3asset {

bool particle_screen_on() {   // RACE-60 crash windows (c)
    static const bool on = [] {
        const char* a = std::getenv("B3VITA_FX_FILL");
        const char* b = std::getenv("B3VITA_FX_TRIM");
        const char* c = std::getenv("B3VITA_FX_SMOKE_CAP");   // RACE-60 r2 (b3live/fx_trim.h fx_smoke_cap: n > 0)
        return (a && *a == '1') || (b && *b == '1') || (c && *c && std::atoi(c) > 0);
    }();
    return on;
}

struct ParticleVu::Prog {
    VuMicroprogram mp;
    bool aot = false;   // the image is the one the generated program was made from (its pairs' hash)
};

namespace {

std::uint32_t rd32(const std::uint8_t* p) { std::uint32_t v; std::memcpy(&v, p, 4); return v; }
float rdf(const std::uint8_t* p) { float v; std::memcpy(&v, p, 4); return v; }
std::uint32_t fbits(float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return u; }
float bitsf(std::uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }
void put32(std::vector<std::uint8_t>& b, std::uint32_t w) {
    for (int i = 0; i < 4; ++i) b.push_back(std::uint8_t(w >> (8 * i)));
}
void put_bytes(std::vector<std::uint8_t>& b, const std::uint8_t* p, std::size_t n, std::size_t avail) {
    const std::size_t have = std::min(n, avail);
    if (have) b.insert(b.end(), p, p + have);
    b.insert(b.end(), n - have, 0);
}

// Frame-0-style affine map: clip lanes (x, y, w) = row4 + p.x row1 + p.y row2 + p.z row3, inverted in double (as
// sparks.cpp).
struct ClipMap {
    double inv[3][3] = {}, b[3] = {};
    bool ok = false;
    void set(const VuMemory& mem) {
        static const int lane[3] = {0, 1, 3};
        double m[3][3];
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) m[r][c] = double(mem.f(1011 + std::uint32_t(c), lane[r]));
            b[r] = double(mem.f(1014, lane[r]));
        }
        const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                           m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        ok = std::fabs(det) > 1e-30;
        if (!ok) return;
        inv[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det;
        inv[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
        inv[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
        inv[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det;
        inv[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
        inv[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
        inv[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det;
        inv[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
        inv[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
    }
    void world(const double clip[3], float out[3]) const {
        const double v[3] = {clip[0] - b[0], clip[1] - b[1], clip[2] - b[2]};
        for (int r = 0; r < 3; ++r) out[r] = float(inv[r][0] * v[0] + inv[r][1] * v[1] + inv[r][2] * v[2]);
    }
};

// What one run's XGKICKs build (both engines): the packets, read back from VU memory at the kick.
struct KickState {
    const VuMemory* mem = nullptr;
    std::vector<ParticlePacket>* out = nullptr;
    ParticleStats* stats = nullptr;
    int cur_array = 0, cur_bank = 0;
    // The GS keeps ALPHA_1 / TEST_1 between packets: the program sends them (A+D) only with the first packet of a
    // chunk, the later packets draw with the state still set.
    std::uint64_t gs_alpha = 0, gs_test = 0;
    bool gs_have_alpha = false, gs_have_test = false;
    bool ok = true;
    std::string err;
};

[[gnu::noinline]] void kick_packet(KickState& ks, std::uint32_t qa, const std::uint32_t vf5[4]) {
    GifPacket p;
    std::string e2;
    if (!read_gif_packet(*ks.mem, qa, p, &e2)) { ks.ok = false; ks.err = "GIF: " + e2; return; }
    ParticleStats* stats = ks.stats;
    if (stats) ++stats->kicks;
    if (p.verts.empty()) return;
    ClipMap map;
    map.set(*ks.mem);
    // the program's screen mapping: s = row1022.xyz + vf05.xyz * (clip.x / w, clip.y / w, 1 / w), 12.4 fixed point xy
    // and floor(z) (XYZF2)
    const float ox = ks.mem->f(1022, 0), oy = ks.mem->f(1022, 1), oz = ks.mem->f(1022, 2);
    const float sx = bitsf(vf5[0]), sy = bitsf(vf5[1]), sz = bitsf(vf5[2]);
    ParticlePacket pk;
    pk.array = ks.cur_array;
    pk.bank = ks.cur_bank;
    for (const auto& ad : p.ad) {
        if (ad.first == 0x42) { pk.alpha = ad.second; pk.has_alpha = true; ks.gs_alpha = ad.second; ks.gs_have_alpha = true; }
        else if (ad.first == 0x47) { pk.test = ad.second; pk.has_test = true; ks.gs_test = ad.second; ks.gs_have_test = true; }
    }
    if (!pk.has_alpha && ks.gs_have_alpha) pk.alpha = ks.gs_alpha;
    if (!pk.has_test && ks.gs_have_test) pk.test = ks.gs_test;
    pk.prim = p.verts[0].prim;
    pk.sprite = (pk.prim & 7) == 6;
    const bool want_scr = particle_screen_on();   // the vertices' screen places (else nothing)
    if (want_scr) {
        pk.px[0] = std::fabs(sx);
        pk.px[1] = std::fabs(sy);
    }
    auto unproject = [&](const GifVertex& g, float out[3]) {
        const double zs = double(g.z) + 0.5;
        const double invw = (zs - double(oz)) / double(sz);
        if (!map.ok || !(std::fabs(invw) > 1e-12) || sx == 0 || sy == 0) { if (stats) ++stats->unprojected_bad; out[0] = out[1] = out[2] = 0; return; }
        const double xs = double(std::int32_t(g.x)) / 16.0, ys = double(std::int32_t(g.y)) / 16.0, w = 1.0 / invw;
        const double clip[3] = {(xs - double(ox)) / double(sx) * w, (ys - double(oy)) / double(sy) * w, w};
        map.world(clip, out);
    };
    auto vert = [&](const GifVertex& g, std::uint32_t x, std::uint32_t y, float s, float t, const GifVertex& colour) {
        GifVertex q = g;
        q.x = x;
        q.y = y;
        ParticleVertex v;
        v.s = s;
        v.t = t;
        if (g.q != 0.0f) { v.s = s / g.q; v.t = t / g.q; }   // ST / Q: the GS divides by the vertex's own Q
        v.rgba[0] = colour.r; v.rgba[1] = colour.g; v.rgba[2] = colour.b; v.rgba[3] = colour.a;
        v.adc = g.adc;
        unproject(q, v.pos);
        return v;
    };
    if (pk.sprite) {   // two vertices per sprite (the second one's colour is the flat colour): four corners TL, TR, BL,
        // BR WP-V2: unproject's terms per corner made once per sprite
        // and BL a's z, TR and BR b's); the same double expressions in the same order as unproject, so the same bits
        pk.v.reserve(p.verts.size() * 2);
        const bool frame_ok = map.ok && sx != 0 && sy != 0;
        auto zterm = [&](std::uint32_t z, double& w) {
            const double zs = double(z) + 0.5;
            const double invw = (zs - double(oz)) / double(sz);
            if (!frame_ok || !(std::fabs(invw) > 1e-12)) return false;
            w = 1.0 / invw;
            return true;
        };
        auto corner = [&](const GifVertex& g, float s, float t, const GifVertex& colour, bool ok, double w, double cx, double cy) {
            ParticleVertex v;
            v.s = s;
            v.t = t;
            if (g.q != 0.0f) { v.s = s / g.q; v.t = t / g.q; }
            v.rgba[0] = colour.r; v.rgba[1] = colour.g; v.rgba[2] = colour.b; v.rgba[3] = colour.a;
            v.adc = g.adc;
            if (!ok) {
                if (stats) ++stats->unprojected_bad;
                v.pos[0] = v.pos[1] = v.pos[2] = 0;
            } else {
                const double clip[3] = {cx * w, cy * w, w};
                map.world(clip, v.pos);
            }
            return v;
        };
        for (std::size_t k = 0; k + 1 < p.verts.size(); k += 2) {
            const GifVertex &a = p.verts[k], &b = p.verts[k + 1];
            double wa = 0, wb = 0;
            const bool oka = zterm(a.z, wa);
            bool okb = oka;
            if (b.z != a.z) okb = zterm(b.z, wb);
            else wb = wa;
            const double cxa = (double(std::int32_t(a.x)) / 16.0 - double(ox)) / double(sx), cxb = (double(std::int32_t(b.x)) / 16.0 - double(ox)) / double(sx);
            const double cya = (double(std::int32_t(a.y)) / 16.0 - double(oy)) / double(sy), cyb = (double(std::int32_t(b.y)) / 16.0 - double(oy)) / double(sy);
            pk.v.push_back(corner(a, a.s, a.t, b, oka, wa, cxa, cya));
            pk.v.push_back(corner(b, b.s, a.t, b, okb, wb, cxb, cya));
            pk.v.push_back(corner(a, a.s, b.t, b, oka, wa, cxa, cyb));
            pk.v.push_back(corner(b, b.s, b.t, b, okb, wb, cxb, cyb));
            if (want_scr) {   // TL, TR, BL, BR
                const float q[8] = {float(cxa), float(cya), float(cxb), float(cya), float(cxa), float(cyb), float(cxb), float(cyb)};
                pk.scr.insert(pk.scr.end(), q, q + 8);
            }
        }
    } else {
        pk.v.reserve(p.verts.size());
        for (const GifVertex& g : p.verts) pk.v.push_back(vert(g, g.x, g.y, g.s, g.t, g));
        if (want_scr && sx != 0 && sy != 0)
            for (const GifVertex& g : p.verts) {
                pk.scr.push_back(float((double(std::int32_t(g.x)) / 16.0 - double(ox)) / double(sx)));
                pk.scr.push_back(float((double(std::int32_t(g.y)) / 16.0 - double(oy)) / double(sy)));
            }
    }
    if (stats) stats->vertices += pk.v.size();
    ks.out->push_back(std::move(pk));
}

// EndRender 0x254580's camera rows 1017..1023
void camera_rows(const std::uint8_t* cd, std::uint32_t r[7][4]) {
    for (int k = 0; k < 4; ++k) {   // the projection rows (x, y, z, z) at +0xE0
        r[k][0] = rd32(cd + 0xE0 + 16 * k); r[k][1] = rd32(cd + 0xE4 + 16 * k); r[k][2] = rd32(cd + 0xE8 + 16 * k); r[k][3] = rd32(cd + 0xE8 + 16 * k);
    }
    r[4][0] = rd32(cd + 0x218); r[4][1] = rd32(cd + 0x21C); r[4][2] = rd32(cd + 0x200); r[4][3] = rd32(cd + 0x204);
    r[5][0] = rd32(cd + 0x170); r[5][1] = rd32(cd + 0x174); r[5][2] = rd32(cd + 0x178); r[5][3] = rd32(cd + 0x168);
    r[6][0] = 6; r[6][1] = 0x10000000; r[6][2] = 0xE; r[6][3] = 0;   // the A+D GIF tag row 1023
}

// the array's rows 1000..1016 [C DispatchArray 0x254340] for bank `bs`
void array_rows(const std::uint8_t* h, const std::uint8_t* bs, const std::uint8_t* cam, float time_override, float time_add,
                std::uint32_t rows[17][4]) {
    const float fov = rdf(cam + 0x208), minnear = rdf(cam + 0x19C);
    for (int k = 0; k < 5; ++k) std::memcpy(rows[k], h + 16 * k, 16);
    {   // 1005: the light direction in view space (D_01D9CFD0.. = the camera rotation transposed), w = array +0x5C
        float v[3], L[3][3];
        for (int l = 0; l < 3; ++l) v[l] = rdf(h + 0x50 + 4 * l);
        for (int k = 0; k < 3; ++k) for (int l = 0; l < 3; ++l) L[k][l] = rdf(cam + 0xA0 + 16 * k + 4 * l);
        for (int k = 0; k < 3; ++k) rows[5][k] = fbits(L[k][0] * v[0] + L[k][1] * v[1] + L[k][2] * v[2]);
        rows[5][3] = rd32(h + 0x5C);
    }
    std::memcpy(rows[6], h + 0x60, 16);
    {   // 1007: class, the bank's lifetime (+0x24), +0x78, the update time
        std::uint32_t* r = rows[7];
        std::memcpy(r, h + 0x70, 16);
        r[1] = rd32(bs + 0x24);
        if (time_override > -1e29f) r[3] = fbits(time_override);
        if (time_add != 0.0f) r[3] = fbits(bitsf(r[3]) + time_add);   // the in-between frame's instant
    }
    {   // 1008: array +0x80 x the FOV scale, z at least the near clip
        std::uint32_t* r = rows[8];
        for (int l = 0; l < 4; ++l) r[l] = fbits(rdf(h + 0x80 + 4 * l) * fov);
        r[2] = fbits(std::max(bitsf(r[2]), minnear));
    }
    for (int k = 0; k < 4; ++k) std::memcpy(rows[9 + k], h + 0x90 + 16 * k, 16);
    { const std::uint32_t r[4] = {0, 0, 6, 0}; std::memcpy(rows[13], r, 16); }   // 1013: TEX0_1 (the texture is the port's)
    std::memcpy(rows[14], h + 0xD0, 16);
    { const std::uint32_t r[4] = {0, 0, 0x34, 0}; std::memcpy(rows[15], r, 16); }
    { const std::uint32_t r[4] = {0, 0, 0x36, 0}; std::memcpy(rows[16], r, 16); }
}

// ---- the generated program's float operations
namespace fr = b3fp::ref;
std::uint32_t aot_lane_mac(std::uint32_t v, int lane) {   // vu1.cpp lane_mac
    std::uint32_t m = 0;
    if ((v & 0x7FFFFFFFu) == 0) m |= 1u << (3 - lane);
    if (v & 0x80000000u) m |= 1u << (7 - lane);
    return m;
}
struct AotRef {   // vu1.cpp's operations, exactly (the default environment)
    static std::uint32_t add(std::uint32_t a, std::uint32_t b) { return fr::add(a, b); }
    static std::uint32_t sub(std::uint32_t a, std::uint32_t b) { return fr::sub(a, b); }
    static std::uint32_t mul(std::uint32_t a, std::uint32_t b) { return fr::mul(a, b); }
    static std::uint32_t madd(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return fr::madd(c, a, b); }
    static std::uint32_t msub(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return fr::msub(c, a, b); }
    static std::uint32_t max(std::uint32_t a, std::uint32_t b) { return fr::max(a, b); }
    static std::uint32_t min(std::uint32_t a, std::uint32_t b) { return fr::min(a, b); }
    static std::uint32_t clamp(std::uint32_t a) { return fr::clamp(a); }
    // vu0_aot_rt.h's folds (a VF0 operand): +0 + x (x + +0) and +0 - x in ref's bits, integer only
    static std::uint32_t fold_addz(std::uint32_t x) {
        const std::uint32_t e = x & 0x7F800000u;
        return e == 0 ? 0u : (e == 0x7F800000u ? (x & 0x80000000u) | 0x7F7FFFFFu : x);
    }
    static std::uint32_t fold_negz(std::uint32_t x) {
        const std::uint32_t e = x & 0x7F800000u;
        return e == 0 ? 0u : (e == 0x7F800000u ? (x & 0x80000000u) | 0x7F7FFFFFu : x) ^ 0x80000000u;
    }
    static float flt(std::uint32_t a) { return b3fp::flt(a); }
    static std::uint32_t lane_mac(std::uint32_t v, int lane) { return aot_lane_mac(v, lane); }
    static std::uint32_t itof(std::uint32_t b, int frac) { return fr::chop(double(std::int32_t(b)) / double(1 << frac)); }
    static std::int32_t ftoi(std::uint32_t b, int frac) {
        const double v = double(b3fp::flt(fr::clamp(b))) * double(1 << frac);
        if (v >= 2147483647.0) return 0x7FFFFFFF;
        if (v <= -2147483648.0) return std::int32_t(0x80000000u);
        return std::int32_t(std::trunc(v));
    }
    static std::uint32_t vu_div(std::uint32_t n, std::uint32_t d) { return fr::vu_div(n, d); }
    static std::uint32_t vu_sqrt(std::uint32_t x) { return fr::vu_sqrt(x); }
    static std::uint32_t vu_rsqrt(std::uint32_t n, std::uint32_t d) { return fr::vu_rsqrt(n, d); }
};
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
// b3fp::hw under Ps2FloatEnv: ref's bits (ps2float_hw.h; tests/test_vufloat.cpp).
struct AotHw : AotRef {
    [[gnu::always_inline]] static std::uint32_t add(std::uint32_t a, std::uint32_t b) { return b3fp::hw::add(a, b); }
    [[gnu::always_inline]] static std::uint32_t sub(std::uint32_t a, std::uint32_t b) { return b3fp::hw::sub(a, b); }
    [[gnu::always_inline]] static std::uint32_t mul(std::uint32_t a, std::uint32_t b) { return b3fp::hw::mul(a, b); }
    [[gnu::always_inline]] static std::uint32_t madd(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return b3fp::hw::madd(c, a, b); }
    [[gnu::always_inline]] static std::uint32_t msub(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return b3fp::hw::msub(c, a, b); }
    [[gnu::always_inline]] static std::int32_t ftoi(std::uint32_t b, int frac) { return b3fp::hw::ftoi(b, frac); }
    static std::uint32_t vu_div(std::uint32_t n, std::uint32_t d) { return b3fp::hw::vu_div(n, d); }
    static std::uint32_t vu_sqrt(std::uint32_t x) { return b3fp::hw::vu_sqrt(x); }
    static std::uint32_t vu_rsqrt(std::uint32_t n, std::uint32_t d) { return b3fp::hw::vu_rsqrt(n, d); }
};
void kick_hw(void* user, std::uint32_t qa, const std::uint32_t vf5[4]) {   // back in the default environment for the read-back
    b3host::DefaultFloatEnv env;
    kick_packet(*static_cast<KickState*>(user), qa, vf5);
}
// (out of line: no float operation of the program can move ahead of the caller's environment switch)
[[gnu::noinline]] int aot_run_hw(particle_aot::Ctx& c, std::uint32_t* mem, std::uint32_t itop, KickState* ks) {
    return particle_aot::run<AotHw>(c, mem, itop, &kick_hw, ks);
}
#endif
void kick_ref(void* user, std::uint32_t qa, const std::uint32_t vf5[4]) { kick_packet(*static_cast<KickState*>(user), qa, vf5); }
[[gnu::noinline]] int aot_run_ref(particle_aot::Ctx& c, std::uint32_t* mem, std::uint32_t itop, KickState* ks) {
    return particle_aot::run<AotRef>(c, mem, itop, &kick_ref, ks);
}
// b3asset/fx_native.h, B3NATIVE_FX_NEON bit 2: the generated program on the host's floats, round to nearest in the
// default environment
struct AotNative : AotRef {
    using N = fxn::NativeOps;
    [[gnu::always_inline]] static std::uint32_t add(std::uint32_t a, std::uint32_t b) { return N::add(a, b); }
    [[gnu::always_inline]] static std::uint32_t sub(std::uint32_t a, std::uint32_t b) { return N::sub(a, b); }
    [[gnu::always_inline]] static std::uint32_t mul(std::uint32_t a, std::uint32_t b) { return N::mul(a, b); }
    [[gnu::always_inline]] static std::uint32_t madd(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return N::madd(c, a, b); }
    [[gnu::always_inline]] static std::uint32_t msub(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return N::msub(c, a, b); }
    [[gnu::always_inline]] static std::int32_t ftoi(std::uint32_t b, int frac) { return N::ftoi(b, frac); }
    [[gnu::always_inline]] static std::uint32_t itof(std::uint32_t b, int frac) { return N::itof(b, frac); }
    static std::uint32_t vu_div(std::uint32_t n, std::uint32_t d) { return N::vu_div(n, d); }
    static std::uint32_t vu_sqrt(std::uint32_t x) { return N::vu_sqrt(x); }
    static std::uint32_t vu_rsqrt(std::uint32_t n, std::uint32_t d) { return N::vu_rsqrt(n, d); }
};
[[gnu::noinline]] int aot_run_native(particle_aot::Ctx& c, std::uint32_t* mem, std::uint32_t itop, KickState* ks) {
    return particle_aot::run<AotNative>(c, mem, itop, &kick_ref, ks);
}
thread_local bool t_aot_native = false;   // run_aot's batches on AotNative (set around one run by ParticleVu::run)
fxn::Check& particle_check() {
    static fxn::Check c("particles", "pos,st,rgba,-");
    return c;
}

// B3_PARTICLE_AOT: 1 / unset in a native build: the generated program on the float unit (hw: ref's bits); "ref": the
// generated program on ref's operations; 0 (the exact build's default): the interpreter.
enum Engine { kInterp = 0, kAotHw = 1, kAotRef = 2 };   // ParticleVu::run_engine's numbers
int engine_choice() {
    static const int v = [] {
        const char* e = std::getenv("B3_PARTICLE_AOT");
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        const bool on = !(e && *e == '0');
#else
        const bool on = e && *e && *e != '0';
#endif
        if (!on) return int(kInterp);
        if (e && std::strcmp(e, "ref") == 0) return int(kAotRef);
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
        return int(kAotHw);
#else
        return int(kAotRef);
#endif
    }();
    return v;
}
// B3_PARTICLE_AOT_CHECK=<n>: every n-th run made by the interpreter too and the packets compared field by field
int check_every() {
    static const int n = [] { const char* e = std::getenv("B3_PARTICLE_AOT_CHECK"); return e ? std::atoi(e) : 0; }();
    return n;
}
struct AotCheck {
    std::atomic<unsigned long long> runs{0}, checked{0}, packets{0}, verts{0}, bad{0};
    void totals() const {
        std::fprintf(stderr, "[b3live] WP-V2 particle aot check (B3_PARTICLE_AOT %d): %llu runs, %llu checked (%llu packets, %llu vertices), %llu differ\n",
                     engine_choice(), runs.load(), checked.load(), packets.load(), verts.load(), bad.load());
    }
    ~AotCheck() { if (checked.load()) totals(); }
};
AotCheck& aot_check() {
    static AotCheck c;
    return c;
}
bool vert_same(const ParticleVertex& a, const ParticleVertex& b) {
    return std::memcmp(a.pos, b.pos, sizeof a.pos) == 0 && fbits(a.s) == fbits(b.s) && fbits(a.t) == fbits(b.t) &&
           std::memcmp(a.rgba, b.rgba, 4) == 0 && a.adc == b.adc;
}
bool packets_same(const std::vector<ParticlePacket>& x, std::size_t x0, const std::vector<ParticlePacket>& y, std::size_t y0, std::string* why) {
    if (x.size() - x0 != y.size() - y0) { *why = "packet count " + std::to_string(x.size() - x0) + " vs " + std::to_string(y.size() - y0); return false; }
    for (std::size_t k = 0; k < x.size() - x0; ++k) {
        const ParticlePacket &a = x[x0 + k], &b = y[y0 + k];
        if (a.array != b.array || a.bank != b.bank || a.prim != b.prim || a.sprite != b.sprite || a.alpha != b.alpha || a.test != b.test ||
            a.has_alpha != b.has_alpha || a.has_test != b.has_test || a.v.size() != b.v.size()) {
            *why = "packet " + std::to_string(k) + " header";
            return false;
        }
        for (std::size_t i = 0; i < a.v.size(); ++i)
            if (!vert_same(a.v[i], b.v[i])) { *why = "packet " + std::to_string(k) + " vertex " + std::to_string(i); return false; }
    }
    return true;
}

}  // namespace

bool particle_bank_dispatched(const std::uint8_t* head, int bank, bool crash, bool skip_flag, std::uint8_t params_5d) {
    if (params_5d == 0 && skip_flag) return false;
    const std::uint8_t* b = head + (bank == 0 ? 0xE8 : 0x114);
    if (rd32(b + 0x14) == 0 || rd32(b + 0x28) == 0) return false;   // capacity (no bank) / the live mask
    return bank == 0 || crash;
}

bool ParticleVu::load(const std::uint8_t* image, std::size_t bytes, std::string* why) {
    auto p = std::make_shared<Prog>();
    const std::vector<std::uint8_t> v(image, image + bytes);
    if (!p->mp.load_textbin(v, why)) return false;
    if (p->mp.loaded < 0x2F0) { if (why) *why = "particle program too short"; return false; }
    if (p->mp.loaded == particle_aot::kImagePairs) {   // FNV-1a 64 over the pairs, as the generator
        std::uint64_t h = 0xCBF29CE484222325ULL;
        for (std::uint32_t k = 0; k < p->mp.loaded; ++k)
            for (std::uint32_t w : {p->mp.lower[k], p->mp.upper[k]})
                for (int b = 0; b < 4; ++b) { h ^= (w >> (8 * b)) & 0xFFu; h *= 0x100000001B3ULL; }
        p->aot = h == particle_aot::kImageHash;
    }
    prog_ = std::move(p);
    loaded_ = true;
    return true;
}

bool ParticleVu::aot_available() const { return loaded_ && prog_->aot; }

bool ParticleVu::run_engine(int engine, const std::uint8_t cam[kParticleCamBytes], const ParticleArrayIn arrays[kParticleArrays],
                            std::vector<ParticlePacket>& out, ParticleStats* stats, std::string* why, KeepFn keep, void* user,
                            float time_override, float time_add) {
    if (!loaded_) { if (why) *why = "program not loaded"; return false; }
    if (engine == kInterp || !prog_->aot) return run_interp(cam, arrays, out, stats, why, keep, user, time_override, time_add);
    return run_aot(engine == kAotHw, cam, arrays, out, stats, why, keep, user, time_override, time_add);
}

namespace {
// B3_PARTICLE_DUMP=<file>[:<runs>] (default 400 runs): each run's inputs appended (the records as the program reads
// them, after `keep`), for tools/render/b3vucheck_particle_aot.cpp
void dump_run(const std::uint8_t* cam, const ParticleArrayIn* arrays, ParticleVu::KeepFn keep, void* user, float time_override,
              float time_add) {
    static std::atomic<int> left{-1};
    static std::FILE* f = nullptr;
    static const char* spec = std::getenv("B3_PARTICLE_DUMP");
    if (!spec || !*spec) return;
    if (left.load() == -1) {
        std::string path = spec;
        int n = 400;
        if (const auto c = path.rfind(':'); c != std::string::npos && c > 1) { n = std::atoi(path.c_str() + c + 1); path.resize(c); }
        f = std::fopen(path.c_str(), "ab");
        left = f ? n : 0;
    }
    if (left.fetch_sub(1) <= 0) return;
    std::fwrite("B3PD", 1, 4, f);
    std::fwrite(cam, 1, kParticleCamBytes, f);
    std::fwrite(&time_override, 4, 1, f);
    std::fwrite(&time_add, 4, 1, f);
    for (int a = 0; a < kParticleArrays; ++a) {
        const std::uint8_t present = arrays[a].head ? 1 : 0;
        std::fwrite(&present, 1, 1, f);
        if (!present) continue;
        std::fwrite(arrays[a].head, 1, kParticleArrayBytes, f);
        for (int b = 0; b < 2; ++b) {
            const ParticleBankIn& bk = arrays[a].bank[b];
            const std::uint8_t d = bk.dispatch && bk.rec && bk.capacity ? 1 : 0;
            std::fwrite(&d, 1, 1, f);
            if (!d) continue;
            std::fwrite(&bk.capacity, 4, 1, f);
            std::vector<std::uint8_t> r(bk.rec, bk.rec + particle_bank_bytes(bk.capacity));
            if (keep)
                for (std::uint32_t k = 0; k < bk.capacity; ++k) {
                    std::uint32_t tw;
                    std::memcpy(&tw, r.data() + 16 * k + 12, 4);
                    if (bitsf(tw) > -9000.0f && !keep(user, a, b, int(k))) { const std::uint32_t dead = fbits(-9999.0f); std::memcpy(r.data() + 16 * k + 12, &dead, 4); }
                }
            std::fwrite(r.data(), 1, r.size(), f);
        }
    }
    std::fflush(f);
}
}  // namespace

bool ParticleVu::run(const std::uint8_t cam[kParticleCamBytes], const ParticleArrayIn arrays[kParticleArrays], std::vector<ParticlePacket>& out,
                     ParticleStats* stats, std::string* why, KeepFn keep, void* user, float time_override, float time_add) {
    if (!loaded_) { if (why) *why = "program not loaded"; return false; }
    dump_run(cam, arrays, keep, user, time_override, time_add);
    const int eng = prog_->aot ? engine_choice() : int(kInterp);
    if (eng == kInterp) return run_interp(cam, arrays, out, stats, why, keep, user, time_override, time_add);
    const std::size_t first = out.size();
    if (eng == kAotHw && fxn::on(fxn::kParticles)) {
        fxn::Check& k = particle_check();
        const bool check = k.take();
        thread_local std::vector<ParticlePacket> nat;
        nat.clear();
        t_aot_native = true;
        const bool ok = run_aot(true, cam, arrays, check ? nat : out, check ? nullptr : stats, why, keep, user, time_override, time_add);
        t_aot_native = false;
        if (!check) return ok;
        // the check: the float unit's (exact) run into `out` (drawn), the native one above
        const bool ok2 = run_aot(true, cam, arrays, out, stats, why, keep, user, time_override, time_add);
        bool same = ok == ok2 && out.size() - first == nat.size();
        unsigned long long verts = 0;
        for (std::size_t p = 0; same && p < nat.size(); ++p) {
            const ParticlePacket &x = out[first + p], &y = nat[p];
            if (x.array != y.array || x.bank != y.bank || x.prim != y.prim || x.sprite != y.sprite || x.v.size() != y.v.size()) { same = false; break; }
            for (std::size_t i = 0; i < x.v.size(); ++i) {
                const ParticleVertex &a = x.v[i], &b = y.v[i];
                for (int l = 0; l < 3; ++l) k.value(0, fbits(a.pos[l]), fbits(b.pos[l]));
                k.value(1, fbits(a.s), fbits(b.s));
                k.value(1, fbits(a.t), fbits(b.t));
                for (int l = 0; l < 4; ++l) k.value(2, a.rgba[l], b.rgba[l]);   // (bytes: the difference in levels)
                if (a.adc != b.adc) same = false;
            }
            verts += x.v.size();
        }
        k.done(verts, same);
        return ok2;
    }
    const bool ok = run_aot(eng == kAotHw, cam, arrays, out, stats, why, keep, user, time_override, time_add);
    if (const int every = check_every(); every > 0) {
        AotCheck& k = aot_check();
        if (k.runs.fetch_add(1) % static_cast<unsigned long long>(every) == 0) {
            std::vector<ParticlePacket> ref;
            ParticleStats rs;
            std::string rwhy;
            const bool ok2 = run_interp(cam, arrays, ref, &rs, &rwhy, keep, user, time_override, time_add);
            std::string d;
            const bool same = ok == ok2 && (!ok || packets_same(out, first, ref, 0, &d));
            ++k.checked;
            k.packets += ref.size();
            for (const auto& p : ref) k.verts += p.v.size();
            if (!same) {
                if (k.bad.fetch_add(1) < 20)
                    std::fprintf(stderr, "[b3live] WP-V2 particle aot check: run %llu differs (%s; ok %d / %d, %zu / %zu packets)\n",
                                 k.runs.load(), d.c_str(), int(ok), int(ok2), out.size() - first, ref.size());
            }
            if (k.checked.load() % 600 == 0) k.totals();
        }
    }
    return ok;
}

bool ParticleVu::run_aot(bool hw, const std::uint8_t cam[kParticleCamBytes], const ParticleArrayIn arrays[kParticleArrays],
                         std::vector<ParticlePacket>& out, ParticleStats* stats, std::string* why, KeepFn keep, void* user,
                         float time_override, float time_add) {
    // The VIF stream ParticleVu::run_interp sends, as its effect on VU memory: STCYCL 1,1 rows; STCYCL 3,1 (skipping)
    // for the chunk's UNPACKs
    std::unique_ptr<VuMemory> memp(new VuMemory());
    VuMemory& mem = *memp;
    std::uint32_t* M = mem.w;
    particle_aot::Ctx c;
    c.reset();
    KickState ks;
    ks.mem = &mem;
    ks.out = &out;
    ks.stats = stats;
    const std::size_t first = out.size();
    auto call = [&](std::uint32_t itop) {
        if (stats) ++stats->batches;
        int r;
        if (t_aot_native) {   // the default environment, as the caller's
            r = aot_run_native(c, M, itop, &ks);
        } else
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
        if (hw) {
            b3host::Ps2FloatEnv env;
            r = aot_run_hw(c, M, itop, &ks);
        } else
#endif
        {
            (void)hw;
            r = aot_run_ref(c, M, itop, &ks);
        }
        if (r < 0 && ks.ok) { ks.ok = false; ks.err = "particle aot: a jump to an unknown address"; }
        return ks.ok;
    };
    // EndRender 0x254580: MSCALF 0 (the program's set-up pass), then the camera rows 1017..1023
    bool ok = call(0);
    if (ok) {
        std::uint32_t r[7][4];
        camera_rows(cam, r);
        std::memcpy(M + 1017 * 4, r, sizeof r);
    }
    for (int a = 0; a < kParticleArrays && ok; ++a) {
        const ParticleArrayIn& ar = arrays[a];
        if (!ar.head) continue;
        const std::uint8_t* h = ar.head;
        for (int b = 0; b < 2 && ok; ++b) {
            const ParticleBankIn& bk = ar.bank[b];
            if (!bk.dispatch || !bk.rec || bk.capacity == 0) continue;
            ks.cur_array = a;
            ks.cur_bank = b;
            const std::uint8_t* bs = h + (b == 0 ? 0xE8 : 0x114);
            const std::uint32_t cap = bk.capacity, n = (cap + 59) / 60;
            const std::uint8_t* rec16 = bk.rec;
            const std::uint8_t* rec8 = rec16 + std::size_t(cap) * 16;
            const std::uint8_t* rec4 = rec8 + std::size_t(cap) * 8;
            const std::size_t total = particle_bank_bytes(cap);
            for (std::uint32_t i = 0; i < n && ok; ++i) {
                const std::uint32_t cnt = i + 1 < n ? 60 : cap - (n - 1) * 60;
                if (i == 0) {   // chunk 0 and the rows go before the first MSCNT
                    std::uint32_t rows[17][4];
                    array_rows(h, bs, cam, time_override, time_add, rows);
                    std::memcpy(M + 1000 * 4, rows, sizeof rows);
                }
                for (std::uint32_t k = 0; k < cnt; ++k) {
                    std::uint32_t* q = M + 3 * k * 4;
                    std::memcpy(q, rec16 + std::size_t(i) * 0x3C0 + 16 * k, 16);
                    if (keep && bitsf(q[3]) > -9000.0f && !keep(user, a, b, int(i * 60 + k))) q[3] = fbits(-9999.0f);
                }
                const std::uint32_t c1 = (cnt + 1) & ~1u, c2 = (cnt + 3) & ~3u;
                {
                    const std::uint8_t* src = rec8 + std::size_t(i) * 0x1E0;
                    const std::size_t avail = total - std::size_t(cap) * 16 - std::size_t(i) * 0x1E0;
                    for (std::uint32_t k = 0; k < c1; ++k) {
                        std::uint32_t* q = M + (3 * k + 1) * 4;
                        for (int l = 0; l < 4; ++l) {
                            const std::size_t o = std::size_t(k) * 8 + std::size_t(l) * 2;
                            const std::uint32_t lo = o < avail ? src[o] : 0u, hi = o + 1 < avail ? src[o + 1] : 0u;
                            q[l] = std::uint32_t(std::int32_t(std::int16_t(std::uint16_t(lo | (hi << 8)))));
                        }
                    }
                }
                {
                    const std::uint8_t* src = rec4 + std::size_t(i) * 0xF0;
                    const std::size_t avail = total - std::size_t(cap) * 24 - std::size_t(i) * 0xF0;
                    for (std::uint32_t k = 0; k < c2; ++k) {
                        std::uint32_t* q = M + (3 * k + 2) * 4;
                        for (int l = 0; l < 4; ++l) {
                            const std::size_t o = std::size_t(k) * 4 + std::size_t(l);
                            q[l] = o < avail ? src[o] : 0u;
                        }
                    }
                }
                ok = call(cnt | (i + 1 == n ? 0x100u : 0u));   // ITOP, MSCNT
            }
        }
    }
    if (!ok) {
        out.resize(first);
        if (why) *why = ks.err;
        return false;
    }
    return true;
}

bool ParticleVu::run_interp(const std::uint8_t cam[kParticleCamBytes], const ParticleArrayIn arrays[kParticleArrays], std::vector<ParticlePacket>& out,
                            ParticleStats* stats, std::string* why, KeepFn keep, void* user, float time_override, float time_add) {
    const VuMicroprogram& prog = prog_->mp;
    VifInterpreter vif;
    Vu1 vu(vif.mem);
    std::string err;
    bool ok = true;
    KickState ks;
    ks.mem = &vif.mem;
    ks.out = &out;
    ks.stats = stats;
    const std::size_t first = out.size();
    const auto on_xgkick = [&](std::uint32_t qa) {
        kick_packet(ks, qa, vu.vf[5]);
        if (!ks.ok && ok) { ok = false; err = ks.err; }
    };
    const auto on_kick = [&](const VuMemory&, std::uint32_t itop, VifInterpreter::KickKind kind, std::uint32_t pc) {
        if (!ok) return;
        if (stats) ++stats->batches;
        const std::uint32_t start = kind == VifInterpreter::kMscnt ? vu.tpc : pc;
        if (!vu.run(prog, start, 0, itop, on_xgkick, &err)) ok = false;
    };
    auto run_stream = [&](const std::vector<std::uint8_t>& s) {
        std::string e;
        if (!vif.run(s.data(), s.size(), on_kick, &e)) { ok = false; err = "VIF: " + e; }
        return ok;
    };
    // EndRender 0x254580: BASE 0, OFFSET 0xB4, MSCALF 0 (the program's set-up pass), then the camera rows 1017..1023
    {
        std::vector<std::uint8_t> s;
        put32(s, 0x03000000);
        put32(s, 0x020000B4);
        put32(s, 0x15000000);
        put32(s, 0x01000101);
        put32(s, 0x6C0703F9);
        std::uint32_t r[7][4];
        camera_rows(cam, r);
        for (auto& q : r) for (std::uint32_t w : q) put32(s, w);
        if (!run_stream(s)) { if (why) *why = err; return false; }
    }
    for (int a = 0; a < kParticleArrays && ok; ++a) {
        const ParticleArrayIn& ar = arrays[a];
        if (!ar.head) continue;
        const std::uint8_t* h = ar.head;
        for (int b = 0; b < 2 && ok; ++b) {
            const ParticleBankIn& bk = ar.bank[b];
            if (!bk.dispatch || !bk.rec || bk.capacity == 0) continue;
            ks.cur_array = a;
            ks.cur_bank = b;
            const std::uint8_t* bs = h + (b == 0 ? 0xE8 : 0x114);
            const std::uint32_t cap = bk.capacity, n = (cap + 59) / 60;
            // the array's rows 1000..1016 [C DispatchArray 0x254340]
            std::vector<std::uint8_t> st;
            put32(st, 0x01000101);
            put32(st, 0x6C1103E8);
            {
                std::uint32_t rows[17][4];
                array_rows(h, bs, cam, time_override, time_add, rows);
                for (auto& q : rows) for (std::uint32_t w : q) put32(st, w);
            }
            const std::uint8_t* rec16 = bk.rec;
            const std::uint8_t* rec8 = rec16 + std::size_t(cap) * 16;
            const std::uint8_t* rec4 = rec8 + std::size_t(cap) * 8;
            const std::size_t total = particle_bank_bytes(cap);
            for (std::uint32_t i = 0; i < n && ok; ++i) {
                const std::uint32_t cnt = i + 1 < n ? 60 : cap - (n - 1) * 60;
                std::vector<std::uint8_t> s;
                if (i == 0) s = st;   // chunk 0 and the rows go before the first MSCNT
                put32(s, 0x01000103);
                put32(s, 0x6C008000u | (cnt << 16));
                {
                    std::vector<std::uint8_t> r(std::size_t(cnt) * 16);
                    std::memcpy(r.data(), rec16 + std::size_t(i) * 0x3C0, r.size());
                    if (keep)
                        for (std::uint32_t k = 0; k < cnt; ++k) {
                            std::uint32_t tw;
                            std::memcpy(&tw, r.data() + 16 * k + 12, 4);
                            if (bitsf(tw) > -9000.0f && !keep(user, a, b, int(i * 60 + k))) { const std::uint32_t dead = fbits(-9999.0f); std::memcpy(r.data() + 16 * k + 12, &dead, 4); }
                        }
                    s.insert(s.end(), r.begin(), r.end());
                }
                const std::uint32_t c1 = (cnt + 1) & ~1u, c2 = (cnt + 3) & ~3u;
                put32(s, 0x6D008001u | (c1 << 16));
                put_bytes(s, rec8 + std::size_t(i) * 0x1E0, std::size_t(c1) * 8, total - std::size_t(cap) * 16 - std::size_t(i) * 0x1E0);
                put32(s, 0x6E00C002u | (c2 << 16));
                put_bytes(s, rec4 + std::size_t(i) * 0xF0, std::size_t(c2) * 4, total - std::size_t(cap) * 24 - std::size_t(i) * 0xF0);
                put32(s, 0x04000000u | cnt | (i + 1 == n ? 0x100u : 0u));   // ITOP
                put32(s, 0x17000000);                                      // MSCNT
                if (!run_stream(s)) break;
            }
        }
    }
    if (!ok) {
        out.resize(first);
        if (why) *why = err;
        return false;
    }
    if (stats) stats->pairs += vu.stats.pairs;
    return true;
}

}  // namespace b3asset
