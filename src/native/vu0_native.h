// vu0_native.h -- native mode N4a / N4b: VU0 launches as host-float kernels, for the opt-in native eboot only
#ifndef B3NATIVE_VU0_NATIVE_H
#define B3NATIVE_VU0_NATIVE_H

#include "vu0_aot_rt.h"
#include "b3host/eeasm.h"
#include "b3host/ps2float_ref.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace b3native::vu0native {
using namespace b3native::vu0aot;

namespace nf {
[[gnu::always_inline]] inline float F(std::uint32_t b) { return std::bit_cast<float>(b); }
[[gnu::always_inline]] inline std::uint32_t B(float f) { return std::bit_cast<std::uint32_t>(f); }
constexpr std::uint32_t kSign = 0x80000000u, kFmax = 0x7F7FFFFFu;
[[gnu::always_inline]] inline std::uint32_t add(std::uint32_t a, std::uint32_t b) { return B(F(a) + F(b)); }
[[gnu::always_inline]] inline std::uint32_t sub(std::uint32_t a, std::uint32_t b) { return B(F(a) - F(b)); }
[[gnu::always_inline]] inline std::uint32_t mul(std::uint32_t a, std::uint32_t b) { return B(F(a) * F(b)); }
[[gnu::always_inline]] inline std::uint32_t madd(std::uint32_t acc, std::uint32_t a, std::uint32_t b) { return B(F(acc) + F(a) * F(b)); }
[[gnu::always_inline]] inline std::uint32_t msub(std::uint32_t acc, std::uint32_t a, std::uint32_t b) { return B(F(acc) - F(a) * F(b)); }
[[gnu::always_inline]] inline std::uint32_t clamp(std::uint32_t x) { return x; }
[[gnu::always_inline]] inline std::uint32_t max(std::uint32_t a, std::uint32_t b) { return b3fp::ref::max(a, b); }
[[gnu::always_inline]] inline std::uint32_t min(std::uint32_t a, std::uint32_t b) { return b3fp::ref::min(a, b); }
// +0 + x / +0 - x (an FMAC lane with a VF0 operand): one host add (-0 becomes +0, as on the PS2)
[[gnu::always_inline]] inline std::uint32_t fold_addz(std::uint32_t x) { return B(F(x) + 0.0f); }
[[gnu::always_inline]] inline std::uint32_t fold_negz(std::uint32_t x) { return B(0.0f - F(x)); }
// a zero (or denormal) divisor / radicand: the PS2's signed Fmax (0 / sqrt(0): the signed zero), never Inf / NaN
[[gnu::always_inline]] inline bool tiny(std::uint32_t x) { return (x & 0x7F800000u) == 0; }
inline std::uint32_t vu_div(std::uint32_t n, std::uint32_t d) {
    if (tiny(d)) [[unlikely]] return ((n ^ d) & kSign) | kFmax;
    return B(F(n) / F(d));
}
inline std::uint32_t vu_sqrt(std::uint32_t x) { return B(std::sqrt(F(x & ~kSign))); }
inline std::uint32_t vu_rsqrt(std::uint32_t n, std::uint32_t d) {
    if (tiny(d)) [[unlikely]] return ((n ^ d) & kSign) | (tiny(n) ? 0u : kFmax);
    return B(F(n) / std::sqrt(F(d & ~kSign)));
}
inline std::uint32_t itof(std::uint32_t b, int frac) { return B(float(std::int32_t(b)) * (1.0f / float(1 << frac))); }
inline std::uint32_t ftoi(std::uint32_t b, int frac) {
    const float v = F(b) * float(1 << frac);
    if (!(v == v)) return 0u;
    if (v >= 2147483647.0f) return 0x7FFFFFFFu;
    if (v <= -2147483648.0f) return 0x80000000u;
    return std::uint32_t(std::int32_t(v));
}
}  // namespace nf

}  // namespace b3native::vu0native

#endif
