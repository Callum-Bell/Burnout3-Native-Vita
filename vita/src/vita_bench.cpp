// On-device micro-benchmarks (the plan's "bench" item). The bit-exact PS2 float model (b3host/ps2float_ref.h) against host
// floats, and a NEON version of its add / sub / mul that keeps every step in the NEON register file (the Cortex-A9 stalls on
// each VFP -> core register move). The NEON version is checked bit for bit on random and edge encodings before it is timed.
#include "b3host/ps2float.h"
#include "b3host/fenv.h"
#include "b3host/ps2float_hw.h"
#include "vu0_aot_rt.h"
#include "vita_bench_call.h"   // the nested-call bench (section 4b)

#include <arm_neon.h>
#include <psp2/kernel/processmgr.h>

#include <psp2/kernel/threadmgr.h>

#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

namespace b3native { int mpeg2_selftest(unsigned seed, int iters); }   // src/native/mpeg2_decoder.cpp

namespace b3vita {

namespace {

std::uint64_t now_us() { return sceKernelGetProcessTimeWide(); }

// ---- the NEON candidate (same results as b3fp::ref; see ps2float_ref.h for the model) ----
inline float clamp_n(float a) {
    const uint32x2_t u = vreinterpret_u32_f32(vdup_n_f32(a));
    const uint32x2_t e = vand_u32(u, vdup_n_u32(b3fp::kExp));
    const uint32x2_t s = vand_u32(u, vdup_n_u32(b3fp::kSign));
    uint32x2_t r = vbsl_u32(vceq_u32(e, vdup_n_u32(0)), s, u);
    r = vbsl_u32(vceq_u32(e, vdup_n_u32(b3fp::kExp)), vorr_u32(s, vdup_n_u32(b3fp::kFmax)), r);
    return vget_lane_f32(vreinterpret_f32_u32(r), 0);
}
inline float chop_n(double x) {
    // the reference's 32-bit form (ps2float_ref.h) in NEON lanes: lane 0 of (bits >> 29) is (hi << 3) | (lo >> 29), and
    // ((mh - 0x38000000) << 3) | (lo >> 29) is that + 0x40000000 mod 2^32 (the sign bit lands in lane 1)
    uint64x1_t q;
    __asm__("" : "=w"(q) : "0"(x));   // the double's bits, in place (no instruction)
    const uint32x2_t v = vadd_u32(vreinterpret_u32_u64(vshr_n_u64(q, 29)), vdup_n_u32(0x40000000u));
    const uint32x2_t hi = vdup_lane_u32(vreinterpret_u32_u64(q), 1);
    const uint32x2_t mh = vand_u32(hi, vdup_n_u32(0x7FFFFFFFu));
    uint32x2_t r = vbsl_u32(vcge_u32(mh, vdup_n_u32(0x47F00000u)), vdup_n_u32(b3fp::kFmax), v);
    r = vbic_u32(r, vclt_u32(mh, vdup_n_u32(0x38100000u)));
    r = vorr_u32(r, vand_u32(hi, vdup_n_u32(b3fp::kSign)));
    return vget_lane_f32(vreinterpret_f32_u32(r), 0);
}
inline float add_n(float a, float b) { return chop_n(double(clamp_n(a)) + double(clamp_n(b))); }
inline float sub_n(float a, float b) { return chop_n(double(clamp_n(a)) - double(clamp_n(b))); }
inline float mul_n(float a, float b) { return chop_n(double(clamp_n(a)) * double(clamp_n(b))); }

// four lanes (the VU0 ops): clamps in one go, four binary64 results chopped two to a Q register
inline uint32x4_t clamp4(uint32x4_t u) {
    const uint32x4_t e = vandq_u32(u, vdupq_n_u32(b3fp::kExp));
    const uint32x4_t s = vandq_u32(u, vdupq_n_u32(b3fp::kSign));
    uint32x4_t r = vbslq_u32(vceqq_u32(e, vdupq_n_u32(0)), s, u);
    return vbslq_u32(vceqq_u32(e, vdupq_n_u32(b3fp::kExp)), vorrq_u32(s, vdupq_n_u32(b3fp::kFmax)), r);
}
inline uint64x1_t dbits(double x) { uint64x1_t q; __asm__("" : "=w"(q) : "0"(x)); return q; }
inline uint32x4_t chop4(double r0, double r1, double r2, double r3) {
    const uint64x2_t lo = vcombine_u64(dbits(r0), dbits(r1)), hi = vcombine_u64(dbits(r2), dbits(r3));
    const uint32x4x2_t sh = vuzpq_u32(vreinterpretq_u32_u64(vshrq_n_u64(lo, 29)), vreinterpretq_u32_u64(vshrq_n_u64(hi, 29)));
    const uint32x4x2_t w = vuzpq_u32(vreinterpretq_u32_u64(lo), vreinterpretq_u32_u64(hi));
    const uint32x4_t v = vaddq_u32(sh.val[0], vdupq_n_u32(0x40000000u));
    const uint32x4_t h = w.val[1];
    const uint32x4_t mh = vandq_u32(h, vdupq_n_u32(0x7FFFFFFFu));
    uint32x4_t r = vbslq_u32(vcgeq_u32(mh, vdupq_n_u32(0x47F00000u)), vdupq_n_u32(b3fp::kFmax), v);
    r = vbicq_u32(r, vcltq_u32(mh, vdupq_n_u32(0x38100000u)));
    return vorrq_u32(r, vandq_u32(h, vdupq_n_u32(b3fp::kSign)));
}
template <class Op> inline uint32x4_t fmac4(uint32x4_t a, uint32x4_t b, Op op) {
    const float32x4_t x = vreinterpretq_f32_u32(clamp4(a)), y = vreinterpretq_f32_u32(clamp4(b));
    return chop4(op(double(vgetq_lane_f32(x, 0)), double(vgetq_lane_f32(y, 0))),
                 op(double(vgetq_lane_f32(x, 1)), double(vgetq_lane_f32(y, 1))),
                 op(double(vgetq_lane_f32(x, 2)), double(vgetq_lane_f32(y, 2))),
                 op(double(vgetq_lane_f32(x, 3)), double(vgetq_lane_f32(y, 3))));
}
inline uint32x4_t add4(uint32x4_t a, uint32x4_t b) { return fmac4(a, b, [](double p, double q) { return p + q; }); }
inline uint32x4_t sub4(uint32x4_t a, uint32x4_t b) { return fmac4(a, b, [](double p, double q) { return p - q; }); }
inline uint32x4_t mul4(uint32x4_t a, uint32x4_t b) { return fmac4(a, b, [](double p, double q) { return p * q; }); }
inline uint32x4_t madd4(uint32x4_t acc, uint32x4_t a, uint32x4_t b) { return add4(acc, mul4(a, b)); }

// TLS: VitaSDK's GCC emulates thread_local (__emutls_get_address on every access); a call per access as in the game
thread_local unsigned t_bench_tls = 0;
unsigned g_bench_plain = 0;
__attribute__((noinline)) void bump_tls() { ++t_bench_tls; }
__attribute__((noinline)) void bump_plain() { ++g_bench_plain; __asm__ volatile("" ::: "memory"); }

// TLS keys: the per-thread slots sceKernelGetTLSAddr gives (VitaSDK's newlib uses key 0x89); TPIDRURO = the thread's
// TLS area as the kernel sets it
inline std::uintptr_t tpidruro() { std::uintptr_t v; __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(v)); return v; }
void tls_probe(const char* who) {
    const std::uintptr_t tp = tpidruro();
    std::printf("[bench] tls %s: TPIDRURO %08X;", who, unsigned(tp));
    for (int k : {0x00, 0x01, 0x80, 0x88, 0x89, 0x8A, 0x8B, 0x8C, 0xFF}) {
        const auto* a = static_cast<const std::uint32_t*>(sceKernelGetTLSAddr(k));
        std::printf(" %02X@%+d=%08X", k, int(reinterpret_cast<std::uintptr_t>(a) - tp), a ? unsigned(*a) : 0u);
    }
    std::printf("\n");
}
__attribute__((noinline)) void* tls_addr_call(int k) { return sceKernelGetTLSAddr(k); }

std::uint32_t g_x = 0x12345678u;
std::uint32_t rnd();
std::uint32_t rnd_enc();

// The VU0 programs' float operations (b3fp::hw, ps2float_hw.h) against the reference. hw runs under the PS2 float
// environment (set by the caller; hw_batch is reached through a pointer so nothing moves across the mode switch); ref
// runs outside it (it stages in binary64 at round to nearest).
constexpr int kHwBatch = 1 << 16;
std::uint32_t g_hw_in[3 * kHwBatch], g_hw_out[5 * kHwBatch];
[[gnu::noinline]] void hw_batch(int n) {
    for (int i = 0; i < n; ++i) {
        const std::uint32_t a = g_hw_in[3 * i], b = g_hw_in[3 * i + 1], c = g_hw_in[3 * i + 2];
        std::uint32_t* o = g_hw_out + 5 * i;
        o[0] = b3fp::hw::add(a, b);
        o[1] = b3fp::hw::sub(a, b);
        o[2] = b3fp::hw::mul(a, b);
        o[3] = b3fp::hw::madd(c, a, b);
        o[4] = b3fp::hw::msub(c, a, b);
    }
}
struct HwCheck { std::uint64_t n, bad[5]; };
// mode 0: random encodings; 1: the accumulator's exponent around the product's (ea + eb - 127 .. + 1) +-32, over the
// whole range, where madd / msub decide the far-apart test from the operands (product_near); 2: edge exponents (0, 1,
// 254, 255) and edge mantissas mixed in, the accumulator around the product's exponent or the second operand around
// the first's (the fast tests' borders)
std::uint32_t edge_exp() {
    static const std::uint32_t e[] = {0, 1, 2, 253, 254, 255};
    const std::uint32_t k = rnd() % 8;
    return k == 0 ? e[rnd() % 6] : k == 1 ? 100 + rnd() % 55 : rnd() % 256;
}
std::uint32_t edge_enc(std::uint32_t e) {
    const std::uint32_t k = rnd() % 6;
    return (rnd() & 0x80000000u) | (e << 23) | (k == 0 ? 0u : k == 1 ? 0x7FFFFFu : rnd() & 0x7FFFFFu);
}
void check_hw(HwCheck& r, int mode) {
    const bool structured = mode == 1;
    void (*volatile fn)(int) = hw_batch;
    for (int round = 0; round < 32; ++round) {
        for (int i = 0; i < kHwBatch; ++i) {
            std::uint32_t* in = g_hw_in + 3 * i;
            if (mode == 2) {
                std::uint32_t ea = edge_exp(), eb = edge_exp(), ec = edge_exp();
                if (i & 1) { const int e = int(ea + eb) - 127 + int(rnd() % 67) - 33; ec = e < 0 ? 0 : e > 255 ? 255 : std::uint32_t(e); }
                else if (i & 2) { const int e = int(ea) + int(rnd() % 67) - 33; eb = e < 0 ? 0 : e > 255 ? 255 : std::uint32_t(e); }
                in[0] = edge_enc(ea);
                in[1] = edge_enc(eb);
                in[2] = edge_enc(ec);
                continue;
            }
            if (!structured) {
                in[0] = rnd_enc();
                in[1] = rnd_enc();
                in[2] = rnd_enc();
                continue;
            }
            const std::uint32_t ea = 1 + rnd() % 254, eb = 1 + rnd() % 254;
            const int e0 = int(ea + eb) - 127;
            int ex = e0 + int(rnd() % 65) - 32;
            if (ex < 0) ex = 0;
            if (ex > 255) ex = 255;
            in[0] = (rnd() & 0x807FFFFFu) | (ea << 23);
            in[1] = (rnd() & 0x807FFFFFu) | (eb << 23);
            in[2] = (rnd() & 0x807FFFFFu) | (std::uint32_t(ex) << 23);
        }
        {
            b3host::Ps2FloatEnv env;
            fn(kHwBatch);
        }
        for (int i = 0; i < kHwBatch; ++i) {
            const std::uint32_t a = g_hw_in[3 * i], b = g_hw_in[3 * i + 1], c = g_hw_in[3 * i + 2];
            const std::uint32_t f[5] = {b3fp::ref::add(a, b), b3fp::ref::sub(a, b), b3fp::ref::mul(a, b), b3fp::ref::madd(c, a, b),
                                        b3fp::ref::msub(c, a, b)};
            for (int k = 0; k < 5; ++k)
                if (g_hw_out[5 * i + k] != f[k] && r.bad[k]++ < 3)
                    std::printf("[bench] hw op %d %08X %08X %08X: hw %08X ref %08X\n", k, a, b, c, g_hw_out[5 * i + k], f[k]);
            ++r.n;
        }
    }
}

// four generated pairs, as in gen/native/vu0/vu0_aot_gen.cpp (run_004787D0 P292-P295), in a loop
namespace va = b3native::vu0aot;
[[gnu::noinline]] void pairs_loop(va::Core& c, std::uint32_t* data, int n) {
    namespace fr = b3fp::vufast;
    using va::lane_mac;
    va::Rt rt(c, data);
    for (int i = 0; i < n; ++i) {
        {
            rt.commit();
            const std::uint32_t u0 = fr::msub(c.acc[0], c.vf[9][0], c.vf[5][0]);
            const std::uint32_t u1 = fr::msub(c.acc[1], c.vf[9][1], c.vf[5][0]);
            const std::uint32_t u2 = fr::msub(c.acc[2], c.vf[9][2], c.vf[5][0]);
            const std::uint32_t u3 = fr::msub(c.acc[3], c.vf[9][3], c.vf[5][0]);
            {
                const std::uint16_t lv = static_cast<std::uint16_t>(c.vi[5] | c.vi[3]);
                rt.write_vi(5, lv, true);
            }
            c.acc[0] = u0;
            c.acc[1] = u1;
            c.acc[2] = u2;
            c.acc[3] = u3;
            rt.push_flags(lane_mac(u0, 0) | lane_mac(u1, 1) | lane_mac(u2, 2) | lane_mac(u3, 3));
            ++rt.now;
        }
        {
            rt.commit();
            const std::uint32_t u0 = fr::msub(c.acc[0], c.vf[10][0], c.vf[5][1]);
            const std::uint32_t u1 = fr::msub(c.acc[1], c.vf[10][1], c.vf[5][1]);
            const std::uint32_t u2 = fr::msub(c.acc[2], c.vf[10][2], c.vf[5][1]);
            const std::uint32_t u3 = fr::msub(c.acc[3], c.vf[10][3], c.vf[5][1]);
            c.acc[0] = u0;
            c.acc[1] = u1;
            c.acc[2] = u2;
            c.acc[3] = u3;
            rt.push_flags(lane_mac(u0, 0) | lane_mac(u1, 1) | lane_mac(u2, 2) | lane_mac(u3, 3));
            ++rt.now;
        }
        {
            rt.commit();
            const std::uint32_t u0 = fr::msub(c.acc[0], c.vf[11][0], c.vf[5][2]);
            const std::uint32_t u1 = fr::msub(c.acc[1], c.vf[11][1], c.vf[5][2]);
            const std::uint32_t u2 = fr::msub(c.acc[2], c.vf[11][2], c.vf[5][2]);
            const std::uint32_t u3 = fr::msub(c.acc[3], c.vf[11][3], c.vf[5][2]);
            {
                const std::uint16_t lv = static_cast<std::uint16_t>(c.mac & c.vi[2]);
                rt.write_vi(3, lv, false);
            }
            rt.push_flags(lane_mac(u0, 0) | lane_mac(u1, 1) | lane_mac(u2, 2) | lane_mac(u3, 3));
            ++rt.now;
        }
        {
            rt.commit();
            const std::uint32_t u0 = fr::mul(c.vf[12][0], c.vf[0][3]);
            const std::uint32_t u1 = fr::mul(c.vf[12][1], c.vf[0][3]);
            const std::uint32_t u2 = fr::mul(c.vf[12][2], c.vf[0][3]);
            const std::uint32_t u3 = fr::mul(c.vf[12][3], c.vf[0][3]);
            {
                const std::uint16_t lv = static_cast<std::uint16_t>(c.vi[4] & c.vi[3]);
                rt.write_vi(4, lv, true);
            }
            c.acc[0] = u0;
            c.acc[1] = u1;
            c.acc[2] = u2;
            c.acc[3] = u3;
            rt.push_flags(lane_mac(u0, 0) | lane_mac(u1, 1) | lane_mac(u2, 2) | lane_mac(u3, 3));
            ++rt.now;
        }
    }
    rt.finish();
}
double time_pairs(std::uint32_t* check) {
    static va::Core c;
    static std::uint32_t data[1024];
    for (int r = 1; r < 32; ++r)
        for (int l = 0; l < 4; ++l) c.vf[r][l] = 0x3F000000u | (rnd() & 0x80FFFFFFu);   // 0.5 .. 2, either sign
    for (int l = 0; l < 4; ++l) c.acc[l] = 0x3F800000u;
    c.vi[2] = 0xFF; c.vi[3] = 1; c.vi[4] = 3; c.vi[5] = 2;
    void (*volatile fn)(va::Core&, std::uint32_t*, int) = pairs_loop;
    const int n = 1 << 17;
    std::uint64_t t0, t1;
    {
        b3host::Ps2FloatEnv env;
        t0 = now_us();
        fn(c, data, n);
        t1 = now_us();
    }
    *check = c.acc[0] ^ c.acc[1] ^ c.mac ^ c.vi[3] ^ c.vi[5];
    return double(t1 - t0) * 1000.0 / (4.0 * n);
}

std::uint32_t rnd() { g_x ^= g_x << 13; g_x ^= g_x >> 17; g_x ^= g_x << 5; return g_x; }

// random encodings, a share of them with the exponents the model treats specially (0, 255, near the chop's edges)
std::uint32_t rnd_enc() {
    const std::uint32_t r = rnd(), k = rnd() & 31;
    static const std::uint32_t exps[] = {0, 1, 2, 0xFE, 0xFF, 0x7F, 0x80, 0x40, 0xC0};
    if (k < 9) return (r & 0x807FFFFFu) | (exps[k] << 23);
    if (k < 12) return r & 0x807FFFFFu;            // zeros / denormals
    if (k < 14) return (r & 0x80000000u) | 0x7F7FFFFFu | (k & 1 ? 0x00800000u : 0);   // Fmax, Inf
    return r;
}

template <class F>
double time_chain(const char* what, const std::vector<float>& xs, int reps, F op) {
    float acc = 1.0f;
    const std::uint64_t t0 = now_us();
    for (int r = 0; r < reps; ++r)
        for (float x : xs) acc = op(acc, x);
    const std::uint64_t t1 = now_us();
    const double ns = double(t1 - t0) * 1000.0 / (double(reps) * double(xs.size()));
    std::printf("[bench] %-28s %7.2f ns/op  (%.1f cycles at 444 MHz; acc %08X)\n", what, ns, ns * 0.444,
                b3fp::bits(acc));
    return ns;
}

}  // namespace

