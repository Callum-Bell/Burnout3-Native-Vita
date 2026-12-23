// mpeg_dsp.h -- the two pieces of MPEG arithmetic the native movie decoder (mpeg2_decoder.cpp, the shipped game's) and
// the dev IPU model (ipu_model.h, retail libmpeg's oracle in mpeg_play / test_ipu_model) share
#ifndef B3NATIVE_MPEG_DSP_H
#define B3NATIVE_MPEG_DSP_H

#include <algorithm>
#include <cstdint>
#include <utility>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace b3native::mpeg_dsp {

inline void idct(std::int16_t* blk) {
    constexpr int W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
    int t[64];
    for (int r = 0; r < 8; ++r) {
        const std::int16_t* b = blk + 8 * r;
        int* o = t + 8 * r;
        int x1 = b[4] * 2048, x2 = b[6], x3 = b[2], x4 = b[1], x5 = b[7], x6 = b[5], x7 = b[3];
        if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) {
            for (int k = 0; k < 8; ++k) o[k] = b[0] * 8;
            continue;
        }
        int x0 = b[0] * 2048 + 128;
        int x8 = W7 * (x4 + x5);
        x4 = x8 + (W1 - W7) * x4; x5 = x8 - (W1 + W7) * x5;
        x8 = W3 * (x6 + x7);
        x6 = x8 - (W3 - W5) * x6; x7 = x8 - (W3 + W5) * x7;
        x8 = x0 + x1; x0 -= x1;
        x1 = W6 * (x3 + x2);
        x2 = x1 - (W2 + W6) * x2; x3 = x1 + (W2 - W6) * x3;
        x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
        x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
        x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
        o[0] = (x7 + x1) >> 8; o[1] = (x3 + x2) >> 8; o[2] = (x0 + x4) >> 8; o[3] = (x8 + x6) >> 8;
        o[4] = (x8 - x6) >> 8; o[5] = (x0 - x4) >> 8; o[6] = (x3 - x2) >> 8; o[7] = (x7 - x1) >> 8;
    }
    auto clip = [](int v) { return static_cast<std::int16_t>(std::clamp(v, -256, 255)); };
    for (int c = 0; c < 8; ++c) {
        const int* b = t + c;
        std::int16_t* o = blk + c;
        int x1 = b[32] * 256, x2 = b[48], x3 = b[16], x4 = b[8], x5 = b[56], x6 = b[40], x7 = b[24];
        if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) {
            const std::int16_t v = clip((b[0] + 32) >> 6);
            for (int k = 0; k < 8; ++k) o[8 * k] = v;
            continue;
        }
        int x0 = b[0] * 256 + 8192;
        int x8 = W7 * (x4 + x5) + 4;
        x4 = (x8 + (W1 - W7) * x4) >> 3; x5 = (x8 - (W1 + W7) * x5) >> 3;
        x8 = W3 * (x6 + x7) + 4;
        x6 = (x8 - (W3 - W5) * x6) >> 3; x7 = (x8 - (W3 + W5) * x7) >> 3;
        x8 = x0 + x1; x0 -= x1;
        x1 = W6 * (x3 + x2) + 4;
        x2 = (x1 - (W2 + W6) * x2) >> 3; x3 = (x1 + (W2 - W6) * x3) >> 3;
        x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
        x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
        x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
        o[0] = clip((x7 + x1) >> 14); o[8] = clip((x3 + x2) >> 14); o[16] = clip((x0 + x4) >> 14);
        o[24] = clip((x8 + x6) >> 14); o[32] = clip((x8 - x6) >> 14); o[40] = clip((x0 - x4) >> 14);
        o[48] = clip((x3 - x2) >> 14); o[56] = clip((x7 - x1) >> 14);
    }
}

