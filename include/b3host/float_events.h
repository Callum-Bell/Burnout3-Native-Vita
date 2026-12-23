// b3host/float_events.h -- the float event counter: where the PS2 float model (b3fp::ref) and host floats under round
// toward zero + flush to zero (native mode's B3NM_FLOATS, b3host/ps2float.h) can give different results, counted while
// the game runs.
// Compiled out by default. -DB3_FLOAT_EVENTS=1 (every unit: the counters are inline variables) hooks the COP1 operations
// of b3fp and the VU0 macro operations of b3vu, in both float modes. The hooks only read: a counted run computes the
// same values. At exit the counts go to stderr (and B3_FLOAT_EVENTS_OUT); rare kinds also list code sites (addr2line -f
// -e <binary> <offset>), up to kSites a kind, with the first operands seen.
// The kinds, and what each means for host floats under RZ + FZ:
//   *_255     an operand with exponent 255: ref clamps it to signed Fmax (D1), the host sees Inf / NaN; a NaN can reach a
//             compare, conversion or address: the one kind that can crash native mode, not only drift it.
//   *_ovf     a result of signed Fmax: RZ overflows to the largest finite value too: equal.
//   fpu_x/0   a zero (or denormal) divisor / radicand: the fast operations keep the PS2's signed Fmax: equal.
//   *_far     an add / sub whose exponents are more than 28 apart: ref truncates the binary64 sum (D3), the host the exact
//             sum. *_far_diff counts the ones whose results differ: the one-ulp drift source of native mode.
//   *_rn!=rz  EE FPU div.s / sqrt.s / rsqrt.s whose round-to-nearest result (D4) differs from the truncated one (native
//             mode returns RN, so these size what that rounding saves).
//   maxmin_diff  a VU0 MAX / MINI lane whose host compare-and-select differs from ref's order on the raw encodings.
//   cvt_nan   cvt.w.s of a NaN pattern: ref gives INT_MAX / INT_MIN by the sign, ARM's vcvt 0.
//   res_255   a result with exponent 255 from finite operands: an Inf / NaN made by the host.
#ifndef B3HOST_FLOAT_EVENTS_H
#define B3HOST_FLOAT_EVENTS_H

#ifndef B3_FLOAT_EVENTS
#define B3_FLOAT_EVENTS 0
#endif

#if B3_FLOAT_EVENTS

#ifndef B3HOST_PS2FLOAT_H
#error "include b3host/ps2float.h, not b3host/float_events.h"
#endif

#include "b3host/fenv.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#if defined(__unix__) || defined(__APPLE__)
#include <dlfcn.h>
#endif