int run_bench() {
    std::printf("[bench] float model micro-benchmarks\n");
    // 1. the NEON candidate against the reference
    std::uint64_t bad[3] = {}, n = 0;
    for (int i = 0; i < 4000000; ++i) {
        const std::uint32_t a = rnd_enc(), b = rnd_enc();
        const float fa = b3fp::flt(a), fb = b3fp::flt(b);
        const std::uint32_t r0 = b3fp::ref::add(a, b), r1 = b3fp::ref::sub(a, b), r2 = b3fp::ref::mul(a, b);
        if (b3fp::bits(add_n(fa, fb)) != r0 && bad[0]++ < 5) std::printf("[bench] add %08X %08X: ref %08X neon %08X\n", a, b, r0, b3fp::bits(add_n(fa, fb)));
        if (b3fp::bits(sub_n(fa, fb)) != r1 && bad[1]++ < 5) std::printf("[bench] sub %08X %08X: ref %08X neon %08X\n", a, b, r1, b3fp::bits(sub_n(fa, fb)));
        if (b3fp::bits(mul_n(fa, fb)) != r2 && bad[2]++ < 5) std::printf("[bench] mul %08X %08X: ref %08X neon %08X\n", a, b, r2, b3fp::bits(mul_n(fa, fb)));
        ++n;
    }
    std::printf("[bench] neon vs ref: %llu pairs; add %llu, sub %llu, mul %llu differ\n", static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(bad[0]), static_cast<unsigned long long>(bad[1]), static_cast<unsigned long long>(bad[2]));

    // 1b. the four-lane versions against the reference lane by lane
    std::uint64_t bad4[4] = {}, n4 = 0;
    for (int i = 0; i < 1000000; ++i) {
        std::uint32_t a[4], b[4], c[4], o[4][4];
        for (int l = 0; l < 4; ++l) { a[l] = rnd_enc(); b[l] = rnd_enc(); c[l] = rnd_enc(); }
        const uint32x4_t va = vld1q_u32(a), vb = vld1q_u32(b), vc = vld1q_u32(c);
        vst1q_u32(o[0], add4(va, vb));
        vst1q_u32(o[1], sub4(va, vb));
        vst1q_u32(o[2], mul4(va, vb));
        vst1q_u32(o[3], madd4(vc, va, vb));
        for (int l = 0; l < 4; ++l) {
            const std::uint32_t ref[4] = {b3fp::ref::add(a[l], b[l]), b3fp::ref::sub(a[l], b[l]), b3fp::ref::mul(a[l], b[l]),
                                          b3fp::ref::madd(c[l], a[l], b[l])};
            for (int k = 0; k < 4; ++k)
                if (o[k][l] != ref[k] && bad4[k]++ < 5)
                    std::printf("[bench] op4 %d lane %d %08X %08X %08X: ref %08X neon %08X\n", k, l, a[l], b[l], c[l], ref[k], o[k][l]);
        }
        ++n4;
    }
    std::printf("[bench] neon4 vs ref: %llu vectors; add %llu, sub %llu, mul %llu, madd %llu differ\n", static_cast<unsigned long long>(n4),
                static_cast<unsigned long long>(bad4[0]), static_cast<unsigned long long>(bad4[1]),
                static_cast<unsigned long long>(bad4[2]), static_cast<unsigned long long>(bad4[3]));

    // 2. dependent chains (each op waits for the last: latency, as in the game's serial float code)
    std::vector<float> xs(4096);
    for (float& x : xs) x = 0.5f + float(rnd() & 0xFFFF) / 131072.0f;   // ordinary values near 1
    const int reps = 2000;
    time_chain("host float add", xs, reps, [](float a, float b) { return a + b; });
    time_chain("host float mul", xs, reps, [](float a, float b) { return a * b; });
    time_chain("ref add (bit-exact, core)", xs, reps, [](float a, float b) { return b3fp::flt(b3fp::ref::add(b3fp::bits(a), b3fp::bits(b))); });
    time_chain("ref mul (bit-exact, core)", xs, reps, [](float a, float b) { return b3fp::flt(b3fp::ref::mul(b3fp::bits(a), b3fp::bits(b))); });
    time_chain("b3fp::add (game entry)", xs, reps, [](float a, float b) { return b3fp::add(a, b); });
    time_chain("b3fp::mul (game entry)", xs, reps, [](float a, float b) { return b3fp::mul(a, b); });
    time_chain("neon add (bit-exact)", xs, reps, [](float a, float b) { return add_n(a, b); });
    time_chain("neon mul (bit-exact)", xs, reps, [](float a, float b) { return mul_n(a, b); });
    // 3. vector madd chains: the game's b3vu::madd<XYZW> against the NEON one (a vector's four lanes a step)
    {
        std::vector<b3vu::Q> qs(1024);
        for (auto& q : qs) q = b3vu::make(0.5f + float(rnd() & 0xFFFF) / 131072.0f, 0.25f, 0.75f, 1.0f);
        const b3vu::Q k = b3vu::make(0.999f, 0.5f, 0.25f, 1.0f);
        b3vu::Q acc = b3vu::make(1, 1, 1, 1);
        std::uint64_t t0 = now_us();
        for (int r = 0; r < 2000; ++r)
            for (const auto& q : qs) acc = b3vu::madd<b3vu::XYZW>(acc, acc, q, k);
        std::uint64_t t1 = now_us();
        std::printf("[bench] %-28s %7.2f ns/op  (acc.x %08X)\n", "b3vu::madd<XYZW> (game)", double(t1 - t0) * 1000.0 / (2000.0 * 1024.0), acc.w[0]);
        uint32x4_t a4 = vdupq_n_u32(0x3F800000u);
        const uint32x4_t k4 = vld1q_u32(k.w);
        t0 = now_us();
        for (int r = 0; r < 2000; ++r)
            for (const auto& q : qs) a4 = madd4(a4, vld1q_u32(q.w), k4);
        t1 = now_us();
        std::printf("[bench] %-28s %7.2f ns/op  (acc.x %08X)\n", "neon madd4 (bit-exact)", double(t1 - t0) * 1000.0 / (2000.0 * 1024.0), vgetq_lane_u32(a4, 0));
    }
    // 4. thread_local access cost
    {
        const int N = 4000000;
        std::uint64_t t0 = now_us();
        for (int i = 0; i < N; ++i) bump_plain();
        std::uint64_t t1 = now_us();
        for (int i = 0; i < N; ++i) bump_tls();
        std::uint64_t t2 = now_us();
        std::printf("[bench] call + global increment     %7.2f ns\n", double(t1 - t0) * 1000.0 / N);
        std::printf("[bench] call + thread_local increment %5.2f ns (%u)\n", double(t2 - t1) * 1000.0 / N, t_bench_tls);
    }
    // 4b. one nested call by kind, and a ptr_arg window (vita_bench_call.h)
    callbench::run(now_us);
    // 5. TLS key slots: main thread, a new thread (marks keys 0x8B and 0x8C: callpath's HostThread slot), then another
    // thread after that one ended (both must read 0 again)
    {
        tls_probe("main");
        std::thread([] {
            tls_probe("thread A");
            *static_cast<std::uint32_t*>(sceKernelGetTLSAddr(0x8B)) = 0xB3B3B3B3u;
            auto* s8c = static_cast<std::uint32_t*>(sceKernelGetTLSAddr(0x8C));
            const std::uint32_t own = *s8c;   // whatever it holds (b3host::HostThread once the call path uses it), put back
            *s8c = 0xB3B3B3B3u;
            tls_probe("thread A, 0x8B and 0x8C set");
            *s8c = own;
        }).join();
        std::thread([] { tls_probe("thread B (after A)"); }).join();
        const int N = 2000000;
        std::uint64_t t0 = now_us();
        std::uintptr_t sum = 0;
        for (int i = 0; i < N; ++i) sum += reinterpret_cast<std::uintptr_t>(tls_addr_call(0x8B));
        std::uint64_t t1 = now_us();
        for (int i = 0; i < N; ++i) { sum += tpidruro(); __asm__ volatile("" ::: "memory"); }
        std::uint64_t t2 = now_us();
        std::printf("[bench] sceKernelGetTLSAddr call %.2f ns; TPIDRURO read %.2f ns (%u)\n", double(t1 - t0) * 1000.0 / N,
                    double(t2 - t1) * 1000.0 / N, unsigned(sum & 1));
    }
    // 6. the VU0 float path (b3fp::hw under Ps2FloatEnv) against the reference
    std::uint64_t hw_bad = 0;
    {
        HwCheck r{};
        check_hw(r, 0);
        check_hw(r, 1);
        check_hw(r, 2);
        std::printf("[bench] hw vs ref (Ps2FloatEnv): %llu triples; add %llu, sub %llu, mul %llu, madd %llu, msub %llu differ\n",
                    static_cast<unsigned long long>(r.n), static_cast<unsigned long long>(r.bad[0]), static_cast<unsigned long long>(r.bad[1]),
                    static_cast<unsigned long long>(r.bad[2]), static_cast<unsigned long long>(r.bad[3]), static_cast<unsigned long long>(r.bad[4]));
        for (std::uint64_t b : r.bad) hw_bad += b;
    }
    // 7. VU0 cost: the five hw operations, then four generated pairs (run_004787D0's P292-P295, the race's hottest program)
    // through the real runtime (vu0_aot_rt.h), ns a pair
    {
        for (int i = 0; i < kHwBatch; ++i) {   // normal operands near 1, the usual case
            g_hw_in[3 * i] = 0x3F000000u | (rnd() & 0x00FFFFFFu);
            g_hw_in[3 * i + 1] = 0x3F000000u | (rnd() & 0x00FFFFFFu);
            g_hw_in[3 * i + 2] = 0x40000000u | (rnd() & 0x00FFFFFFu);
        }
        void (*volatile fn)(int) = hw_batch;
        std::uint64_t t0, t1;
        {
            b3host::Ps2FloatEnv env;
            t0 = now_us();
            for (int k = 0; k < 16; ++k) fn(kHwBatch);
            t1 = now_us();
        }
        std::printf("[bench] hw add+sub+mul+madd+msub (independent) %.2f ns a set\n", double(t1 - t0) * 1000.0 / (16.0 * kHwBatch));
        std::uint32_t ns = 0;
        const double pair_ns = time_pairs(&ns);
        std::printf("[bench] VU0 pairs P292-P295 %.1f ns a pair (%.0f cycles at 444 MHz; check %08X)\n", pair_ns, pair_ns * 0.444, ns);
    }
    // 8. the movie decoder's NEON prediction / reconstruction against its original per-pixel code
    int mpeg_bad = 0;
    {
        const std::uint64_t t0 = now_us();
        mpeg_bad = b3native::mpeg2_selftest(0xB3u, 20000);
        std::printf("[bench] mpeg2 fast paths vs original: %d of 20000 differ (%.1f s)\n", mpeg_bad, double(now_us() - t0) / 1e6);
    }
    std::printf("[bench] done\n");
    return bad[0] + bad[1] + bad[2] + bad4[0] + bad4[1] + bad4[2] + bad4[3] + hw_bad + std::uint64_t(mpeg_bad) == 0 ? 0 : 1;
}

}  // namespace b3vita