#if defined(__ARM_NEON)
// idct() four lanes at a time on NEON, the same integer operations in the same order (rows, then columns), so the same
// results.
namespace detail {
struct V8 { int32x4_t lo, hi; };   // eight values: lanes 0-3, 4-7
inline V8 add(V8 a, V8 b) { return {vaddq_s32(a.lo, b.lo), vaddq_s32(a.hi, b.hi)}; }
inline V8 sub(V8 a, V8 b) { return {vsubq_s32(a.lo, b.lo), vsubq_s32(a.hi, b.hi)}; }
inline V8 mul(V8 a, int k) { return {vmulq_n_s32(a.lo, k), vmulq_n_s32(a.hi, k)}; }
inline V8 addk(V8 a, int k) { return {vaddq_s32(a.lo, vdupq_n_s32(k)), vaddq_s32(a.hi, vdupq_n_s32(k))}; }
template <int S> inline V8 sra(V8 a) { return {vshrq_n_s32(a.lo, S), vshrq_n_s32(a.hi, S)}; }
// the 1-D transform of idct() on eight lanes; row = true: the row pass (inputs scaled by 2048 / +128, outputs >> 8),
// false: the column pass (256 / +8192, the odd terms + 4 >> 3, outputs >> 14)
template <bool Row>
inline void pass(const V8 (&b)[8], V8 (&o)[8]) {
    constexpr int W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
    V8 x1 = mul(b[4], Row ? 2048 : 256), x2 = b[6], x3 = b[2], x4 = b[1], x5 = b[7], x6 = b[5], x7 = b[3];
    V8 x0 = addk(mul(b[0], Row ? 2048 : 256), Row ? 128 : 8192);
    V8 x8;
    if constexpr (Row) {
        x8 = mul(add(x4, x5), W7);
        x4 = add(x8, mul(x4, W1 - W7)); x5 = sub(x8, mul(x5, W1 + W7));
        x8 = mul(add(x6, x7), W3);
        x6 = sub(x8, mul(x6, W3 - W5)); x7 = sub(x8, mul(x7, W3 + W5));
        x8 = add(x0, x1); x0 = sub(x0, x1);
        x1 = mul(add(x3, x2), W6);
        x2 = sub(x1, mul(x2, W2 + W6)); x3 = add(x1, mul(x3, W2 - W6));
    } else {
        x8 = addk(mul(add(x4, x5), W7), 4);
        x4 = sra<3>(add(x8, mul(x4, W1 - W7))); x5 = sra<3>(sub(x8, mul(x5, W1 + W7)));
        x8 = addk(mul(add(x6, x7), W3), 4);
        x6 = sra<3>(sub(x8, mul(x6, W3 - W5))); x7 = sra<3>(sub(x8, mul(x7, W3 + W5)));
        x8 = add(x0, x1); x0 = sub(x0, x1);
        x1 = addk(mul(add(x3, x2), W6), 4);
        x2 = sra<3>(sub(x1, mul(x2, W2 + W6))); x3 = sra<3>(add(x1, mul(x3, W2 - W6)));
    }
    x1 = add(x4, x6); x4 = sub(x4, x6); x6 = add(x5, x7); x5 = sub(x5, x7);
    x7 = add(x8, x3); x8 = sub(x8, x3); x3 = add(x0, x2); x0 = sub(x0, x2);
    x2 = sra<8>(addk(mul(add(x4, x5), 181), 128)); x4 = sra<8>(addk(mul(sub(x4, x5), 181), 128));
    constexpr int S = Row ? 8 : 14;
    o[0] = sra<S>(add(x7, x1)); o[1] = sra<S>(add(x3, x2)); o[2] = sra<S>(add(x0, x4)); o[3] = sra<S>(add(x8, x6));
    o[4] = sra<S>(sub(x8, x6)); o[5] = sra<S>(sub(x0, x4)); o[6] = sra<S>(sub(x3, x2)); o[7] = sra<S>(sub(x7, x1));
}
// an 8x8 int32 matrix held as eight V8 rows, transposed (four 4x4 transposes)
inline void transpose(V8 (&m)[8]) {
    auto t4 = [](int32x4_t& a, int32x4_t& b, int32x4_t& c, int32x4_t& d) {
        const int32x4x2_t p = vtrnq_s32(a, b), q = vtrnq_s32(c, d);
        a = vcombine_s32(vget_low_s32(p.val[0]), vget_low_s32(q.val[0]));
        b = vcombine_s32(vget_low_s32(p.val[1]), vget_low_s32(q.val[1]));
        c = vcombine_s32(vget_high_s32(p.val[0]), vget_high_s32(q.val[0]));
        d = vcombine_s32(vget_high_s32(p.val[1]), vget_high_s32(q.val[1]));
    };
    t4(m[0].lo, m[1].lo, m[2].lo, m[3].lo);
    t4(m[4].hi, m[5].hi, m[6].hi, m[7].hi);
    t4(m[0].hi, m[1].hi, m[2].hi, m[3].hi);
    t4(m[4].lo, m[5].lo, m[6].lo, m[7].lo);
    for (int k = 0; k < 4; ++k) std::swap(m[k].hi, m[k + 4].lo);
}
}  // namespace detail

inline void idct_neon(std::int16_t* blk) {
    using detail::V8;
    // the rows' inputs: column k of the block in lanes (row r = lane r): load the rows, then transpose
    V8 m[8];
    for (int r = 0; r < 8; ++r) {
        const int16x8_t v = vld1q_s16(blk + 8 * r);
        m[r] = {vmovl_s16(vget_low_s16(v)), vmovl_s16(vget_high_s16(v))};
    }
    detail::transpose(m);   // m[k] = column k (lane = row)
    V8 t[8];
    detail::pass<true>(m, t);   // t[k] = the row pass's output k of every row (lane = row): column k of idct()'s t
    detail::transpose(t);       // t[r] = row r of idct()'s t (lane = column)
    V8 o[8];
    detail::pass<false>(t, o);  // o[k] = output row k (lane = column)
    const int32x4_t lo = vdupq_n_s32(-256), hi = vdupq_n_s32(255);
    for (int k = 0; k < 8; ++k) {
        const int32x4_t a = vminq_s32(vmaxq_s32(o[k].lo, lo), hi), b = vminq_s32(vmaxq_s32(o[k].hi, lo), hi);
        vst1q_s16(blk + 8 * k, vcombine_s16(vmovn_s32(a), vmovn_s32(b)));
    }
}
#endif

