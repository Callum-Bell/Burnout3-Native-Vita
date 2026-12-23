// include/b3host/ps2float_neon.h -- namespace b3fp::neon: the chop-mode FMAC operations of ps2float_ref.h (add, sub,
// mul; madd / msub as their compositions) for 32-bit ARM with NEON, scalar and four lanes. Same results bit for bit as
// b3fp::ref (checked on the Vita: vita/src/vita_bench.cpp); faster there because every step stays in the NEON / VFP
// register file. The reference clamps and chops on core registers, and on the Cortex-A9 each VFP -> core move (and
// the binary64 that goes through the stack to reach them) stalls the pipeline.
//
// The chop in lanes: ref::chop's 32-bit form (ps2float_ref.h). Lane 0 of (bits >> 29) is (hi << 3) | (lo >> 29); the
// rebias ((mh - 0x38000000) << 3) is + 0x40000000 mod 2^32 on it, and the sign bit lands in the other lane. The
// magnitude tests are the high word's.
#ifndef B3HOST_PS2FLOAT_NEON_H
#define B3HOST_PS2FLOAT_NEON_H

#ifndef B3HOST_PS2FLOAT_H
#error "include b3host/ps2float.h, not b3host/ps2float_neon.h"
#endif

#include <arm_neon.h>

namespace b3fp {

namespace neon {

namespace detail {
// a binary64's bits as a NEON value, in place (no instruction)
inline uint64x1_t dbits(double x) {
    uint64x1_t q;
    __asm__("" : "=w"(q) : "0"(x));
    return q;
}
inline uint32x2_t finish2(uint32x2_t v, uint32x2_t hi) {
    const uint32x2_t mh = vand_u32(hi, vdup_n_u32(0x7FFFFFFFu));
    uint32x2_t r = vbsl_u32(vcge_u32(mh, vdup_n_u32(0x47F00000u)), vdup_n_u32(kFmax), vadd_u32(v, vdup_n_u32(0x40000000u)));
    r = vbic_u32(r, vclt_u32(mh, vdup_n_u32(0x38100000u)));
    return vorr_u32(r, vand_u32(hi, vdup_n_u32(kSign)));
}
inline uint32x4_t finish4(uint32x4_t v, uint32x4_t hi) {
    const uint32x4_t mh = vandq_u32(hi, vdupq_n_u32(0x7FFFFFFFu));
    uint32x4_t r = vbslq_u32(vcgeq_u32(mh, vdupq_n_u32(0x47F00000u)), vdupq_n_u32(kFmax), vaddq_u32(v, vdupq_n_u32(0x40000000u)));
    r = vbicq_u32(r, vcltq_u32(mh, vdupq_n_u32(0x38100000u)));
    return vorrq_u32(r, vandq_u32(hi, vdupq_n_u32(kSign)));
}
}  // namespace detail

// §4.1 clamp, one lane and four
inline float clamp(float a) {
    const uint32x2_t u = vreinterpret_u32_f32(vdup_n_f32(a));
    const uint32x2_t e = vand_u32(u, vdup_n_u32(kExp));
    const uint32x2_t s = vand_u32(u, vdup_n_u32(kSign));
    uint32x2_t r = vbsl_u32(vceq_u32(e, vdup_n_u32(0)), s, u);
    r = vbsl_u32(vceq_u32(e, vdup_n_u32(kExp)), vorr_u32(s, vdup_n_u32(kFmax)), r);
    return vget_lane_f32(vreinterpret_f32_u32(r), 0);
}
inline uint32x4_t clamp4(uint32x4_t u) {
    const uint32x4_t e = vandq_u32(u, vdupq_n_u32(kExp));
    const uint32x4_t s = vandq_u32(u, vdupq_n_u32(kSign));
    const uint32x4_t r = vbslq_u32(vceqq_u32(e, vdupq_n_u32(0)), s, u);
    return vbslq_u32(vceqq_u32(e, vdupq_n_u32(kExp)), vorrq_u32(s, vdupq_n_u32(kFmax)), r);
}

// §4.2 chop, one binary64 and four
inline float chop(double x) {
    const uint64x1_t q = detail::dbits(x);
    const uint32x2_t r = detail::finish2(vreinterpret_u32_u64(vshr_n_u64(q, 29)), vdup_lane_u32(vreinterpret_u32_u64(q), 1));
    return vget_lane_f32(vreinterpret_f32_u32(r), 0);
}
inline uint32x4_t chop4(double r0, double r1, double r2, double r3) {
    const uint64x2_t lo = vcombine_u64(detail::dbits(r0), detail::dbits(r1));
    const uint64x2_t hi = vcombine_u64(detail::dbits(r2), detail::dbits(r3));
    const uint32x4x2_t sh = vuzpq_u32(vreinterpretq_u32_u64(vshrq_n_u64(lo, 29)), vreinterpretq_u32_u64(vshrq_n_u64(hi, 29)));
    const uint32x4x2_t w = vuzpq_u32(vreinterpretq_u32_u64(lo), vreinterpretq_u32_u64(hi));
    return detail::finish4(sh.val[0], w.val[1]);
}

// §4.3, chop mode
inline float add(float a, float b) { return chop(double(clamp(a)) + double(clamp(b))); }
inline float sub(float a, float b) { return chop(double(clamp(a)) - double(clamp(b))); }
inline float mul(float a, float b) { return chop(double(clamp(a)) * double(clamp(b))); }

namespace detail {
template <class Op> inline uint32x4_t fmac4(uint32x4_t a, uint32x4_t b, Op op) {
    const float32x4_t x = vreinterpretq_f32_u32(clamp4(a)), y = vreinterpretq_f32_u32(clamp4(b));
    return chop4(op(double(vgetq_lane_f32(x, 0)), double(vgetq_lane_f32(y, 0))),
                 op(double(vgetq_lane_f32(x, 1)), double(vgetq_lane_f32(y, 1))),
                 op(double(vgetq_lane_f32(x, 2)), double(vgetq_lane_f32(y, 2))),
                 op(double(vgetq_lane_f32(x, 3)), double(vgetq_lane_f32(y, 3))));
}
}  // namespace detail
inline uint32x4_t add4(uint32x4_t a, uint32x4_t b) { return detail::fmac4(a, b, [](double p, double q) { return p + q; }); }
inline uint32x4_t sub4(uint32x4_t a, uint32x4_t b) { return detail::fmac4(a, b, [](double p, double q) { return p - q; }); }
inline uint32x4_t mul4(uint32x4_t a, uint32x4_t b) { return detail::fmac4(a, b, [](double p, double q) { return p * q; }); }

}  // namespace neon

}  // namespace b3fp

#endif