namespace b3fp {
namespace fev {

enum Kind : unsigned {
    // totals (inline counts)
    kFpuAdd, kFpuMul, kFpuDiv, kFpuSqrt, kFpuRsqrt, kFpuCmp, kFpuCvt, kVuLane, kVuQ, kVuMaxMin,
    // events
    kFpu255, kFpuOvf, kFpuDivZero, kFpuFar, kFpuFarDiff, kDivRnRz, kSqrtRnRz, kRsqrtRnRz, kCmp255, kCvt255, kCvtNaN,
    kVu255, kVuOvf, kVuFar, kVuFarDiff, kQ255, kQZero, kMaxMinDiff, kRes255,
    kKinds
};
inline const char* name(unsigned k) {
    static const char* const n[kKinds] = {
        "fpu_add/sub", "fpu_mul", "fpu_div", "fpu_sqrt", "fpu_rsqrt", "fpu_cmp", "fpu_cvt.w.s", "vu_lanes", "vu_q",
        "vu_maxmin",
        "fpu_255", "fpu_ovf", "fpu_x/0", "fpu_far", "fpu_far_diff", "div_rn!=rz", "sqrt_rn!=rz", "rsqrt_rn!=rz",
        "cmp_255", "cvt_255", "cvt_nan", "vu_255", "vu_ovf", "vu_far", "vu_far_diff", "q_255", "q_x/0",
        "maxmin_diff", "res_255"};
    return k < kKinds ? n[k] : "?";
}
// the kinds whose sites are recorded (the rest are counted inline only)
inline constexpr bool sited(unsigned k) { return k >= kFpu255 && k != kDivRnRz && k != kSqrtRnRz && k != kRsqrtRnRz; }
inline constexpr unsigned kSites = 64;
struct Site { std::uintptr_t pc; std::uint64_t n; std::uint32_t a, b; };
struct Counters {
    std::uint64_t n[kKinds];
    Site site[kKinds][kSites];
    std::uint64_t site_overflow[kKinds];
};
// zero-initialised (static storage); written by the thread that runs game code (one at a time: the baton), so plain
// increments are enough for a count
inline Counters g{};

[[gnu::always_inline]] inline void tick(unsigned k) { ++g.n[k]; }

inline void report();
inline const bool g_report_registered = [] { std::atexit(report); return true; }();

inline void hit_at(unsigned k, std::uintptr_t pc, std::uint32_t a, std::uint32_t b) {
    ++g.n[k];
    Site* s = g.site[k];
    for (unsigned i = 0; i < kSites; ++i) {
        if (s[i].pc == pc) { ++s[i].n; return; }
        if (s[i].pc == 0) { s[i] = Site{pc, 1, a, b}; return; }
    }
    ++g.site_overflow[k];
}
// a rare event, with its call site: the function that inlined the operation
[[gnu::noinline, gnu::cold]] inline void hit(unsigned k, std::uint32_t a, std::uint32_t b) {
    hit_at(k, reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)), a, b);
}

inline void report() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::FILE* outs[2] = {stderr, nullptr};
        if (const char* p = std::getenv("B3_FLOAT_EVENTS_OUT")) outs[1] = std::fopen(p, "w");
        for (std::FILE* o : outs) {
            if (!o) continue;
            std::fprintf(o, "float events:");
            for (unsigned k = 0; k < kKinds; ++k) std::fprintf(o, " %s=%llu", name(k), static_cast<unsigned long long>(g.n[k]));
            std::fprintf(o, "\n");
            for (unsigned k = 0; k < kKinds; ++k) {
                for (unsigned i = 0; i < kSites && g.site[k][i].pc; ++i) {
                    const Site& s = g.site[k][i];
                    std::uintptr_t off = s.pc;
                    const char* mod = "?";
#if defined(__unix__) || defined(__APPLE__)
                    Dl_info info{};
                    if (dladdr(reinterpret_cast<void*>(s.pc), &info) && info.dli_fbase) {
                        off = s.pc - reinterpret_cast<std::uintptr_t>(info.dli_fbase);
                        if (info.dli_fname) mod = info.dli_fname;
                    }
#endif
                    std::fprintf(o, "float event site: %s %s 0x%llx n=%llu first=%08X,%08X\n", name(k), mod,
                                 static_cast<unsigned long long>(off), static_cast<unsigned long long>(s.n), s.a, s.b);
                }
                if (g.site_overflow[k])
                    std::fprintf(o, "float event site: %s (other sites: %llu events)\n", name(k),
                                 static_cast<unsigned long long>(g.site_overflow[k]));
            }
            std::fflush(o);
            if (o != stderr) std::fclose(o);
        }
    });
}