// idct() of a block whose only nonzero coefficients are blk[0] and blk[63] with blk[63] in -1..1 (a DC-only block after
// the mismatch control: 14.5% of _FEMain's coded blocks).
struct Dc63 {
    int d[2][64];   // [s == 1][natural index]
    Dc63() {
        constexpr int W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
        for (int si = 0; si < 2; ++si) {
            const int s = si ? 1 : -1;
            int r7[8];
            {   // idct()'s row pass of row 7 = {0, .., 0, s}
                int x1 = 0, x2 = 0, x3 = 0, x4 = 0, x5 = s, x6 = 0, x7 = 0;
                int x0 = 128;
                int x8 = W7 * (x4 + x5);
                x4 = x8 + (W1 - W7) * x4; x5 = x8 - (W1 + W7) * x5;
                x8 = W3 * (x6 + x7);
                x6 = x8 - (W3 - W5) * x6; x7 = x8 - (W3 + W5) * x7;
                x8 = x0 + x1; x0 -= x1;
                x1 = W6 * (x3 + x2);
                x2 = x1 - (W2 + W6) * x2; x3 = x1 + (W2 - W6) * x3;
                x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
                x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
                x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
                r7[0] = (x7 + x1) >> 8; r7[1] = (x3 + x2) >> 8; r7[2] = (x0 + x4) >> 8; r7[3] = (x8 + x6) >> 8;
                r7[4] = (x8 - x6) >> 8; r7[5] = (x0 - x4) >> 8; r7[6] = (x3 - x2) >> 8; r7[7] = (x7 - x1) >> 8;
            }
            for (int c = 0; c < 8; ++c) {   // idct()'s column pass with b[56] = r7[c], x0 = 0 (see above)
                int* o = d[si] + c;
                if (r7[c] == 0) { for (int k = 0; k < 8; ++k) o[8 * k] = 0; continue; }   // (the column shortcut)
                int x1 = 0, x2 = 0, x3 = 0, x4 = 0, x5 = r7[c], x6 = 0, x7 = 0;
                int x0 = 0;
                int x8 = W7 * (x4 + x5) + 4;
                x4 = (x8 + (W1 - W7) * x4) >> 3; x5 = (x8 - (W1 + W7) * x5) >> 3;
                x8 = W3 * (x6 + x7) + 4;
                x6 = (x8 - (W3 - W5) * x6) >> 3; x7 = (x8 - (W3 + W5) * x7) >> 3;
                x8 = x0 + x1; x0 -= x1;
                x1 = W6 * (x3 + x2) + 4;
                x2 = (x1 - (W2 + W6) * x2) >> 3; x3 = (x1 + (W2 - W6) * x3) >> 3;
                x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
                x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
                x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
                o[0] = x7 + x1; o[8] = x3 + x2; o[16] = x0 + x4; o[24] = x8 + x6;
                o[32] = x8 - x6; o[40] = x0 - x4; o[48] = x3 - x2; o[56] = x7 - x1;
            }
        }
    }
};
inline const Dc63& dc63_table() { static const Dc63 t; return t; }
inline void idct_dc63_apply(std::int16_t* blk, const Dc63& t) {
    const int x0 = blk[0] * 2048 + 8192, s = blk[63];
    if (s == 0) {
        const std::int16_t v = static_cast<std::int16_t>(std::clamp(x0 >> 14, -256, 255));
        for (int k = 0; k < 64; ++k) blk[k] = v;
        return;
    }
    const int* d = t.d[s > 0 ? 1 : 0];
#if defined(__ARM_NEON)
    const int32x4_t base = vdupq_n_s32(x0), lo = vdupq_n_s32(-256), hi = vdupq_n_s32(255);
    for (int k = 0; k < 64; k += 8) {
        const int32x4_t a = vminq_s32(vmaxq_s32(vshrq_n_s32(vaddq_s32(base, vld1q_s32(d + k)), 14), lo), hi);
        const int32x4_t b = vminq_s32(vmaxq_s32(vshrq_n_s32(vaddq_s32(base, vld1q_s32(d + k + 4)), 14), lo), hi);
        vst1q_s16(blk + k, vcombine_s16(vmovn_s32(a), vmovn_s32(b)));
    }
#else
    for (int k = 0; k < 64; ++k) blk[k] = static_cast<std::int16_t>(std::clamp((x0 + d[k]) >> 14, -256, 255));
#endif
}
// true: done (the block was DC-only with blk[63] in -1..1)
inline bool idct_dc63(std::int16_t* blk, bool only_dc_and_63) {
    if (!only_dc_and_63 || blk[63] < -1 || blk[63] > 1) return false;
    idct_dc63_apply(blk, dc63_table());
    return true;
}

