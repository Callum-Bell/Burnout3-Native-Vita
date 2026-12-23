// b3host/ps2float_hw.h -- the PS2 float operations of b3fp::ref (ps2float.h) on the host's float unit.
// 
// b3fp::hw::add / sub / mul / madd / msub return exactly ref's bits, for code that runs under b3host::Ps2FloatEnv
// (round toward zero, denormals flushed to zero in and out: x86 MXCSR RZ + FTZ + DAZ, AArch64 FPCR RMode RZ + FZ):
//   - operands: ref clamps exponent 255 to signed Fmax (done here) and exponent 0 to signed zero (DAZ / FZ does it);
//   - mul: ref truncates the exact 24 x 24-bit product, overflow -> signed Fmax, below FLT_MIN -> signed zero; RZ gives
//     the same (tininess before or after rounding agree under RZ);
//   - add / sub: ref truncates the double sum (chop(RN53(a + b))). With exponents at most 28 apart the double sum is
//     exact, so ref's result is RZ of the exact sum. Further apart the double's rounding can cross a binary32 boundary RZ
//     stops at: those run ref itself in the default environment (rare). x - x is +0 in both;
//   - madd / msub: ref's product rounded first, then the sum (as the hardware, not fused).
// vu_div / vu_sqrt / vu_rsqrt depend on round to nearest: hw runs them as ref inside a b3host::DefaultFloatEnv scope,
// operands and result passing through volatiles so no double operation moves across the mode switch.
// Checked against ref by tests/test_vufloat.cpp and per launch by B3_VU0_AOT=check.
// 
// The operations are [[gnu::always_inline]] (the generated VU0 programs exceed the inliner's budget, and a call per
// operation is costly); the units that compute under Ps2FloatEnv are compiled with -frounding-math (Makefile VU0_FP_ENV).
// The environment must be set before the code that uses hw is entered, in a function the compiler cannot inline across:
// without FENV_ACCESS an inlined float operation may be scheduled before the MXCSR / FPCR write. Vu0Unit sets Ps2FloatEnv
// and then calls the program through a pointer.
// 
// b3fp::vufast: the operations the VU0 C++ (src/native/vu0_aot_rt.h) calls: hw when B3_VU0_FLOAT is unset or "hw" (the
// caller runs the launch under Ps2FloatEnv), ref when B3_VU0_FLOAT=ref.
#ifndef B3HOST_PS2FLOAT_HW_H
#define B3HOST_PS2FLOAT_HW_H

#include "b3host/fenv.h"
#include "b3host/ps2float.h"

#include <atomic>
#include <cstdint>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>   // vu0lanes (vufast4)
#endif
#include <cstdlib>
#include <cstring>