// ---- the checks (operands and results as raw encodings) ----
[[gnu::always_inline]] inline bool is255(std::uint32_t x) { return (x & kExp) == kExp; }
[[gnu::always_inline]] inline std::uint32_t expo(std::uint32_t x) { return (x >> 23) & 0xFFu; }
[[gnu::always_inline]] inline bool far(std::uint32_t x, std::uint32_t y) {
    const int ex = static_cast<int>(expo(x)), ey = static_cast<int>(expo(y));
    return ex != 0 && ey != 0 && (ex - ey > 28 || ey - ex > 28);
}
// the host's result of a far-apart x + y (no exponent 255) under RZ + FZ: the larger operand, one step toward zero
// when the smaller one has the other sign (the exact sum lies strictly between that value and the larger operand)
inline std::uint32_t rz_far_sum(std::uint32_t x, std::uint32_t y) {
    const std::uint32_t big = (x & ~kSign) >= (y & ~kSign) ? x : y;
    const std::uint32_t small = big == x ? y : x;
    if (((big ^ small) & kSign) == 0) return big;
    const std::uint32_t m = (big & ~kSign) - 1u;
    return (m & kExp) == 0 ? (big & kSign) : ((big & kSign) | m);   // a denormal flushes
}
// ref's x + y, in the default environment (a native build's thread rounds toward zero; ref stages at nearest)
[[gnu::noinline]] inline std::uint32_t ref_add_rn(std::uint32_t x, std::uint32_t y) {
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
    b3host::DefaultFloatEnv env;
#endif
    volatile std::uint32_t vx = x, vy = y;
    volatile std::uint32_t r = ref::add(vx, vy);
    return r;
}
// a far-apart sum: counted, and compared (y already negated for a subtraction). In the exact build r is ref's result
// and the host's is derived; in a native build r is the host's and ref's is computed.
[[gnu::noinline, gnu::cold]] inline void far_sum(bool vu, std::uint32_t x, std::uint32_t y, std::uint32_t r) {
    const std::uintptr_t pc = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    hit_at(vu ? kVuFar : kFpuFar, pc, x, y);
#if B3_PS2_FLOAT
    const bool diff = rz_far_sum(x, y) != r;
#else
    const bool diff = ref_add_rn(x, y) != r;
#endif
    if (diff) hit_at(vu ? kVuFarDiff : kFpuFarDiff, pc, x, y);
}