// idct() of a block whose nonzero rows are known (the coefficient decode keeps the masks: `rows` bit r = row r may hold
// a nonzero coefficient, `ac` bit r = row r may hold one past column 0; supersets are fine).
inline void idct_row(const std::int16_t* b, int* o) {   // idct()'s row formula for one row
    constexpr int W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
    int x1 = b[4] * 2048, x2 = b[6], x3 = b[2], x4 = b[1], x5 = b[7], x6 = b[5], x7 = b[3];
    int x0 = b[0] * 2048 + 128;
    int x8 = W7 * (x4 + x5);
    x4 = x8 + (W1 - W7) * x4; x5 = x8 - (W1 + W7) * x5;
    x8 = W3 * (x6 + x7);
    x6 = x8 - (W3 - W5) * x6; x7 = x8 - (W3 + W5) * x7;
    x8 = x0 + x1; x0 -= x1;
    x1 = W6 * (x3 + x2);
    x2 = x1 - (W2 + W6) * x2; x3 = x1 + (W2 - W6) * x3;
    x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
    x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
    x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
    o[0] = (x7 + x1) >> 8; o[1] = (x3 + x2) >> 8; o[2] = (x0 + x4) >> 8; o[3] = (x8 + x6) >> 8;
    o[4] = (x8 - x6) >> 8; o[5] = (x0 - x4) >> 8; o[6] = (x3 - x2) >> 8; o[7] = (x7 - x1) >> 8;
}
inline void idct_cols_ref(const int* t, std::int16_t* blk) {   // idct()'s column pass (t: its row pass's output)
    constexpr int W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
    auto clip = [](int v) { return static_cast<std::int16_t>(std::clamp(v, -256, 255)); };
    for (int c = 0; c < 8; ++c) {
        const int* b = t + c;
        std::int16_t* o = blk + c;
        int x1 = b[32] * 256, x2 = b[48], x3 = b[16], x4 = b[8], x5 = b[56], x6 = b[40], x7 = b[24];
        if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) {
            const std::int16_t v = clip((b[0] + 32) >> 6);
            for (int k = 0; k < 8; ++k) o[8 * k] = v;
            continue;
        }
        int x0 = b[0] * 256 + 8192;
        int x8 = W7 * (x4 + x5) + 4;
        x4 = (x8 + (W1 - W7) * x4) >> 3; x5 = (x8 - (W1 + W7) * x5) >> 3;
        x8 = W3 * (x6 + x7) + 4;
        x6 = (x8 - (W3 - W5) * x6) >> 3; x7 = (x8 - (W3 + W5) * x7) >> 3;
        x8 = x0 + x1; x0 -= x1;
        x1 = W6 * (x3 + x2) + 4;
        x2 = (x1 - (W2 + W6) * x2) >> 3; x3 = (x1 + (W2 - W6) * x3) >> 3;
        x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
        x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
        x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
        o[0] = clip((x7 + x1) >> 14); o[8] = clip((x3 + x2) >> 14); o[16] = clip((x0 + x4) >> 14);
        o[24] = clip((x8 + x6) >> 14); o[32] = clip((x8 - x6) >> 14); o[40] = clip((x0 - x4) >> 14);
        o[48] = clip((x3 - x2) >> 14); o[56] = clip((x7 - x1) >> 14);
    }
}
#if defined(__ARM_NEON)
namespace detail6 {
// the row sets the column pass is specialised on (cheapest first; row 7 holds the mismatch control's blk[63] in 71% of
// the blocks); kSets's first superset of a block's rows is used
constexpr unsigned kSets[] = {0x01, 0x03, 0x81, 0x83, 0x07, 0x87, 0x0F, 0x8F, 0x1F, 0x9F, 0x3F, 0xBF, 0x7F, 0xFF};
struct SetOf {
    std::uint8_t s[256];
    constexpr SetOf() : s{} {
        for (unsigned m = 0; m < 256; ++m)
            for (unsigned k : kSets)
                if ((m & ~k) == 0) { s[m] = std::uint8_t(k); break; }
    }
};
inline constexpr SetOf kSetOf{};
inline void out2(int32x4_t a, int32x4_t b, std::int16_t* o0, std::int16_t* o1) {   // clip((v) >> 14), two rows
    const int16x8_t v = vminq_s16(vmaxq_s16(vcombine_s16(vqshrn_n_s32(a, 14), vqshrn_n_s32(b, 14)), vdupq_n_s16(-256)), vdupq_n_s16(255));
    vst1_s16(o0, vget_low_s16(v));
    vst1_s16(o1, vget_high_s16(v));
}
// idct()'s column pass on four columns: t / o at the first of them (t's row stride S: 8 the natural layout, 4 D4's
// stride-4 halves; o's row stride 8); rows outside M are zero
template <unsigned M, int S = 8>
inline void cols4(const int* t, std::int16_t* o) {
    constexpr int W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
    constexpr bool h0 = M & 1u, h1 = M & 2u, h2 = M & 4u, h3 = M & 8u, h4 = M & 16u, h5 = M & 32u, h6 = M & 64u, h7 = M & 128u;
    const int32x4_t zero = vdupq_n_s32(0), k4 = vdupq_n_s32(4);
    int32x4_t x0 = vdupq_n_s32(8192);   // b[0] * 256 + 8192
    if constexpr (h0) x0 = vaddq_s32(vshlq_n_s32(vld1q_s32(t), 8), x0);
    if constexpr (M == 1u) {   // only row 0: every output of a column is (b[0] * 256 + 8192) >> 14 (idct()'s shortcut)
        const int16x4_t v = vmin_s16(vmax_s16(vqshrn_n_s32(x0, 14), vdup_n_s16(-256)), vdup_n_s16(255));
        for (int k = 0; k < 8; ++k) vst1_s16(o + 8 * k, v);
        return;
    }
    // x4 = b[8] (row 1), x5 = b[56] (row 7): x8 = W7 (x4 + x5) + 4; x4 = (x8 + (W1 - W7) x4) >> 3; x5 = (x8 - x5) >> 3
    int32x4_t a4 = zero, a5 = zero;
    if constexpr (h1 || h7) {
        const int32x4_t i4 = h1 ? vld1q_s32(t + S) : zero, i5 = h7 ? vld1q_s32(t + 7 * S) : zero;
        const int32x4_t x8 = vmlaq_n_s32(k4, h1 && h7 ? vaddq_s32(i4, i5) : h1 ? i4 : i5, W7);
        a4 = vshrq_n_s32(h1 ? vmlaq_n_s32(x8, i4, W1 - W7) : x8, 3);
        a5 = vshrq_n_s32(h7 ? vmlsq_n_s32(x8, i5, W1 + W7) : x8, 3);
    }
    // x6 = b[40] (row 5), x7 = b[24] (row 3): x8 = W3 (x6 + x7) + 4; x6 = (x8 - (W3 - W5) x6) >> 3; x7 = (x8 - x7) >> 3
    int32x4_t b6 = zero, b7 = zero;
    if constexpr (h5 || h3) {
        const int32x4_t i6 = h5 ? vld1q_s32(t + 5 * S) : zero, i7 = h3 ? vld1q_s32(t + 3 * S) : zero;
        const int32x4_t x8 = vmlaq_n_s32(k4, h5 && h3 ? vaddq_s32(i6, i7) : h5 ? i6 : i7, W3);
        b6 = vshrq_n_s32(h5 ? vmlsq_n_s32(x8, i6, W3 - W5) : x8, 3);
        b7 = vshrq_n_s32(h3 ? vmlsq_n_s32(x8, i7, W3 + W5) : x8, 3);
    }
    // x3 = b[16] (row 2), x2 = b[48] (row 6): x1 = W6 (x3 + x2) + 4; x2 = (x1 - x2) >> 3; x3 = (x1 + (W2 - W6) x3) >> 3
    int32x4_t c2 = zero, c3 = zero;
    if constexpr (h2 || h6) {
        const int32x4_t i3 = h2 ? vld1q_s32(t + 2 * S) : zero, i2 = h6 ? vld1q_s32(t + 6 * S) : zero;
        const int32x4_t x1 = vmlaq_n_s32(k4, h2 && h6 ? vaddq_s32(i3, i2) : h2 ? i3 : i2, W6);
        c2 = vshrq_n_s32(h6 ? vmlsq_n_s32(x1, i2, W2 + W6) : x1, 3);
        c3 = vshrq_n_s32(h2 ? vmlaq_n_s32(x1, i3, W2 - W6) : x1, 3);
    }
    // x8 = x0 + x1, x0 -= x1 (x1 = b[32] * 256, row 4)
    int32x4_t e8 = x0, e0 = x0;
    if constexpr (h4) {
        const int32x4_t x1 = vshlq_n_s32(vld1q_s32(t + 4 * S), 8);
        e8 = vaddq_s32(x0, x1);
        e0 = vsubq_s32(x0, x1);
    }
    const int32x4_t x1 = vaddq_s32(a4, b6), x4 = vsubq_s32(a4, b6), x6 = vaddq_s32(a5, b7), x5 = vsubq_s32(a5, b7);
    const int32x4_t x7 = vaddq_s32(e8, c3), x8 = vsubq_s32(e8, c3), x3 = vaddq_s32(e0, c2), xz = vsubq_s32(e0, c2);
    const int32x4_t k128 = vdupq_n_s32(128);
    const int32x4_t y2 = vshrq_n_s32(vmlaq_n_s32(k128, vaddq_s32(x4, x5), 181), 8);
    const int32x4_t y4 = vshrq_n_s32(vmlaq_n_s32(k128, vsubq_s32(x4, x5), 181), 8);
    out2(vaddq_s32(x7, x1), vaddq_s32(x3, y2), o, o + 8);
    out2(vaddq_s32(xz, y4), vaddq_s32(x8, x6), o + 16, o + 24);
    out2(vsubq_s32(x8, x6), vsubq_s32(xz, y4), o + 32, o + 40);
    out2(vsubq_s32(x3, y2), vsubq_s32(x7, x1), o + 48, o + 56);
}
template <unsigned M>
inline void cols(const int* t, std::int16_t* o) { cols4<M>(t, o); cols4<M>(t + 4, o + 4); }
}  // namespace detail6
#endif
// idct_sparse's body on a given row-pass scratch t. Every row the column pass reads is written first (the row loop
// writes each row of `set`; NEON: cols4<set> loads only those rows; elsewhere set is every row)
[[gnu::always_inline]] inline void idct_sparse_on(const std::int16_t* c, unsigned rows, unsigned ac, std::int16_t* out, int* t) {
#if defined(__ARM_NEON)
    const unsigned set = detail6::kSetOf.s[rows & 0xFFu];
#else
    const unsigned set = 0xFFu;   // (idct()'s column pass reads every row)
#endif
    for (int r = 0; r < 8; ++r) {
        if (!((set >> r) & 1u)) continue;
        int* o = t + 8 * r;
        const std::int16_t* b = c + 8 * r;
        if (!((rows >> r) & 1u)) { for (int k = 0; k < 8; ++k) o[k] = 0; }
        else if (!((ac >> r) & 1u)) { const int v = b[0] * 8; for (int k = 0; k < 8; ++k) o[k] = v; }
        else idct_row(b, o);
    }
#if defined(__ARM_NEON)
    switch (set) {
    case 0x01: detail6::cols<0x01>(t, out); break;
    case 0x03: detail6::cols<0x03>(t, out); break;
    case 0x81: detail6::cols<0x81>(t, out); break;
    case 0x83: detail6::cols<0x83>(t, out); break;
    case 0x07: detail6::cols<0x07>(t, out); break;
    case 0x87: detail6::cols<0x87>(t, out); break;
    case 0x0F: detail6::cols<0x0F>(t, out); break;
    case 0x8F: detail6::cols<0x8F>(t, out); break;
    case 0x1F: detail6::cols<0x1F>(t, out); break;
    case 0x9F: detail6::cols<0x9F>(t, out); break;
    case 0x3F: detail6::cols<0x3F>(t, out); break;
    case 0xBF: detail6::cols<0xBF>(t, out); break;
    case 0x7F: detail6::cols<0x7F>(t, out); break;
    default: detail6::cols<0xFF>(t, out); break;
    }
#else
    idct_cols_ref(t, out);
#endif
}
inline void idct_sparse(const std::int16_t* c, unsigned rows, unsigned ac, std::int16_t* out) {
    alignas(16) int t[64];
    idct_sparse_on(c, rows, ac, out, t);
}
// B3_MPEG_NOINIT -- an automatic variable left out of the build's -ftrivial-auto-var-init=zero (the Vita's GEN_FLAGS:
// idct_sparse's scratch is a 256-byte memset a coded block, ~3700 a picture, none of it read; see idct_sparse_on).
#if defined(__has_attribute)
#if __has_attribute(uninitialized)
#define B3_MPEG_NOINIT __attribute__((uninitialized))
#endif
#endif
#ifndef B3_MPEG_NOINIT
#define B3_MPEG_NOINIT
#endif
// idct_sparse without the scratch's fill (the same values: idct_sparse_on); B3NATIVE_MPEG_IDCT_NOZERO
inline void idct_sparse_nz(const std::int16_t* c, unsigned rows, unsigned ac, std::int16_t* out) {
    alignas(16) int t[64] B3_MPEG_NOINIT;
    idct_sparse_on(c, rows, ac, out, t);
}

