#include "b3asset/popcornshade.h"

#include <cmath>
#include <cstring>

#include "b3asset/fx_native.h"
#include "b3host/fenv.h"
#include "b3host/ps2float.h"
#include "b3host/ps2float_hw.h"

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace b3asset {

namespace {
namespace fr = b3fp::ref;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
constexpr u32 kZero = 0, kOne = 0x3F800000u, kHalf = 0x3F000000u;
constexpr u32 k128 = 0x43000000u, kMinus2 = 0xC0000000u;
constexpr u32 kPoint2 = 0x3E4CCCCDu;   // D_004E0E00 = 0.2 [C ELF]

u32 rd32(const std::uint8_t* p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }
u64 rd64(const std::uint8_t* p) { return u64(rd32(p)) | u64(rd32(p + 4)) << 32; }
void put32(std::vector<std::uint8_t>& b, u32 v) { for (int i = 0; i < 4; ++i) b.push_back(std::uint8_t(v >> (8 * i))); }
float bitsf(u32 b) { float f; std::memcpy(&f, &b, 4); return f; }
u32 add0(u32 x) { return fr::add(kZero, x); }   // vaddx.<lane> vf1, vf0, vf2x (CGtV4d::SetX/Y/Z)
u32 mul1(u32 x) { return fr::mul(kOne, x); }    // vmulx.w vf1, vf0, vf2x (SetA)
std::int32_t ftoi(u32 b, int frac) {
    const double v = double(b3fp::flt(fr::clamp(b))) * double(1 << frac);
    if (v >= 2147483647.0) return 0x7FFFFFFF;
    if (v <= -2147483648.0) return std::int32_t(0x80000000u);
    return std::int32_t(v);
}
u32 clip_bits(const u32 c[4]) {
    const float aw = bitsf(fr::clamp(c[3]) & 0x7FFFFFFFu);
    u32 bits = 0;
    for (int l = 0; l < 3; ++l) {
        const float x = bitsf(fr::clamp(c[l]));
        if (x > aw) bits |= 1u << (2 * l);
        if (x < -aw) bits |= 2u << (2 * l);
    }
    return bits;
}
}  // namespace

float PopcornParams::f(int off) const { return bitsf(w[off / 4]); }

PopcornParams popcorn_params_from_guest(const std::uint8_t p[0x50]) {
    PopcornParams s;
    for (int i = 0; i < 20; ++i) s.w[i] = rd32(p + 4 * i);
    return s;
}

PopcornCamera popcorn_camera_from_guest(const std::uint8_t c[0x88]) {
    PopcornCamera k;
    for (int r = 0; r < 4; ++r)
        for (int l = 0; l < 3; ++l) k.view[r][l] = rd32(c + 0x20 + 0x10 * r + 4 * l);
    k.window_x = rd32(c + 0x68);
    k.recip_x = rd32(c + 0x70);
    k.recip_y = rd32(c + 0x74);
    k.near_ = rd32(c + 0x80);
    k.far_ = rd32(c + 0x84);
    return k;
}

// CB3PopcornArray::Render 0x365920 [C asm 0x365A58..0x365DF0].
PopcornVuStatic popcorn_vu_static(const PopcornParams& p, const PopcornCamera& c, u32 g, const u32 scale[4],
                                  const u32 shift[4], const u32 offset[4], u32 now, u32 step) {
    PopcornVuStatic s;
    const u32 far_ = fr::min(c.far_, p.w[0x44 / 4]);                   // min.s
    const u32 dn = fr::sub(far_, c.near_);
    const u32 m2nf = fr::mul(fr::mul(kMinus2, c.near_), far_);
    const u32 npf = fr::add(c.near_, far_);
    const u32 k = fr::fpu_div(kOne, dn);
    const u32 zb = fr::mul(k, m2nf), za = fr::mul(k, npf);
    const u32 zl[4] = {zb, za, far_, far_};                            // row 3's z lane keeps row 2's (one CGtV4d)
    for (int r = 0; r < 4; ++r) {
        s.q[r][0] = add0(c.view[r][0]);
        s.q[r][1] = add0(c.view[r][1]);
        s.q[r][2] = add0(zl[r]);
        s.q[r][3] = mul1(c.view[r][2]);
    }
    for (int l = 0; l < 4; ++l) { s.q[4][l] = scale[l]; s.q[5][l] = shift[l]; s.q[6][l] = offset[l]; }
    s.q[7][0] = add0(kZero);
    s.q[7][1] = add0(g);
    s.q[7][2] = add0(kZero);
    s.q[7][3] = mul1(now);
    s.q[8][0] = add0(c.recip_x);
    s.q[8][1] = add0(c.recip_y);
    s.q[8][2] = add0(fr::mul(p.w[0x10 / 4], fr::add(kPoint2, c.window_x)));
    s.q[8][3] = mul1(p.w[0xC / 4]);
    for (int l = 0; l < 4; ++l) {
        const u32 a = fr::mul(k128, p.w[0x14 / 4 + l]), b = fr::mul(k128, p.w[0x24 / 4 + l]);
        s.q[9][l] = l < 3 ? add0(a) : mul1(a);
        s.q[10][l] = l < 3 ? add0(b) : mul1(b);
        s.q[11][l] = s.q[12][l] = l < 3 ? add0(p.w[0x34 / 4 + l]) : mul1(p.w[0x34 / 4 + l]);
    }
    s.q[13][0] = 0; s.q[13][1] = 0x402B4000u; s.q[13][2] = 0x4124u; s.q[13][3] = 0;
    s.q[14][0] = add0(kZero); s.q[14][1] = add0(kZero); s.q[14][2] = add0(kOne); s.q[14][3] = mul1(kOne);
    s.q[15][0] = s.q[14][0]; s.q[15][1] = add0(kZero); s.q[15][2] = add0(step); s.q[15][3] = s.q[14][3];
    return s;
}

std::vector<PopcornBatch> popcorn_batches(int capacity) {
    std::vector<PopcornBatch> out;
    const int n4 = capacity / 4, nb = (n4 + 19) / 20;
    for (int i = 0; i < nb; ++i) out.push_back({20 * i, i < nb - 1 ? 20 : n4 - (nb - 1) * 20, i == 0});
    return out;
}

bool popcorn_batches_from_chain(const std::uint8_t* c, std::size_t bytes, u32 rec_base, std::vector<PopcornBatch>& out) {
    out.clear();
    const std::size_t nq = bytes / 16;
    if (nq < 1 || rd64(c) != 0x10000000ull || rd64(c + 8) != 0x0500000000000000ull) return false;
    for (std::size_t q = 1; q + 1 < nq; q += 2) {
        const u64 tag = rd64(c + 16 * q), vif = rd64(c + 16 * q + 8);
        const u32 qwc = u32(tag & 0xFFFF), addr = u32(tag >> 32) & ~0x30000000u, base = rec_base & ~0x30000000u;
        if (((tag >> 28) & 7) != 3 || qwc % 9 || u32(vif) != 0x01000101u || u32(vif >> 32) != (0x6C008000u | (qwc << 16)))
            return false;
        if (addr < base || (addr - base) % 0x90) return false;
        const u64 t2 = rd64(c + 16 * (q + 1)), v2 = rd64(c + 16 * (q + 1) + 8);
        const u32 itop = u32(v2), kick = u32(v2 >> 32);
        if ((itop >> 24) != 0x04 || (itop & 0x3FF) != qwc / 9 || (kick != 0x15000000u && kick != 0x17000000u)) return false;
        out.push_back({int((addr - base) / 0x90), int(qwc / 9), kick == 0x15000000u});
        if (t2 == 0x60000000ull) return true;   // ret
        if (t2 != 0x10000000ull) return false;
    }
    return false;
}

u64 popcorn_alpha(const u64 modes[], const PopcornParams& p) { return modes[p.w[0x8 / 4]]; }

// Pairs 0x0000..0x0034 and 0x0035..0x003D [C listing, checked by b3vucheck_popcorn].
PopcornSetup popcorn_setup(const PopcornVuStatic& st) {
    PopcornSetup s;
    const auto& S = st.q;
    for (int r = 0; r < 4; ++r) {
        const u32 h = fr::mul(S[r][3], kHalf);                                       // 0x0005..0x0008 muli.w
        for (int l = 0; l < 2; ++l) {
            const u32 v = fr::sub(S[r][l], h);                                       // 0x000A..0x000D subw.xy
            s.row[r][l] = fr::add(v, v);                                             // 0x0010..0x0013 add.xy
        }
        s.row[r][3] = S[r][3];
    }
    const u32 za = S[1][2];
    s.row[3][2] = fr::add(fr::mul(za, S[3][3]), S[0][2]);                            // 0x000F, 0x0014
    s.row[2][2] = fr::mul(za, S[2][3]);                                              // 0x0015
    s.row[0][2] = fr::mul(za, S[0][3]);                                              // 0x0016
    s.row[1][2] = fr::mul(za, S[1][3]);                                              // 0x0017
    s.half_scale[0] = fr::mul(S[4][0], kHalf);                                       // 0x0009
    s.half_scale[1] = fr::mul(S[4][1], kHalf);
    s.zscale = S[4][2];
    s.shift[0] = fr::add(S[5][0], S[6][0]);                                          // 0x000E
    s.shift[1] = fr::add(S[5][1], S[6][1]);
    s.shift[2] = S[5][2];
    const u32 gw = fr::mul(kOne, S[7][1]);                                           // 0x001E muly.w
    s.grav[0] = fr::mul(S[7][0], kHalf);                                             // 0x0022 muli
    s.grav[1] = fr::mul(S[7][1], kHalf);
    s.grav[2] = fr::mul(S[7][2], kHalf);
    s.grav[3] = fr::mul(gw, kHalf);
    s.now = S[7][3];                                                                 // 0x0035/0x0039 mr32.z
    s.dead = fr::sub(S[7][3], S[8][3]);                                              // 0x003A
    for (int l = 0; l < 2; ++l) s.half_px[l] = fr::mul(fr::mul(S[8][l], S[8][2]), s.half_scale[l]);   // 0x001C, 0x0020
    s.size = S[8][2];
    const u32 q = fr::vu_div(kOne, S[8][3]);                                         // 0x001C div
    for (int l = 0; l < 4; ++l) {
        s.c0[l] = S[9][l];
        s.dc[l] = fr::mul(fr::mul(fr::sub(S[10][l], S[9][l]), q), q);                // 0x001F, 0x0023, 0x0027
    }
    const u32 p = fr::vu_div(kOne, S[2][2]);                                         // 0x0008 ercpr (far')
    for (int l = 0; l < 4; ++l) s.fade[l] = fr::mul(fr::sub(S[11][l], kOne), p);    // 0x0030, 0x0034
    s.st0[0] = S[14][0];
    s.st0[1] = S[14][1];
    s.st_base[0] = fr::sub(S[14][2], S[14][0]);                                      // 0x0013/0x0017/0x001B
    s.st_base[1] = fr::sub(S[14][3], S[14][1]);
    return s;
}

void popcorn_particles(const PopcornSetup& s, const u32* blocks, int nblocks, const u32* stale_p1, std::vector<PopcornParticle>& out) {
    out.clear();
    for (int b = 0; b < nblocks; ++b) {
        const u32* B = blocks + 36 * b;
        for (int j = 0; j < 4; ++j) {
            const u32 ts = B[j];
            const u32 a = fr::sub(ts, s.now);                    // 0x0043 subz: S flag = born before now
            const u32 d = fr::sub(ts, s.dead);                   // 0x0046 subw: S flag = dead
            if (!(a & 0x80000000u) || (d & 0x80000000u)) continue;
            const u32 sq = fr::mul(a, a);
            const u32* P = (b == 0 && j == 1 && stale_p1) ? stale_p1 : B + 4 + 8 * j;
            const u32* V = B + 8 + 8 * j;
            PopcornParticle q;
            q.index = 4 * b + j;
            for (int l = 0; l < 4; ++l) {
                u32 acc = fr::mul(P[l], kOne);                   // mulaw ACC, p, vf00w
                acc = fr::msub(acc, V[l], a);                    // msubax ACC, v, a
                q.pos[l] = fr::madd(acc, s.grav[l], sq);
            }
            q.pos[1] = fr::max(q.pos[1], q.pos[3]);              // 0x004F maxw.y
            q.age2 = fr::add(kZero, sq);                         // 0x005C addx.z (the stored z lane)
            for (int l = 0; l < 4; ++l) q.colour[l] = fr::madd(fr::add(s.c0[l], kZero), s.dc[l], q.age2);   // 0x0095/0x0096
            out.push_back(q);
        }
    }
}

void popcorn_fade(const PopcornSetup& s, u32 depth, u32 out[4]) {
    for (int l = 0; l < 4; ++l) out[l] = fr::madd(fr::add(kOne, kZero), s.fade[l], depth);   // 0x0093/0x0094
}

PopcornStState popcorn_st_start(const PopcornSetup& s) {
    PopcornStState st;
    st.vf21[0] = s.st0[0];
    st.vf21[1] = s.st0[1];
    return st;   // gs = (0, 0): Render's A+D ST
}

float popcorn_view_half_extent(const PopcornSetup& s, float depth) { return bitsf(s.size) * std::sqrt(std::fabs(depth)); }

void popcorn_project(const PopcornSetup& s, const std::vector<PopcornParticle>& parts, PopcornStState& st,
                     std::vector<PopcornSprite>& out, std::vector<int>* culled) {
    out.clear();
    if (culled) culled->clear();
    bool first = true;
    for (const PopcornParticle& q : parts) {
        PopcornSprite sp;
        sp.index = q.index;
        for (int l = 0; l < 4; ++l) {
            u32 acc = fr::mul(s.row[3][l], kOne);                // 0x0054 mulaw ACC, vf31, vf00w
            acc = fr::madd(acc, s.row[0][l], q.pos[0]);
            acc = fr::madd(acc, s.row[1][l], q.pos[1]);
            sp.clip[l] = fr::madd(acc, s.row[2][l], q.pos[2]);
        }
        if (clip_bits(sp.clip)) {                                // 0x005B clipw, 0x005F fcand 0x3F
            if (culled) culled->push_back(q.index);
            continue;
        }
        const u32 d = sp.clip[3];
        const u32 P = fr::vu_div(kOne, d), Q = fr::vu_sqrt(d);  // 0x008E ercpr, sqrt
        u32 fk[4];
        popcorn_fade(s, d, fk);
        for (int l = 0; l < 4; ++l) sp.rgba[l] = ftoi(fr::mul(fk[l], q.colour[l]), 0);   // 0x009A mul, 0x00A3 ftoi0
        u32 c[2][3];
        for (int l = 0; l < 2; ++l) {
            const u32 acc = fr::mul(s.half_scale[l], sp.clip[l]);   // 0x0097 mula.xy
            c[0][l] = fr::msub(acc, s.half_px[l], Q);               // 0x0098 msubq
            c[1][l] = fr::madd(acc, s.half_px[l], Q);               // 0x0099 maddq
        }
        c[0][2] = c[1][2] = fr::add(kZero, s.zscale);               // 0x008A/0x008B addz.z
        for (int k = 0; k < 2; ++k)
            for (int l = 0; l < 3; ++l) sp.xyz[k][l] = u32(ftoi(fr::madd(fr::add(s.shift[l], kZero), c[k][l], P), 4));   // 0x009E..0x00A5
        if (first) {                                             // 0x009B: the prologue's flip
            for (int l = 0; l < 2; ++l) st.vf21[l] = fr::sub(s.st_base[l], st.vf21[l]);
            first = false;
        }
        for (int l = 0; l < 2; ++l) {
            sp.st[0][l] = st.gs[l];                              // corner 0: the GS ST in force (the previous sprite's)
            sp.st[1][l] = st.gs[l] = st.vf21[l];                 // 0x00A3 sq.xyz vf21 (ST before the second XYZF2)
            st.vf21[l] = fr::sub(s.st_base[l], st.vf21[l]);      // 0x00AA / 0x00B9 / 0x00C8, after every store
        }
        out.push_back(sp);
    }
}

// popcorn_particles (stale_p1 nullptr) + popcorn_project's clip test and ST, fused, on ref's operations (RefOps) or the
// float unit's (HwOps: b3fp::hw, ref's bits under b3host::Ps2FloatEnv).
namespace {
struct RefOps {
    static u32 add(u32 a, u32 b) { return fr::add(a, b); }
    static u32 sub(u32 a, u32 b) { return fr::sub(a, b); }
    static u32 mul(u32 a, u32 b) { return fr::mul(a, b); }
    static u32 madd(u32 c, u32 a, u32 b) { return fr::madd(c, a, b); }
    static u32 msub(u32 c, u32 a, u32 b) { return fr::msub(c, a, b); }
};
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
struct HwOps {
    [[gnu::always_inline]] static u32 add(u32 a, u32 b) { return b3fp::hw::add(a, b); }
    [[gnu::always_inline]] static u32 sub(u32 a, u32 b) { return b3fp::hw::sub(a, b); }
    [[gnu::always_inline]] static u32 mul(u32 a, u32 b) { return b3fp::hw::mul(a, b); }
    [[gnu::always_inline]] static u32 madd(u32 c, u32 a, u32 b) { return b3fp::hw::madd(c, a, b); }
    [[gnu::always_inline]] static u32 msub(u32 c, u32 a, u32 b) { return b3fp::hw::msub(c, a, b); }
};
#endif
inline u32 word(const std::uint8_t* p, int k) { u32 v; std::memcpy(&v, p + 4 * k, 4); return v; }   // little-endian hosts

template <class O>
void live_t(const PopcornSetup& s, const std::uint8_t* rec, std::size_t bytes, int capacity, PopcornStState& st, std::vector<PopcornLive>& out) {
    u32 c0z[4];
    for (int l = 0; l < 4; ++l) c0z[l] = O::add(s.c0[l], kZero);
    const int n4 = capacity / 4, nb = (n4 + 19) / 20;   // popcorn_batches
    for (int i = 0; i < nb; ++i) {
        const int first = 20 * i, nblocks = i < nb - 1 ? 20 : n4 - (nb - 1) * 20;
        if (std::size_t(first + nblocks) * 0x90 > bytes) continue;
        const std::uint8_t* B0 = rec + std::size_t(first) * 0x90;
        bool first_sprite = true;   // popcorn_project's per batch
        for (int b = 0; b < nblocks; ++b) {
            const std::uint8_t* B = B0 + std::size_t(b) * 0x90;
            for (int j = 0; j < 4; ++j) {
                const u32 ts = word(B, j);
                const u32 a = O::sub(ts, s.now);
                const u32 d = O::sub(ts, s.dead);
                if (!(a & 0x80000000u) || (d & 0x80000000u)) continue;
                const u32 sq = O::mul(a, a);
                u32 pos[4];
                for (int l = 0; l < 4; ++l) {
                    u32 acc = O::mul(word(B, 4 + 8 * j + l), kOne);
                    acc = O::msub(acc, word(B, 8 + 8 * j + l), a);
                    pos[l] = O::madd(acc, s.grav[l], sq);
                }
                pos[1] = fr::max(pos[1], pos[3]);   // (integer: any environment)
                const u32 age2 = O::add(kZero, sq);
                PopcornLive q;
                q.slot = u32(4 * (first + b) + j);
                for (int l = 0; l < 3; ++l) q.pos[l] = pos[l];
                for (int l = 0; l < 4; ++l) q.colour[l] = O::madd(c0z[l], s.dc[l], age2);
                u32 clip[4];
                for (int l = 0; l < 4; ++l) {
                    u32 acc = O::mul(s.row[3][l], kOne);
                    acc = O::madd(acc, s.row[0][l], pos[0]);
                    acc = O::madd(acc, s.row[1][l], pos[1]);
                    clip[l] = O::madd(acc, s.row[2][l], pos[2]);
                }
                if (clip_bits(clip)) {   // (compares: rounding-independent; clamp flushes what DAZ would)
                    q.st[0][0] = q.st[0][1] = 0;
                    q.st[1][0] = q.st[1][1] = kOne;
                } else {
                    if (first_sprite) {
                        for (int l = 0; l < 2; ++l) st.vf21[l] = O::sub(s.st_base[l], st.vf21[l]);
                        first_sprite = false;
                    }
                    for (int l = 0; l < 2; ++l) {
                        q.st[0][l] = st.gs[l];
                        q.st[1][l] = st.gs[l] = st.vf21[l];
                        st.vf21[l] = O::sub(s.st_base[l], st.vf21[l]);
                    }
                }
                out.push_back(q);
            }
        }
    }
}
template <class O>
void fade_t(const PopcornSetup& s, const u32* depth, std::size_t n, u32* out) {
    const u32 one = O::add(kOne, kZero);
    for (std::size_t i = 0; i < n; ++i)
        for (int l = 0; l < 4; ++l) out[4 * i + l] = O::madd(one, s.fade[l], depth[i]);
}
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
// (out of line: no float operation of theirs can move ahead of the caller's environment switch; the unit is also built
// with -frounding-math, Makefile / vita CMakeLists)
[[gnu::noinline]] void live_hw(const PopcornSetup& s, const std::uint8_t* rec, std::size_t bytes, int capacity, PopcornStState& st,
                               std::vector<PopcornLive>& out) {
    live_t<HwOps>(s, rec, bytes, capacity, st, out);
}
[[gnu::noinline]] void fade_hw(const PopcornSetup& s, const u32* depth, std::size_t n, u32* out) { fade_t<HwOps>(s, depth, n, out); }
#endif

// ---- b3asset/fx_native.h, B3NATIVE_FX_NEON bit 1: the same kernel in the host's floats (round to nearest,
// no environment switch), in the same operation order per lane (the product rounded, then the sum: VMLA / VMLS are not
// fused on ARMv7).
#if defined(__ARM_NEON)
[[gnu::always_inline]] inline float32x4_t ldq(const std::uint8_t* p) { return vreinterpretq_f32_u8(vld1q_u8(p)); }   // any alignment
[[gnu::always_inline]] inline float32x4_t ldw(const u32* p) { return vreinterpretq_f32_u32(vld1q_u32(p)); }
[[gnu::noinline]] void live_native(const PopcornSetup& s, const std::uint8_t* rec, std::size_t bytes, int capacity, PopcornStState& st,
                                   std::vector<PopcornLive>& out) {
    using N = fxn::NativeOps;
    u32 c0z[4];
    for (int l = 0; l < 4; ++l) c0z[l] = N::add(s.c0[l], kZero);
    const float32x4_t grav = ldw(s.grav), vc0 = ldw(c0z), vdc = ldw(s.dc);
    const float32x4_t r0 = ldw(s.row[0]), r1 = ldw(s.row[1]), r2 = ldw(s.row[2]), r3 = ldw(s.row[3]);
    const float32x4_t vnow = vdupq_n_f32(N::f(s.now)), vdead = vdupq_n_f32(N::f(s.dead));
    const int n4 = capacity / 4, nb = (n4 + 19) / 20;   // popcorn_batches
    for (int i = 0; i < nb; ++i) {
        const int first = 20 * i, nblocks = i < nb - 1 ? 20 : n4 - (nb - 1) * 20;
        if (std::size_t(first + nblocks) * 0x90 > bytes) continue;
        const std::uint8_t* B0 = rec + std::size_t(first) * 0x90;
        bool first_sprite = true;
        for (int b = 0; b < nblocks; ++b) {
            const std::uint8_t* B = B0 + std::size_t(b) * 0x90;
            const float32x4_t ts = ldq(B);
            const float32x4_t a = vsubq_f32(ts, vnow), d = vsubq_f32(ts, vdead);
            // born before now (a's sign) and not dead (d's sign clear)
            const uint32x4_t live = vshrq_n_u32(vbicq_u32(vreinterpretq_u32_f32(a), vreinterpretq_u32_f32(d)), 31);
            const uint32x2_t l2 = vorr_u32(vget_low_u32(live), vget_high_u32(live));
            if ((vget_lane_u32(l2, 0) | vget_lane_u32(l2, 1)) == 0) continue;
            alignas(16) float av[4], sqv[4];
            alignas(16) u32 lv[4];
            vst1q_f32(av, a);
            vst1q_f32(sqv, vmulq_f32(a, a));
            vst1q_u32(lv, live);
            for (int j = 0; j < 4; ++j) {
                if (!lv[j]) continue;
                const float32x4_t P = ldq(B + 16 + 32 * j), V = ldq(B + 32 + 32 * j);
                const float32x4_t pv = vmlaq_n_f32(vmlsq_n_f32(P, V, av[j]), grav, sqv[j]);   // p - v a + g a^2
                alignas(16) u32 pos[4];
                vst1q_u32(pos, vreinterpretq_u32_f32(pv));
                pos[1] = fr::max(pos[1], pos[3]);   // (integer)
                PopcornLive q;
                q.slot = u32(4 * (first + b) + j);
                for (int l = 0; l < 3; ++l) q.pos[l] = pos[l];
                vst1q_u32(q.colour, vreinterpretq_u32_f32(vmlaq_n_f32(vc0, vdc, sqv[j])));   // age2 = 0 + a^2 = a^2
                const float px = N::f(pos[0]), py = N::f(pos[1]), pz = N::f(pos[2]);
                alignas(16) u32 clip[4];
                vst1q_u32(clip, vreinterpretq_u32_f32(vmlaq_n_f32(vmlaq_n_f32(vmlaq_n_f32(r3, r0, px), r1, py), r2, pz)));
                if (clip_bits(clip)) {
                    q.st[0][0] = q.st[0][1] = 0;
                    q.st[1][0] = q.st[1][1] = kOne;
                } else {
                    if (first_sprite) {
                        for (int l = 0; l < 2; ++l) st.vf21[l] = N::sub(s.st_base[l], st.vf21[l]);
                        first_sprite = false;
                    }
                    for (int l = 0; l < 2; ++l) {
                        q.st[0][l] = st.gs[l];
                        q.st[1][l] = st.gs[l] = st.vf21[l];
                        st.vf21[l] = N::sub(s.st_base[l], st.vf21[l]);
                    }
                }
                out.push_back(q);
            }
        }
    }
}
[[gnu::noinline]] void fade_native(const PopcornSetup& s, const u32* depth, std::size_t n, u32* out) {
    const float32x4_t one = vdupq_n_f32(1.0f), fade = ldw(s.fade);   // one = 1 + 0
    for (std::size_t i = 0; i < n; ++i) vst1q_u32(out + 4 * i, vreinterpretq_u32_f32(vmlaq_n_f32(one, fade, fxn::NativeOps::f(depth[i]))));
}
#else
[[gnu::noinline]] void live_native(const PopcornSetup& s, const std::uint8_t* rec, std::size_t bytes, int capacity, PopcornStState& st,
                                   std::vector<PopcornLive>& out) {
    live_t<fxn::NativeOps>(s, rec, bytes, capacity, st, out);
}
[[gnu::noinline]] void fade_native(const PopcornSetup& s, const u32* depth, std::size_t n, u32* out) { fade_t<fxn::NativeOps>(s, depth, n, out); }
#endif
fxn::Check& live_check() {
    static fxn::Check c("popcorn", "pos,colour,st,fade");
    return c;
}
}  // namespace

bool popcorn_hw_available() {
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
    return true;
#else
    return false;
#endif
}

static void live_exact(const PopcornSetup& s, const std::uint8_t* rec, std::size_t bytes, int capacity, PopcornStState& st,
                       std::vector<PopcornLive>& out, bool hw);
static void fade_exact(const PopcornSetup& s, const u32* depth, std::size_t n, u32* out, bool hw);
static thread_local bool t_fade_check = false;   // the fade pass after a checked live pass is checked too

void popcorn_live(const PopcornSetup& s, const std::uint8_t* rec, std::size_t bytes, int capacity, PopcornStState& st,
                  std::vector<PopcornLive>& out, bool hw) {
    if (capacity <= 0) return;
    out.reserve(out.size() + std::size_t(capacity));   // every slot at most once: no reallocation inside the kernel
    if (fxn::on(fxn::kPopcorn)) {
        fxn::Check& k = live_check();
        if (!k.take()) {
            live_native(s, rec, bytes, capacity, st, out);
            return;
        }
        // the check: the native kernel on a copy of the ST state, the exact one below into `out` (drawn)
        thread_local std::vector<PopcornLive> nat;
        nat.clear();
        nat.reserve(std::size_t(capacity));
        PopcornStState st2 = st;
        live_native(s, rec, bytes, capacity, st2, nat);
        const std::size_t o0 = out.size();
        live_exact(s, rec, bytes, capacity, st, out, hw);
        const std::size_t n = out.size() - o0;
        bool same = n == nat.size() && std::memcmp(&st, &st2, sizeof st) == 0;
        for (std::size_t i = 0; i < n && i < nat.size(); ++i) {
            const PopcornLive &x = out[o0 + i], &y = nat[i];
            if (x.slot != y.slot) { same = false; break; }
            if (std::memcmp(x.st, y.st, sizeof x.st) != 0) same = false;
            for (int l = 0; l < 3; ++l) k.value(0, x.pos[l], y.pos[l]);
            for (int l = 0; l < 4; ++l) k.value(1, x.colour[l], y.colour[l]);
            for (int c = 0; c < 2; ++c)
                for (int l = 0; l < 2; ++l) k.value(2, x.st[c][l], y.st[c][l]);
        }
        k.done(n, same);
        t_fade_check = true;
        return;
    }
    live_exact(s, rec, bytes, capacity, st, out, hw);
}

static void live_exact(const PopcornSetup& s, const std::uint8_t* rec, std::size_t bytes, int capacity, PopcornStState& st,
                       std::vector<PopcornLive>& out, bool hw) {
    if (capacity <= 0) return;
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
    if (hw) {
        b3host::Ps2FloatEnv env;
        live_hw(s, rec, bytes, capacity, st, out);
        return;
    }
#endif
    (void)hw;
    live_t<RefOps>(s, rec, bytes, capacity, st, out);
}

void popcorn_fade_n(const PopcornSetup& s, const u32* depth, std::size_t n, u32* out, bool hw) {
    if (fxn::on(fxn::kPopcorn)) {   // L60 WP-3 (checked right after a checked popcorn_live on this thread)
        fxn::Check& k = live_check();
        if (!t_fade_check) {
            fade_native(s, depth, n, out);
            return;
        }
        t_fade_check = false;
        thread_local std::vector<u32> nat;
        nat.resize(4 * n);
        fade_native(s, depth, n, nat.data());
        fade_exact(s, depth, n, out, hw);
        for (std::size_t i = 0; i < 4 * n; ++i) k.value(3, out[i], nat[i]);
        return;
    }
    fade_exact(s, depth, n, out, hw);
}

static void fade_exact(const PopcornSetup& s, const u32* depth, std::size_t n, u32* out, bool hw) {
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
    if (hw) {
        b3host::Ps2FloatEnv env;
        fade_hw(s, depth, n, out);
        return;
    }
#endif
    (void)hw;
    fade_t<RefOps>(s, depth, n, out);
}

std::vector<std::uint8_t> popcorn_vif_static(const PopcornVuStatic& st) {
    std::vector<std::uint8_t> b;
    put32(b, 0x01000101);   // STCYCL 1,1
    put32(b, 0x6C1003F0);   // UNPACK V4-32 x 16 -> 1008
    for (const auto& q : st.q)
        for (u32 w : q) put32(b, w);
    put32(b, 0x03000000);   // BASE 0
    put32(b, 0x020000B4);   // OFFSET 0xB4
    return b;
}

std::vector<std::uint8_t> popcorn_vif_batch(const PopcornBatch& s, const u32* blocks) {
    std::vector<std::uint8_t> b;
    const u32 n = u32(9 * s.blocks);
    put32(b, 0x01000101);
    put32(b, 0x6C008000u | (n << 16));
    for (u32 i = 0; i < 4 * n; ++i) put32(b, blocks[i]);
    put32(b, 0x04000000u | u32(s.blocks));
    put32(b, s.mscalf ? 0x15000000u : 0x17000000u);
    return b;
}

}  // namespace b3asset