// an add / sub (sub: b is negated), r its result
[[gnu::always_inline]] inline void add(bool vu, std::uint32_t a, std::uint32_t b, bool sub, std::uint32_t r) {
    tick(vu ? kVuLane : kFpuAdd);
    if (is255(a) || is255(b)) [[unlikely]] { hit(vu ? kVu255 : kFpu255, a, b); return; }
    if (is255(r)) [[unlikely]] hit(kRes255, a, b);
    if ((r & ~kSign) == kFmax) [[unlikely]] hit(vu ? kVuOvf : kFpuOvf, a, b);
    if (far(a, b)) [[unlikely]] far_sum(vu, a, sub ? (b ^ kSign) : b, r);
}
[[gnu::always_inline]] inline void mul(bool vu, std::uint32_t a, std::uint32_t b, std::uint32_t r) {
    tick(vu ? kVuLane : kFpuMul);
    if (is255(a) || is255(b)) [[unlikely]] { hit(vu ? kVu255 : kFpu255, a, b); return; }
    if (is255(r)) [[unlikely]] hit(kRes255, a, b);
    if ((r & ~kSign) == kFmax) [[unlikely]] hit(vu ? kVuOvf : kFpuOvf, a, b);
}
// madd / msub lanes: the product (ref's, = the host's RZ product when no operand has exponent 255), then the sum
[[gnu::always_inline]] inline void madd(std::uint32_t acc, std::uint32_t a, std::uint32_t b, bool sub, std::uint32_t r) {
    if (is255(a) || is255(b)) [[unlikely]] { tick(kVuLane); hit(kVu255, a, b); return; }
    const std::uint32_t p = ref::mul(a, b);   // exact binary64 product, chopped: independent of the rounding mode
    mul(true, a, b, p);
    add(true, acc, p, sub, r);
}
[[gnu::always_inline]] inline void maxmin(std::uint32_t a, std::uint32_t b, bool is_max, std::uint32_t r) {
    tick(kVuMaxMin);
#if B3_PS2_FLOAT
    // the host's compare-and-select (SSE maxps / minps, NEON vcgt / vclt + vbsl): denormals as zero, the second
    // operand unless the first compares greater (smaller)
    const auto daz = [](std::uint32_t x) { return (x & kExp) == 0 ? (x & kSign) : x; };
    const float fa = flt(daz(a)), fb = flt(daz(b));
    const std::uint32_t other = is_max ? (fa > fb ? a : b) : (fa < fb ? a : b);
#else
    const std::uint32_t other = is_max ? ref::max(a, b) : ref::min(a, b);
#endif
    if (other != r) [[unlikely]] hit(kMaxMinDiff, a, b);
}
// EE FPU div.s / sqrt.s / rsqrt.s; the truncated results below are the host's under RZ (binary64 staging, then
// chop: the exact result's truncation, the double rounding being innocuous at 53 bits for 24-bit operands)
[[gnu::always_inline]] inline double val(std::uint32_t x) { return static_cast<double>(flt(ref::clamp(x))); }
[[gnu::always_inline]] inline void div(std::uint32_t a, std::uint32_t b, std::uint32_t r) {
    tick(kFpuDiv);
    if (is255(a) || is255(b)) [[unlikely]] { hit(kFpu255, a, b); return; }
    if ((b & kExp) == 0) [[unlikely]] { hit(kFpuDivZero, a, b); return; }
    if (is255(r)) [[unlikely]] hit(kRes255, a, b);
    if (ref::clamp(ref::chop(val(a) / val(b))) != r) tick(kDivRnRz);
}
[[gnu::always_inline]] inline void sqrt(std::uint32_t a, std::uint32_t r) {
    tick(kFpuSqrt);
    if (is255(a)) [[unlikely]] { hit(kFpu255, a, 0); return; }
    if ((a & kExp) == 0) return;
    if (ref::chop(std::sqrt(val(a & ~kSign))) != r) tick(kSqrtRnRz);
}
[[gnu::always_inline]] inline void rsqrt(std::uint32_t n, std::uint32_t x, std::uint32_t r) {
    tick(kFpuRsqrt);
    if (is255(n) || is255(x)) [[unlikely]] { hit(kFpu255, n, x); return; }
    if ((x & kExp) == 0) [[unlikely]] { hit(kFpuDivZero, n, x); return; }
    const std::uint32_t t = ref::chop(std::sqrt(val(x & ~kSign)));
    if (ref::clamp(ref::chop(val(n) / static_cast<double>(flt(t)))) != r) tick(kRsqrtRnRz);
}
[[gnu::always_inline]] inline void cmp(std::uint32_t a, std::uint32_t b) {
    tick(kFpuCmp);
    if (is255(a) || is255(b)) [[unlikely]] hit(kCmp255, a, b);
}
[[gnu::always_inline]] inline void cvt(std::uint32_t a) {
    tick(kFpuCvt);
    if (is255(a)) [[unlikely]] hit((a & 0x007FFFFFu) ? kCvtNaN : kCvt255, a, 0);
}
// VU0 Q unit (DIV, SQRT, RSQRT): the host's truncated results equal ref's but for exponent 255 (the same argument)
[[gnu::always_inline]] inline void q(std::uint32_t n, std::uint32_t d, bool zero_divisor) {
    tick(kVuQ);
    if (is255(n) || is255(d)) [[unlikely]] { hit(kQ255, n, d); return; }
    if (zero_divisor) [[unlikely]] hit(kQZero, n, d);
}

// the lanes of a vector operation (lane mask M, ps2float.h's X = 1 ... W = 8)
template <unsigned M, class F> [[gnu::always_inline]] inline void lanes(F&& f) {
    for (unsigned i = 0; i < 4; ++i)
        if (M & (1u << i)) f(i);
}

}  // namespace fev
}  // namespace b3fp

#define B3FEV(call) ::b3fp::fev::call
#else
#define B3FEV(call) ((void)0)
#endif  // B3_FLOAT_EVENTS
#endif