// idct_sparse with the row pass on NEON, four rows at once (B3NATIVE_MPEG_IDCT4).
namespace detail4 {
#if defined(__ARM_NEON)
// four rows (c: the first, row stride 8) to tl (columns 0-3) / tr (columns 4-7), stride 4
inline void rows4(const std::int16_t* c, int* tl, int* tr) {
    constexpr std::int16_t W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
    const int16x8x4_t v = vld4q_s16(c);   // val[j] = r0 cj, r0 cj+4, r1 cj, r1 cj+4, r2 cj, r2 cj+4, r3 cj, r3 cj+4
    const int16x8x2_t p = vuzpq_s16(v.val[0], v.val[1]);   // val[0]: column 0 | column 1, val[1]: column 4 | column 5
    const int16x8x2_t q = vuzpq_s16(v.val[2], v.val[3]);   // val[0]: column 2 | column 3, val[1]: column 6 | column 7
    const int16x4_t b0 = vget_low_s16(p.val[0]), b1 = vget_high_s16(p.val[0]), b4 = vget_low_s16(p.val[1]), b5 = vget_high_s16(p.val[1]);
    const int16x4_t b2 = vget_low_s16(q.val[0]), b3 = vget_high_s16(q.val[0]), b6 = vget_low_s16(q.val[1]), b7 = vget_high_s16(q.val[1]);
    const int32x4_t k128 = vdupq_n_s32(128);
    const int32x4_t x0 = vaddq_s32(vshll_n_s16(b0, 11), k128);   // b[0] * 2048 + 128
    const int32x4_t x1 = vshll_n_s16(b4, 11);                    // b[4] * 2048
    const int32x4_t x4 = vmlal_n_s16(vmull_n_s16(b1, W1), b7, W7);   // + (W1 - W7) b1
    const int32x4_t x5 = vmlsl_n_s16(vmull_n_s16(b1, W7), b7, W1);   // - b7
    const int32x4_t x6 = vmlal_n_s16(vmull_n_s16(b5, W5), b3, W3);   // - (W3 - W5) b5
    const int32x4_t x7 = vmlsl_n_s16(vmull_n_s16(b5, W3), b3, W5);   // - b3
    const int32x4_t x2 = vmlsl_n_s16(vmull_n_s16(b2, W6), b6, W2);   // - b6
    const int32x4_t x3 = vmlal_n_s16(vmull_n_s16(b2, W2), b6, W6);   // + (W2 - W6) b2
    const int32x4_t e8 = vaddq_s32(x0, x1), e0 = vsubq_s32(x0, x1);
    const int32x4_t s1 = vaddq_s32(x4, x6), s4 = vsubq_s32(x4, x6), s6 = vaddq_s32(x5, x7), s5 = vsubq_s32(x5, x7);
    const int32x4_t s7 = vaddq_s32(e8, x3), s8 = vsubq_s32(e8, x3), s3 = vaddq_s32(e0, x2), s0 = vsubq_s32(e0, x2);
    const int32x4_t y2 = vshrq_n_s32(vmlaq_n_s32(k128, vaddq_s32(s4, s5), 181), 8);
    const int32x4_t y4 = vshrq_n_s32(vmlaq_n_s32(k128, vsubq_s32(s4, s5), 181), 8);
    int32x4x4_t L, R;
    L.val[0] = vshrq_n_s32(vaddq_s32(s7, s1), 8);
    L.val[1] = vshrq_n_s32(vaddq_s32(s3, y2), 8);
    L.val[2] = vshrq_n_s32(vaddq_s32(s0, y4), 8);
    L.val[3] = vshrq_n_s32(vaddq_s32(s8, s6), 8);
    R.val[0] = vshrq_n_s32(vsubq_s32(s8, s6), 8);
    R.val[1] = vshrq_n_s32(vsubq_s32(s0, y4), 8);
    R.val[2] = vshrq_n_s32(vsubq_s32(s3, y2), 8);
    R.val[3] = vshrq_n_s32(vsubq_s32(s7, s1), 8);
    vst4q_s32(tl, L);   // tl[4 i + j] = row i's output j
    vst4q_s32(tr, R);
}
// one row r (b: its coefficients) idct_sparse's scalar way, to tl / tr (its place in the stride-4 layout)
inline void row1(const std::int16_t* b, unsigned rows, unsigned ac, int r, int* tl, int* tr) {
    int o[8] B3_MPEG_NOINIT;   // (every element written below)
    if (!((rows >> r) & 1u)) { for (int k = 0; k < 8; ++k) o[k] = 0; }
    else if (!((ac >> r) & 1u)) { const int v = b[0] * 8; for (int k = 0; k < 8; ++k) o[k] = v; }
    else idct_row(b, o);
    for (int k = 0; k < 4; ++k) { tl[k] = o[k]; tr[k] = o[4 + k]; }
}
template <unsigned M>
inline void cols(const int* t, std::int16_t* o) { detail6::cols4<M, 4>(t, o); detail6::cols4<M, 4>(t + 32, o + 4); }
#else
// rows4's arithmetic in scalar code (the PC): four rows to tl / tr, stride 4
inline void rows4_ref(const std::int16_t* c, int* tl, int* tr) {
    constexpr int W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
    for (int i = 0; i < 4; ++i) {
        const std::int16_t* b = c + 8 * i;
        const int x0 = b[0] * 2048 + 128, x1 = b[4] * 2048;
        const int x4 = W1 * b[1] + W7 * b[7], x5 = W7 * b[1] - W1 * b[7];
        const int x6 = W5 * b[5] + W3 * b[3], x7 = W3 * b[5] - W5 * b[3];
        const int x2 = W6 * b[2] - W2 * b[6], x3 = W2 * b[2] + W6 * b[6];
        const int e8 = x0 + x1, e0 = x0 - x1;
        const int s1 = x4 + x6, s4 = x4 - x6, s6 = x5 + x7, s5 = x5 - x7;
        const int s7 = e8 + x3, s8 = e8 - x3, s3 = e0 + x2, s0 = e0 - x2;
        const int y2 = (181 * (s4 + s5) + 128) >> 8, y4 = (181 * (s4 - s5) + 128) >> 8;
        int* l = tl + 4 * i;
        int* r = tr + 4 * i;
        l[0] = (s7 + s1) >> 8; l[1] = (s3 + y2) >> 8; l[2] = (s0 + y4) >> 8; l[3] = (s8 + s6) >> 8;
        r[0] = (s8 - s6) >> 8; r[1] = (s0 - y4) >> 8; r[2] = (s3 - y2) >> 8; r[3] = (s7 - s1) >> 8;
    }
}
// idct_cols_ref on the stride-4 layout
inline void cols_ref(const int* t, std::int16_t* blk) {
    constexpr int W1 = 2841, W2 = 2676, W3 = 2408, W5 = 1609, W6 = 1108, W7 = 565;
    auto clip = [](int v) { return static_cast<std::int16_t>(std::clamp(v, -256, 255)); };
    for (int c = 0; c < 8; ++c) {
        const int* b = c < 4 ? t + c : t + 32 + (c - 4);   // row r at b[4 r]
        std::int16_t* o = blk + c;
        int x1 = b[16] * 256, x2 = b[24], x3 = b[8], x4 = b[4], x5 = b[28], x6 = b[20], x7 = b[12];
        if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) {
            const std::int16_t v = clip((b[0] + 32) >> 6);
            for (int k = 0; k < 8; ++k) o[8 * k] = v;
            continue;
        }
        int x0 = b[0] * 256 + 8192;
        int x8 = W7 * (x4 + x5) + 4;
        x4 = (x8 + (W1 - W7) * x4) >> 3; x5 = (x8 - (W1 + W7) * x5) >> 3;
        x8 = W3 * (x6 + x7) + 4;
        x6 = (x8 - (W3 - W5) * x6) >> 3; x7 = (x8 - (W3 + W5) * x7) >> 3;
        x8 = x0 + x1; x0 -= x1;
        x1 = W6 * (x3 + x2) + 4;
        x2 = (x1 - (W2 + W6) * x2) >> 3; x3 = (x1 + (W2 - W6) * x3) >> 3;
        x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
        x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
        x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
        o[0] = clip((x7 + x1) >> 14); o[8] = clip((x3 + x2) >> 14); o[16] = clip((x0 + x4) >> 14);
        o[24] = clip((x8 + x6) >> 14); o[32] = clip((x8 - x6) >> 14); o[40] = clip((x0 - x4) >> 14);
        o[48] = clip((x3 - x2) >> 14); o[56] = clip((x7 - x1) >> 14);
    }
}
#endif
}  // namespace detail4
// idct_sparse_on's equal on the stride-4 scratch t (64 ints).
[[gnu::always_inline]] inline void idct_sparse4_on(const std::int16_t* c, unsigned rows, unsigned ac, std::int16_t* out, int* t) {
#if defined(__ARM_NEON)
    const unsigned set = detail6::kSetOf.s[rows & 0xFFu];   // (always holds row 0)
    if (set & 0x0Eu) detail4::rows4(c, t, t + 32);
    else detail4::row1(c, rows, ac, 0, t, t + 32);
    if (set & 0x70u) detail4::rows4(c + 32, t + 16, t + 48);
    else if (set & 0x80u) detail4::row1(c + 56, rows, ac, 7, t + 28, t + 60);
    switch (set) {
    case 0x01: detail4::cols<0x01>(t, out); break;
    case 0x03: detail4::cols<0x03>(t, out); break;
    case 0x81: detail4::cols<0x81>(t, out); break;
    case 0x83: detail4::cols<0x83>(t, out); break;
    case 0x07: detail4::cols<0x07>(t, out); break;
    case 0x87: detail4::cols<0x87>(t, out); break;
    case 0x0F: detail4::cols<0x0F>(t, out); break;
    case 0x8F: detail4::cols<0x8F>(t, out); break;
    case 0x1F: detail4::cols<0x1F>(t, out); break;
    case 0x9F: detail4::cols<0x9F>(t, out); break;
    case 0x3F: detail4::cols<0x3F>(t, out); break;
    case 0xBF: detail4::cols<0xBF>(t, out); break;
    case 0x7F: detail4::cols<0x7F>(t, out); break;
    default: detail4::cols<0xFF>(t, out); break;
    }
#else
    (void)rows;
    (void)ac;
    detail4::rows4_ref(c, t, t + 32);
    detail4::rows4_ref(c + 32, t + 16, t + 48);
    detail4::cols_ref(t, out);
#endif
}
// B3NATIVE_MPEG_IDCT4 (the scratch zero-filled under GEN_FLAGS, as idct_sparse's) and with B3NATIVE_MPEG_IDCT_NOZERO on
// too (the scratch not filled, as idct_sparse_nz's)
inline void idct_sparse4(const std::int16_t* c, unsigned rows, unsigned ac, std::int16_t* out) {
    alignas(16) int t[64];
    idct_sparse4_on(c, rows, ac, out, t);
}
inline void idct_sparse4_nz(const std::int16_t* c, unsigned rows, unsigned ac, std::int16_t* out) {
    alignas(16) int t[64] B3_MPEG_NOINIT;
    idct_sparse4_on(c, rows, ac, out, t);
}