namespace b3fp {
namespace hw {

[[gnu::always_inline]] inline std::uint32_t clamp255(std::uint32_t b) { return (b & kExp) == kExp ? (b & kSign) | kFmax : b; }

// On the Vita each operation computes on the float unit first, then makes one cheap test of the operands' exponents;
// only exponent 255 or a far-apart sum goes to the full path (out of line, rare). An exponent-0 operand is a zero to the
// float unit (FZ / DAZ), as ref treats it, and never far apart.
[[gnu::always_inline]] inline std::uint32_t exp_field(std::uint32_t b) { return (b >> 23) & 0xFFu; }

[[gnu::always_inline]] inline std::uint32_t mul_full(std::uint32_t a, std::uint32_t b) { return bits(flt(clamp255(a)) * flt(clamp255(b))); }
// ref's add / sub in the default environment (the double sum rounded to nearest, as ref assumes)
[[gnu::noinline]] inline std::uint32_t add_ref(std::uint32_t a, std::uint32_t b) {
    b3host::DefaultFloatEnv env;
    volatile std::uint32_t va = a, vb = b;
    volatile std::uint32_t r = ref::add(va, vb);
    return r;
}
[[gnu::noinline]] inline std::uint32_t sub_ref(std::uint32_t a, std::uint32_t b) {
    b3host::DefaultFloatEnv env;
    volatile std::uint32_t va = a, vb = b;
    volatile std::uint32_t r = ref::sub(va, vb);
    return r;
}
[[gnu::always_inline]] inline bool far_apart(std::uint32_t a, std::uint32_t b) {   // both non-zero exponents, more than 28 apart
    const int ea = static_cast<int>((a >> 23) & 0xFFu), eb = static_cast<int>((b >> 23) & 0xFFu);
    const int d = ea - eb;
    return ea != 0 && eb != 0 && (d > 28 || d < -28);
}
[[gnu::always_inline]] inline std::uint32_t add_full(std::uint32_t a, std::uint32_t b) {
    a = clamp255(a);
    b = clamp255(b);
    if (far_apart(a, b)) [[unlikely]] return add_ref(a, b);
    return bits(flt(a) + flt(b));
}
[[gnu::always_inline]] inline std::uint32_t sub_full(std::uint32_t a, std::uint32_t b) {
    a = clamp255(a);
    b = clamp255(b);
    if (far_apart(a, b)) [[unlikely]] return sub_ref(a, b);
    return bits(flt(a) - flt(b));
}
// madd / msub: add / sub of the product, with two shortcuts that give the same bits:
//   - no clamp255 on the product: the RZ product of two finite operands is finite (overflow gives the largest finite);
//   - far_apart(acc, p) without p's bits when the exponents settle it: with ea, eb non-zero and e0 = ea + eb - 127 in
//     1..253 the product's exponent is e0 or e0 + 1, so an accumulator exponent in e0 - 27 .. e0 + 28 is within 28 of
//     both. Only other cases read the product back from the float unit (a slow move on the A9).
[[gnu::always_inline]] inline bool product_near(std::uint32_t acc, std::uint32_t a, std::uint32_t b) {
    const int ea = static_cast<int>((a >> 23) & 0xFFu), eb = static_cast<int>((b >> 23) & 0xFFu);
    const int ex = static_cast<int>((acc >> 23) & 0xFFu);
    if (ea == 0 || eb == 0 || ex == 0) return true;
    const int e0 = ea + eb - 127;
    return e0 >= 1 && e0 <= 253 && ex >= e0 - 27 && ex <= e0 + 28;
}
[[gnu::always_inline]] inline std::uint32_t madd_full(std::uint32_t acc, std::uint32_t a, std::uint32_t b) {
    a = clamp255(a);
    b = clamp255(b);
    acc = clamp255(acc);
    const float p = flt(a) * flt(b);
    if (product_near(acc, a, b)) [[likely]] return bits(flt(acc) + p);
    const std::uint32_t pb = bits(p);
    if (far_apart(acc, pb)) return add_ref(acc, pb);
    return bits(flt(acc) + p);
}
[[gnu::always_inline]] inline std::uint32_t msub_full(std::uint32_t acc, std::uint32_t a, std::uint32_t b) {
    a = clamp255(a);
    b = clamp255(b);
    acc = clamp255(acc);
    const float p = flt(a) * flt(b);
    if (product_near(acc, a, b)) [[likely]] return bits(flt(acc) - p);
    const std::uint32_t pb = bits(p);
    if (far_apart(acc, pb)) return sub_ref(acc, pb);
    return bits(flt(acc) - p);
}
[[gnu::noinline]] inline std::uint32_t mul_slow(std::uint32_t a, std::uint32_t b) { return mul_full(a, b); }
[[gnu::noinline]] inline std::uint32_t add_slow(std::uint32_t a, std::uint32_t b) { return add_full(a, b); }
[[gnu::noinline]] inline std::uint32_t sub_slow(std::uint32_t a, std::uint32_t b) { return sub_full(a, b); }
[[gnu::noinline]] inline std::uint32_t madd_slow(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return madd_full(c, a, b); }
[[gnu::noinline]] inline std::uint32_t msub_slow(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return msub_full(c, a, b); }

// the fast tests: true when the plain float operation gives ref's bits. No exponent field is 255 (e + 1 < 256 for each,
// one test for all) and the exponents are close enough (that test also passes some zero operands: right, as a zero is
// never far apart); else an operand with exponent 0 (a zero to the float unit) is the second test, still inline;
// exponent 255 or far apart goes to the full path.
[[gnu::always_inline]] inline bool no255(std::uint32_t a, std::uint32_t b) { return ((a + 1u) | (b + 1u)) < 256u; }
[[gnu::always_inline]] inline bool no255(std::uint32_t a, std::uint32_t b, std::uint32_t c) { return ((a + 1u) | (b + 1u) | (c + 1u)) < 256u; }
[[gnu::always_inline]] inline bool zeros_ok(std::uint32_t ea, std::uint32_t eb) { return (ea == 0u || eb == 0u) && no255(ea, eb); }
[[gnu::always_inline]] inline bool zeros_ok(std::uint32_t ex, std::uint32_t ea, std::uint32_t eb) {
    return (ea == 0u || eb == 0u || ex == 0u) && no255(ex, ea, eb);
}
[[gnu::always_inline]] inline std::uint32_t mul(std::uint32_t a, std::uint32_t b) {
    const std::uint32_t r = bits(flt(a) * flt(b));
    const std::uint32_t ea = exp_field(a), eb = exp_field(b);
    if (no255(ea, eb)) [[likely]] return r;
    return mul_slow(a, b);
}
[[gnu::always_inline]] inline bool add_near(std::uint32_t ea, std::uint32_t eb) { return no255(ea, eb) && ea - eb + 28u <= 56u; }
[[gnu::always_inline]] inline std::uint32_t add(std::uint32_t a, std::uint32_t b) {
    const std::uint32_t r = bits(flt(a) + flt(b));
    const std::uint32_t ea = exp_field(a), eb = exp_field(b);
    if (add_near(ea, eb)) [[likely]] return r;
    if (zeros_ok(ea, eb)) return r;
    return add_slow(a, b);
}
[[gnu::always_inline]] inline std::uint32_t sub(std::uint32_t a, std::uint32_t b) {
    const std::uint32_t r = bits(flt(a) - flt(b));
    const std::uint32_t ea = exp_field(a), eb = exp_field(b);
    if (add_near(ea, eb)) [[likely]] return r;
    if (zeros_ok(ea, eb)) return r;
    return sub_slow(a, b);
}
// no 255, e0 = ea + eb - 127 in 1..253 and ex in e0 - 27 .. e0 + 28 (product_near's window)
[[gnu::always_inline]] inline bool fma_near(std::uint32_t ex, std::uint32_t ea, std::uint32_t eb) {
    const std::uint32_t s = ea + eb;
    return no255(ex, ea, eb) && s - 128u <= 252u && ex + 154u - s <= 55u;
}
[[gnu::always_inline]] inline std::uint32_t madd(std::uint32_t acc, std::uint32_t a, std::uint32_t b) {
    const std::uint32_t r = bits(flt(acc) + flt(a) * flt(b));
    const std::uint32_t ex = exp_field(acc), ea = exp_field(a), eb = exp_field(b);
    if (fma_near(ex, ea, eb)) [[likely]] return r;
    if (zeros_ok(ex, ea, eb)) return r;
    return madd_slow(acc, a, b);
}
[[gnu::always_inline]] inline std::uint32_t msub(std::uint32_t acc, std::uint32_t a, std::uint32_t b) {
    const std::uint32_t r = bits(flt(acc) - flt(a) * flt(b));
    const std::uint32_t ex = exp_field(acc), ea = exp_field(a), eb = exp_field(b);
    if (fma_near(ex, ea, eb)) [[likely]] return r;
    if (zeros_ok(ex, ea, eb)) return r;
    return msub_slow(acc, a, b);
}

#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
[[gnu::noinline]] inline std::uint32_t vu_div(std::uint32_t n, std::uint32_t d) {
    b3host::DefaultFloatEnv env;
    volatile std::uint32_t vn = n, vd = d;
    volatile std::uint32_t r = ref::vu_div(vn, vd);
    return r;
}
[[gnu::noinline]] inline std::uint32_t vu_sqrt(std::uint32_t x) {
    b3host::DefaultFloatEnv env;
    volatile std::uint32_t vx = x;
    volatile std::uint32_t r = ref::vu_sqrt(vx);
    return r;
}
[[gnu::noinline]] inline std::uint32_t vu_rsqrt(std::uint32_t n, std::uint32_t d) {
    b3host::DefaultFloatEnv env;
    volatile std::uint32_t vn = n, vd = d;
    volatile std::uint32_t r = ref::vu_rsqrt(vn, vd);
    return r;
}
// the EE FPU's div.s (binary32 round to nearest, ref::fpu_div) as vu_div: ref in the default environment
[[gnu::noinline]] inline std::uint32_t fpu_div(std::uint32_t n, std::uint32_t d) {
    b3host::DefaultFloatEnv env;
    volatile std::uint32_t vn = n, vd = d;
    volatile std::uint32_t r = ref::fpu_div(vn, vd);
    return r;
}
// The Q unit for callers already under Ps2FloatEnv: one host division / square root, without vu_div's DefaultFloatEnv
// switch and binary64 staging. ref's bits for operands with exponent fields 1..254 (q_normal); anything else goes to the
// functions above. Exact: a quotient or root that is not a binary32 value lies at least ~2^-47 (relative) from every
// binary32 value while ref's binary64 result is within 2^-53, so chop(RN53(x)) == RZ24(x). rsqrt keeps ref's two
// truncations (vu_div(n, vu_sqrt(d))). The same argument as nf::vu_* (src/native/vu0_native.h).
[[gnu::always_inline]] inline bool q_normal(std::uint32_t b) { return ((b >> 23) & 0xFFu) - 1u < 254u; }
[[gnu::always_inline]] inline std::uint32_t vu_div_rz(std::uint32_t n, std::uint32_t d) {
    if (q_normal(n) && q_normal(d)) [[likely]] return bits(flt(n) / flt(d));
    return vu_div(n, d);
}
[[gnu::always_inline]] inline std::uint32_t vu_sqrt_rz(std::uint32_t x) {
    if (q_normal(x)) [[likely]] return bits(__builtin_sqrtf(flt(x & ~kSign)));
    return vu_sqrt(x);
}
[[gnu::always_inline]] inline std::uint32_t vu_rsqrt_rz(std::uint32_t n, std::uint32_t d) {
    if (q_normal(n) && q_normal(d)) [[likely]] {
        const float r = __builtin_sqrtf(flt(d & ~kSign));   // binary32, truncated (the first of ref's two)
        return bits(flt(n) / r);
    }
    return vu_rsqrt(n, d);
}
#endif
// The rest of what the VU1 programs' C++ models (b3asset/*shade.cpp) use, safe under Ps2FloatEnv (test_vufloat):
//   - clamp / min / max: ref's own (integer operations on the encodings);
//   - ftoi(b, frac): FTOIn in binary32 instead of binary64: the product by 2^frac is exact unless it overflows, and an
//     overflow saturates either way; no binary32 lies in [2^31 - 1, 2^31), so ref's >= 2147483647.0 test is >= 2^31;
//     the conversion truncates in every rounding mode; a denormal operand is a zero after the clamp.
using ref::clamp;
using ref::max;
using ref::min;
[[gnu::always_inline]] inline std::int32_t ftoi(std::uint32_t b, int frac) {
    const float v = flt(ref::clamp(b)) * static_cast<float>(1 << frac);
    if (v >= 2147483648.0f) return 0x7FFFFFFF;
    if (v <= -2147483648.0f) return static_cast<std::int32_t>(0x80000000u);
    return static_cast<std::int32_t>(v);
}

}  // namespace hw

namespace vufast {
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV) && defined(__vita__)
// On the Vita hw always (no B3_VU0_FLOAT=ref switch): a run-time switch carried ref's code beside hw's in every
// operation, ~3x the code, in the A9's small caches
inline constexpr bool kHw = true;
#elif defined(B3HOST_HAVE_PS2_FLOAT_ENV)
// hw unless B3_VU0_FLOAT=ref (read once)
inline const bool kHw = [] {
    const char* e = std::getenv("B3_VU0_FLOAT");
    return !(e && std::strcmp(e, "ref") == 0);
}();
#else
inline const bool kHw = false;   // no host float environment to set: ref
#endif
using ref::chop;
using ref::clamp;
using ref::max;
using ref::min;
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
// B3_VU_QFAST (read at the first DIV / SQRT / RSQRT; callers run under Ps2FloatEnv): unset / 0 hw's vu_div / vu_sqrt /
// vu_rsqrt; 1 the _rz forms (one host operation, no environment switch); 2 both, hw's result kept, every operation
// compared (counters below). Relaxed atomics: no guard per use.
namespace qfast {
inline std::atomic<int> g_mode{-1};
inline std::atomic<unsigned long long> g_compared{0}, g_differ{0};
inline std::atomic<unsigned> g_first_taken{0};
inline std::uint32_t g_first[5] = {};   // the first difference: op (0 div, 1 sqrt, 2 rsqrt), n / x, d, fast, ref
[[gnu::noinline]] inline int mode_from_env() {
    const char* e = std::getenv("B3_VU_QFAST");
    const int v = e && *e ? std::atoi(e) : 0;
    return v == 1 || v == 2 ? v : 0;
}
[[gnu::always_inline]] inline int mode() {
    int m = g_mode.load(std::memory_order_relaxed);
    if (m < 0) [[unlikely]] {
        m = mode_from_env();
        g_mode.store(m, std::memory_order_relaxed);
    }
    return m;
}
[[gnu::noinline]] inline std::uint32_t checked(std::uint32_t op, std::uint32_t a, std::uint32_t b, std::uint32_t fast, std::uint32_t slow) {
    g_compared.fetch_add(1, std::memory_order_relaxed);
    if (fast != slow) {
        g_differ.fetch_add(1, std::memory_order_relaxed);
        if (g_first_taken.exchange(1u, std::memory_order_relaxed) == 0u) {
            g_first[0] = op;
            g_first[1] = a;
            g_first[2] = b;
            g_first[3] = fast;
            g_first[4] = slow;
        }
    }
    return slow;
}
}  // namespace qfast
[[gnu::always_inline]] inline std::uint32_t add(std::uint32_t a, std::uint32_t b) { return kHw ? hw::add(a, b) : ref::add(a, b); }
[[gnu::always_inline]] inline std::uint32_t sub(std::uint32_t a, std::uint32_t b) { return kHw ? hw::sub(a, b) : ref::sub(a, b); }
[[gnu::always_inline]] inline std::uint32_t mul(std::uint32_t a, std::uint32_t b) { return kHw ? hw::mul(a, b) : ref::mul(a, b); }
[[gnu::always_inline]] inline std::uint32_t madd(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return kHw ? hw::madd(c, a, b) : ref::madd(c, a, b); }
[[gnu::always_inline]] inline std::uint32_t msub(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return kHw ? hw::msub(c, a, b) : ref::msub(c, a, b); }
inline std::uint32_t vu_div(std::uint32_t n, std::uint32_t d) {
    if (!kHw) return ref::vu_div(n, d);
    const int q = qfast::mode();
    if (q == 1) return hw::vu_div_rz(n, d);
    if (q == 2) return qfast::checked(0u, n, d, hw::vu_div_rz(n, d), hw::vu_div(n, d));
    return hw::vu_div(n, d);
}
inline std::uint32_t vu_sqrt(std::uint32_t x) {
    if (!kHw) return ref::vu_sqrt(x);
    const int q = qfast::mode();
    if (q == 1) return hw::vu_sqrt_rz(x);
    if (q == 2) return qfast::checked(1u, x, 0u, hw::vu_sqrt_rz(x), hw::vu_sqrt(x));
    return hw::vu_sqrt(x);
}
inline std::uint32_t vu_rsqrt(std::uint32_t n, std::uint32_t d) {
    if (!kHw) return ref::vu_rsqrt(n, d);
    const int q = qfast::mode();
    if (q == 1) return hw::vu_rsqrt_rz(n, d);
    if (q == 2) return qfast::checked(2u, n, d, hw::vu_rsqrt_rz(n, d), hw::vu_rsqrt(n, d));
    return hw::vu_rsqrt(n, d);
}
#else
using ref::add;
using ref::madd;
using ref::msub;
using ref::mul;
using ref::sub;
using ref::vu_div;
using ref::vu_rsqrt;
using ref::vu_sqrt;
#endif
}  // namespace vufast