// CSC: the chroma terms of one Cb / Cr sample (each serves four pixels), then one pixel's RGBA
struct CscChroma {
    int cr4, cr5, cb4, cb5;
};
inline CscChroma csc_chroma(int cb, int cr) {
    const int cr1 = cr - 128, cb1 = cb - 128;
    return {(0x0CC * cr1) & ~0x3F, (0x068 * cr1) & ~0x3F, (0x032 * cb1) & ~0x3F, (0x102 * cb1) & ~0x3F};
}
inline void csc_pixel(int y, const CscChroma& c, int th0, int th1, std::uint8_t* rgba) {
    const int y3 = (0x095 * (y - 16)) & ~0x3F;
    auto fin = [](int v) {   // s12.1 (in 1/128 units, low 6 bits zero): round off bit 0, clip to u8
        v >>= 6;
        v = (v + 1) >> 1;
        return v < 0 ? 0 : v > 255 ? 255 : v;
    };
    int R = fin(y3 + c.cr4), G = fin(y3 - c.cb4 - c.cr5), B = fin(y3 + c.cb5), A;
    if (R < th0 && G < th0 && B < th0) { R = G = B = 0; A = 0; }
    else if (R < th1 && G < th1 && B < th1) A = 0x40;
    else A = 0x80;
    rgba[0] = static_cast<std::uint8_t>(R);
    rgba[1] = static_cast<std::uint8_t>(G);
    rgba[2] = static_cast<std::uint8_t>(B);
    rgba[3] = static_cast<std::uint8_t>(A);
}

// sixteen pixels of one row (y[0..15], their chroma cb[0..7] / cr[0..7], one sample a pixel pair) to RGBA with
// thresholds 0 / 0 (alpha 0x80 throughout: R, G, B are never below 0), as csc_chroma + csc_pixel.
inline void csc_row16_ref(const std::uint8_t* y, const std::uint8_t* cb, const std::uint8_t* cr, std::uint8_t* out) {
    for (int x = 0; x < 16; ++x) csc_pixel(y[x], csc_chroma(cb[x / 2], cr[x / 2]), 0, 0, out + 4 * x);
}
#if defined(__ARM_NEON)
inline void csc_row16_neon(const std::uint8_t* y, const std::uint8_t* cb, const std::uint8_t* cr, std::uint8_t* out) {
    // (k * v) >> 6 for eight int16 values (the product in 32 bits)
    auto mulsh = [](int16x8_t v, int k) {
        const int32x4_t lo = vshrq_n_s32(vmull_n_s16(vget_low_s16(v), static_cast<std::int16_t>(k)), 6);
        const int32x4_t hi = vshrq_n_s32(vmull_n_s16(vget_high_s16(v), static_cast<std::int16_t>(k)), 6);
        return vcombine_s16(vmovn_s32(lo), vmovn_s32(hi));
    };
    const uint8x16_t yv = vld1q_u8(y);
    const int16x8_t y0 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(yv))), vdupq_n_s16(16));
    const int16x8_t y1 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(yv))), vdupq_n_s16(16));
    const int16x8_t Y0 = mulsh(y0, 0x095), Y1 = mulsh(y1, 0x095);
    const int16x8_t cb1 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(cb))), vdupq_n_s16(128));
    const int16x8_t cr1 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(cr))), vdupq_n_s16(128));
    const int16x8_t cr4 = mulsh(cr1, 0x0CC), cr5 = mulsh(cr1, 0x068), cb4 = mulsh(cb1, 0x032), cb5 = mulsh(cb1, 0x102);
    // each chroma term serves two pixels: duplicated lane by lane (zip with itself): [0] pixels 0-7, [1] pixels 8-15
    const int16x8x2_t R = vzipq_s16(cr4, cr4), Bt = vzipq_s16(cb5, cb5);
    const int16x8_t g = vaddq_s16(cb4, cr5);
    const int16x8x2_t G = vzipq_s16(g, g);
    uint8x16x4_t px;
    px.val[0] = vcombine_u8(vqmovun_s16(vrhaddq_s16(Y0, R.val[0])), vqmovun_s16(vrhaddq_s16(Y1, R.val[1])));
    px.val[1] = vcombine_u8(vqmovun_s16(vrhaddq_s16(Y0, vnegq_s16(G.val[0]))), vqmovun_s16(vrhaddq_s16(Y1, vnegq_s16(G.val[1]))));
    px.val[2] = vcombine_u8(vqmovun_s16(vrhaddq_s16(Y0, Bt.val[0])), vqmovun_s16(vrhaddq_s16(Y1, Bt.val[1])));
    px.val[3] = vdupq_n_u8(0x80);
    vst4q_u8(out, px);
}