// vufast's FMAC operations on the four lanes of a VU register at once, for the generated VU0 programs (vu0_aot.py emits
// them for an instruction with two or more dest lanes). out[l] is vufast's result for lane l, bit for bit, for every lane
// in `mask`; other lanes unspecified. x86 (SSE2) under Ps2FloatEnv: a packed lane is the scalar operation on that lane,
// so the lanes run as one mulps / addps / subps after the clamp255s; a lane whose exponents are more than 28 apart is
// redone by hw::add / sub. Elsewhere (no SSE2, or B3_VU0_FLOAT=ref) lane by lane through vufast.
namespace vufast4 {
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV) && (defined(__SSE2__) || defined(_M_X64))
namespace detail {
[[gnu::always_inline]] inline __m128i load(const std::uint32_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
[[gnu::always_inline]] inline __m128i splat(std::uint32_t v) { return _mm_set1_epi32(static_cast<int>(v)); }
[[gnu::always_inline]] inline __m128i clamp255(__m128i b) {   // hw::clamp255 on each lane
    const __m128i e = _mm_set1_epi32(static_cast<int>(kExp));
    const __m128i is = _mm_cmpeq_epi32(_mm_and_si128(b, e), e);
    const __m128i cl = _mm_or_si128(_mm_and_si128(b, _mm_set1_epi32(static_cast<int>(kSign))), _mm_set1_epi32(static_cast<int>(kFmax)));
    return _mm_or_si128(_mm_and_si128(is, cl), _mm_andnot_si128(is, b));
}
[[gnu::always_inline]] inline int far_lanes(__m128i a, __m128i b) {   // hw::far_apart on each lane, as a 4-bit mask
    const __m128i ff = _mm_set1_epi32(0xFF), zero = _mm_setzero_si128();
    const __m128i ea = _mm_and_si128(_mm_srli_epi32(a, 23), ff), eb = _mm_and_si128(_mm_srli_epi32(b, 23), ff);
    const __m128i d = _mm_sub_epi32(ea, eb);
    const __m128i far = _mm_or_si128(_mm_cmpgt_epi32(d, _mm_set1_epi32(28)), _mm_cmplt_epi32(d, _mm_set1_epi32(-28)));
    const __m128i either_zero = _mm_or_si128(_mm_cmpeq_epi32(ea, zero), _mm_cmpeq_epi32(eb, zero));
    return _mm_movemask_ps(_mm_castsi128_ps(_mm_andnot_si128(either_zero, far)));
}
[[gnu::always_inline]] inline __m128i mul(__m128i a, __m128i b) {
    return _mm_castps_si128(_mm_mul_ps(_mm_castsi128_ps(clamp255(a)), _mm_castsi128_ps(clamp255(b))));
}
template <bool Sub>
[[gnu::always_inline]] inline void addsub(std::uint32_t* out, __m128i a, __m128i b, unsigned mask) {
    a = clamp255(a);
    b = clamp255(b);
    const __m128 fa = _mm_castsi128_ps(a), fb = _mm_castsi128_ps(b);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_castps_si128(Sub ? _mm_sub_ps(fa, fb) : _mm_add_ps(fa, fb)));
    if (const int f = far_lanes(a, b) & static_cast<int>(mask)) [[unlikely]] {   // (rare: a tiny value added to a large one)
        alignas(16) std::uint32_t la[4], lb[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(la), a);
        _mm_store_si128(reinterpret_cast<__m128i*>(lb), b);
        for (unsigned l = 0; l < 4; ++l)
            if ((f >> l) & 1) out[l] = Sub ? hw::sub(la[l], lb[l]) : hw::add(la[l], lb[l]);
    }
}
}  // namespace detail
#define B3FP_VUFAST4_SIMD 1
#endif