// two rows sharing one chroma row (y0 / y1: 16 pixels each, cb / cr: their 8 samples) to the strips' RGBA (out0 / out1,
// alpha 0x80) and, when given, the linear image's (alpha 0xFF, FE-7's linear16)
//    (0x102 cb1) >> 6 = (0x81 cb1) >> 5 (|0x81 cb1| <= 16512): floor((258 x) / 64) = floor((129 x) / 32);
//    the chroma terms once (Y - 38 + C = Y + (C - 38));
template <bool kAcc, bool kStrips = true>
inline void csc_rows32_neon_t(const std::uint8_t* y0, const std::uint8_t* y1, const std::uint8_t* cb, const std::uint8_t* cr,
                              std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* lin0, std::uint8_t* lin1, uint16x8_t* acc) {
    const int16x8_t cb1 = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(cb), vdup_n_u8(128)));
    const int16x8_t cr1 = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(cr), vdup_n_u8(128)));
    const int16x8_t k38 = vdupq_n_s16(38);
    const int16x8_t rc = vsubq_s16(vshrq_n_s16(vmulq_n_s16(cr1, 0x0CC), 6), k38);
    const int16x8_t gc = vsubq_s16(vnegq_s16(vaddq_s16(vshrq_n_s16(vmulq_n_s16(cb1, 0x032), 6), vshrq_n_s16(vmulq_n_s16(cr1, 0x068), 6))), k38);
    const int16x8_t bc = vsubq_s16(vshrq_n_s16(vmulq_n_s16(cb1, 0x081), 5), k38);
    // each chroma term serves two pixels of a row: [0] pixels 0-7, [1] pixels 8-15
    const int16x8x2_t R = vzipq_s16(rc, rc), G = vzipq_s16(gc, gc), B = vzipq_s16(bc, bc);
    const uint16x8_t k48 = vdupq_n_u16(48);
    const uint8x8_t k149 = vdup_n_u8(149);
    auto row = [&](const std::uint8_t* yp, std::uint8_t* out, std::uint8_t* lin) {
        const uint8x16_t yv = vld1q_u8(yp);
        const int16x8_t Y0 = vreinterpretq_s16_u16(vshrq_n_u16(vmlal_u8(k48, vget_low_u8(yv), k149), 6));
        const int16x8_t Y1 = vreinterpretq_s16_u16(vshrq_n_u16(vmlal_u8(k48, vget_high_u8(yv), k149), 6));
        uint8x16x4_t px;
        px.val[0] = vcombine_u8(vqmovun_s16(vrhaddq_s16(Y0, R.val[0])), vqmovun_s16(vrhaddq_s16(Y1, R.val[1])));
        px.val[1] = vcombine_u8(vqmovun_s16(vrhaddq_s16(Y0, G.val[0])), vqmovun_s16(vrhaddq_s16(Y1, G.val[1])));
        px.val[2] = vcombine_u8(vqmovun_s16(vrhaddq_s16(Y0, B.val[0])), vqmovun_s16(vrhaddq_s16(Y1, B.val[1])));
        if constexpr (kStrips) {
            px.val[3] = vdupq_n_u8(0x80);
            vst4q_u8(out, px);
        } else {
            (void)out;
        }
        if (lin) {
            px.val[3] = vdupq_n_u8(0xFF);   // (linear16: min(255, 2 x 0x80))
            vst4q_u8(lin, px);
        }
        if constexpr (kAcc) {
            acc[0] = vpadalq_u8(acc[0], px.val[0]);
            acc[1] = vpadalq_u8(acc[1], px.val[1]);
            acc[2] = vpadalq_u8(acc[2], px.val[2]);
        }
    };
    row(y0, out0, lin0);
    row(y1, out1, lin1);
}
inline void csc_rows32_neon(const std::uint8_t* y0, const std::uint8_t* y1, const std::uint8_t* cb, const std::uint8_t* cr,
                            std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* lin0, std::uint8_t* lin1) {
    csc_rows32_neon_t<false>(y0, y1, cb, cr, out0, out1, lin0, lin1, nullptr);
}
#endif

}  // namespace b3native::mpeg_dsp

#endif