// The lane-by-lane form (vufast, as the per-lane code was) is taken under B3_VU0_FLOAT=ref and on every platform
// without SSE2. a, b: a register's four lanes; s: one value for every lane (a broadcast field, Q or I); acc: ACC's lanes.
#if defined(B3FP_VUFAST4_SIMD)
[[gnu::always_inline]] inline bool simd() { return vufast::kHw; }
#else
[[gnu::always_inline]] inline constexpr bool simd() { return false; }
#endif

[[gnu::always_inline]] inline void add_vv(std::uint32_t* out, const std::uint32_t* a, const std::uint32_t* b, unsigned mask) {
#if defined(B3FP_VUFAST4_SIMD)
    if (simd()) { detail::addsub<false>(out, detail::load(a), detail::load(b), mask); return; }
#endif
    for (unsigned l = 0; l < 4; ++l) if ((mask >> l) & 1) out[l] = vufast::add(a[l], b[l]);
}
[[gnu::always_inline]] inline void add_vs(std::uint32_t* out, const std::uint32_t* a, std::uint32_t s, unsigned mask) {
#if defined(B3FP_VUFAST4_SIMD)
    if (simd()) { detail::addsub<false>(out, detail::load(a), detail::splat(s), mask); return; }
#endif
    for (unsigned l = 0; l < 4; ++l) if ((mask >> l) & 1) out[l] = vufast::add(a[l], s);
}
[[gnu::always_inline]] inline void sub_vv(std::uint32_t* out, const std::uint32_t* a, const std::uint32_t* b, unsigned mask) {
#if defined(B3FP_VUFAST4_SIMD)
    if (simd()) { detail::addsub<true>(out, detail::load(a), detail::load(b), mask); return; }
#endif
    for (unsigned l = 0; l < 4; ++l) if ((mask >> l) & 1) out[l] = vufast::sub(a[l], b[l]);
}
[[gnu::always_inline]] inline void sub_vs(std::uint32_t* out, const std::uint32_t* a, std::uint32_t s, unsigned mask) {
#if defined(B3FP_VUFAST4_SIMD)
    if (simd()) { detail::addsub<true>(out, detail::load(a), detail::splat(s), mask); return; }
#endif
    for (unsigned l = 0; l < 4; ++l) if ((mask >> l) & 1) out[l] = vufast::sub(a[l], s);
}
[[gnu::always_inline]] inline void mul_vv(std::uint32_t* out, const std::uint32_t* a, const std::uint32_t* b, unsigned mask) {
#if defined(B3FP_VUFAST4_SIMD)
    if (simd()) { _mm_storeu_si128(reinterpret_cast<__m128i*>(out), detail::mul(detail::load(a), detail::load(b))); return; }
#endif
    for (unsigned l = 0; l < 4; ++l) if ((mask >> l) & 1) out[l] = vufast::mul(a[l], b[l]);
}
[[gnu::always_inline]] inline void mul_vs(std::uint32_t* out, const std::uint32_t* a, std::uint32_t s, unsigned mask) {
#if defined(B3FP_VUFAST4_SIMD)
    if (simd()) { _mm_storeu_si128(reinterpret_cast<__m128i*>(out), detail::mul(detail::load(a), detail::splat(s))); return; }
#endif
    for (unsigned l = 0; l < 4; ++l) if ((mask >> l) & 1) out[l] = vufast::mul(a[l], s);
}
// madd / msub: ACC +/- a * b with the product rounded first (hw::madd = add(acc, mul(a, b)))
[[gnu::always_inline]] inline void madd_vv(std::uint32_t* out, const std::uint32_t* acc, const std::uint32_t* a, const std::uint32_t* b, unsigned mask) {
#if defined(B3FP_VUFAST4_SIMD)
    if (simd()) { detail::addsub<false>(out, detail::load(acc), detail::mul(detail::load(a), detail::load(b)), mask); return; }
#endif
    for (unsigned l = 0; l < 4; ++l) if ((mask >> l) & 1) out[l] = vufast::madd(acc[l], a[l], b[l]);
}
[[gnu::always_inline]] inline void madd_vs(std::uint32_t* out, const std::uint32_t* acc, const std::uint32_t* a, std::uint32_t s, unsigned mask) {
#if defined(B3FP_VUFAST4_SIMD)
    if (simd()) { detail::addsub<false>(out, detail::load(acc), detail::mul(detail::load(a), detail::splat(s)), mask); return; }
#endif
    for (unsigned l = 0; l < 4; ++l) if ((mask >> l) & 1) out[l] = vufast::madd(acc[l], a[l], s);
}
[[gnu::always_inline]] inline void msub_vv(std::uint32_t* out, const std::uint32_t* acc, const std::uint32_t* a, const std::uint32_t* b, unsigned mask) {
#if defined(B3FP_VUFAST4_SIMD)
    if (simd()) { detail::addsub<true>(out, detail::load(acc), detail::mul(detail::load(a), detail::load(b)), mask); return; }
#endif
    for (unsigned l = 0; l < 4; ++l) if ((mask >> l) & 1) out[l] = vufast::msub(acc[l], a[l], b[l]);
}
[[gnu::always_inline]] inline void msub_vs(std::uint32_t* out, const std::uint32_t* acc, const std::uint32_t* a, std::uint32_t s, unsigned mask) {
#if defined(B3FP_VUFAST4_SIMD)
    if (simd()) { detail::addsub<true>(out, detail::load(acc), detail::mul(detail::load(a), detail::splat(s)), mask); return; }
#endif
    for (unsigned l = 0; l < 4; ++l) if ((mask >> l) & 1) out[l] = vufast::msub(acc[l], a[l], s);
}
}  // namespace vufast4
}  // namespace b3fp

#endif
