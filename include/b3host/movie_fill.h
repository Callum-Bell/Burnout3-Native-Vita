// movie_fill.h -- the side fill's blurred copy of a picture (src/b3replay/view.cpp fill_blur: an 8 x 8 box average to
// (w / 8) x (h / 8), then four [1 2 1] passes, horizontal / vertical in turn, edges clamped, then + 0.5 and truncated to a
// byte) in integers, exactly.
// Why it is exact: with w and h multiples of 8 (and at least 32) every box is 8 x 8, so a box average is S / 64 with
// S <= 255 x 64: exact in float. Each pass maps units of 2^-(6 + 2p) to 2^-(8 + 2p) and stays a weighted average, so every
// value is an integer below 255 x 2^14 < 2^24 in those units: no rounding anywhere. After the passes the value is
// M / 16384; the byte is floor((M + 8192) / 16384). So the integer form gives fill_blur's bytes (checked on every disc movie
// picture; B3_FILL_CHECK=1 on the device).
// Used by view.cpp's fill_blur (B3NATIVE_FILL_INT, default 1) and by the movie worker (B3NATIVE_MOVIE_FILL, default 1:
// MovieImage::fill, src/native/mpeg2_decoder.cpp).
#ifndef B3HOST_MOVIE_FILL_H
#define B3HOST_MOVIE_FILL_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace b3host::movie_fill {

// the sizes the integer form is exact for (fill_blur's ow = max(4, w / 8) is then w / 8)
inline bool exact_int(int w, int h) { return w >= 32 && h >= 32 && (w & 7) == 0 && (h & 7) == 0; }

// one band of 8 rows (row0, rows `stride` bytes apart) of `npx` pixels (a multiple of 8): the RGBA sums of its 8 x 8
// boxes into s[4 bx + k], bx = 0 .. npx / 8 - 1 (u16: at most 255 x 64)
inline void band8(const std::uint8_t* row0, std::size_t stride, int npx, std::uint16_t* s) {
    int x = 0;
#if defined(__ARM_NEON)
    for (; x + 16 <= npx; x += 16) {   // two boxes at once: VLD4 (the channels apart), pairwise add-accumulate a row
        uint16x8_t acc[4] = {vdupq_n_u16(0), vdupq_n_u16(0), vdupq_n_u16(0), vdupq_n_u16(0)};
        for (int r = 0; r < 8; ++r) {
            const uint8x16x4_t v = vld4q_u8(row0 + std::size_t(r) * stride + std::size_t(x) * 4u);
            for (int k = 0; k < 4; ++k) acc[k] = vpadalq_u8(acc[k], v.val[k]);
        }
        std::uint16_t* o = s + std::size_t(x / 8) * 4u;
        for (int k = 0; k < 4; ++k) {
            const uint32x4_t q = vpaddlq_u16(acc[k]);   // pixels 0-3, 4-7, 8-11, 12-15
            const uint32x2_t b = vpadd_u32(vget_low_u32(q), vget_high_u32(q));   // pixels 0-7, 8-15
            o[k] = std::uint16_t(vget_lane_u32(b, 0));
            o[4 + k] = std::uint16_t(vget_lane_u32(b, 1));
        }
    }
#endif
    for (; x + 8 <= npx; x += 8) {
        std::uint32_t lo = 0, hi = 0;   // R + B, G + A in 16-bit lanes (64 x 255 fits)
        for (int r = 0; r < 8; ++r) {
            const std::uint8_t* p = row0 + std::size_t(r) * stride + std::size_t(x) * 4u;
            for (int i = 0; i < 8; ++i) {
                std::uint32_t v;
                std::memcpy(&v, p + 4 * i, 4);
                lo += v & 0x00FF00FFu;
                hi += (v >> 8) & 0x00FF00FFu;
            }
        }
        std::uint16_t* o = s + std::size_t(x / 8) * 4u;
        o[0] = std::uint16_t(lo & 0xFFFFu);
        o[1] = std::uint16_t(hi & 0xFFFFu);
        o[2] = std::uint16_t(lo >> 16);
        o[3] = std::uint16_t(hi >> 16);
    }
}

// the whole picture's box sums (exact_int(w, h)): s[4 (by ow + bx) + k], ow = w / 8
inline void sums(const std::uint8_t* rgba, int w, int h, std::uint16_t* s) {
    const int ow = w / 8, oh = h / 8;
    for (int by = 0; by < oh; ++by) band8(rgba + std::size_t(by) * 8u * std::size_t(w) * 4u, std::size_t(w) * 4u, w, s + std::size_t(by) * std::size_t(ow) * 4u);
}

// the four [1 2 1] passes on the sums and the bytes (ow * oh * 4); returns the smallest alpha byte
inline std::uint8_t blur(const std::uint16_t* s, int ow, int oh, std::uint8_t* out) {
    const std::size_t n = std::size_t(ow) * std::size_t(oh) * 4u;
    // the passes' two buffers kept per thread (no 2 x 80 KB allocation and zero fill a picture); every lane of both
    // is written before it is read
    static thread_local std::vector<std::uint32_t> a, b;
    a.assign(s, s + n);
    b.resize(n);
    const std::size_t row = std::size_t(ow) * 4u;
    for (int pass = 0; pass < 4; ++pass) {
        if ((pass & 1) == 0) {   // horizontal: each lane with the same channel of the pixels left and right (edges clamped)
            for (int y = 0; y < oh; ++y) {
                const std::uint32_t* r = a.data() + std::size_t(y) * row;
                std::uint32_t* o = b.data() + std::size_t(y) * row;
                for (std::size_t i = 0; i < 4; ++i) o[i] = 3u * r[i] + r[i + 4];   // (x 0: a[0] + 2 a[0] + a[1])
                for (std::size_t i = 4; i + 4 < row; ++i) o[i] = r[i - 4] + 2u * r[i] + r[i + 4];
                for (std::size_t i = row - 4; i < row; ++i) o[i] = r[i - 4] + 3u * r[i];
            }
        } else {   // vertical: the rows above and below (edges clamped)
            for (int y = 0; y < oh; ++y) {
                const std::uint32_t* rm = a.data() + std::size_t(std::max(0, y - 1)) * row;
                const std::uint32_t* rc = a.data() + std::size_t(y) * row;
                const std::uint32_t* rp = a.data() + std::size_t(std::min(oh - 1, y + 1)) * row;
                std::uint32_t* o = b.data() + std::size_t(y) * row;
                for (std::size_t i = 0; i < row; ++i) o[i] = rm[i] + 2u * rc[i] + rp[i];
            }
        }
        a.swap(b);
    }
    std::uint8_t amin = 255;
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = std::uint8_t(std::min<std::uint32_t>(255u, (a[i] + 8192u) >> 14));
        if ((i & 3) == 3) amin = std::min(amin, out[i]);
    }
    return amin;
}

// B3NATIVE_FILL_NEON (src/native/mpeg2_decoder.cpp): blur()'s bytes and smallest alpha with the passes fused over a rolling
// row buffer (7 rows of ow x 4 u32, kept per thread). The passes are H, V, H, V, each linear with its own edge clamp; H and V
// act on different axes, so they commute exactly in integers and H H V V is computed instead (each row through both
// horizontal passes into a ring of 3, then each vertical pass from a ring, the last with + 8192 >> 14). Sums stay below
// 16320 x 4^4 = 4177920 < 2^32. One uint32x4 a pixel on NEON; plain loops otherwise (the same order, for the PC test).
namespace fused_detail {
// o = [1 2 1] across pixels of a row of u16 sums (edges clamped)
inline void h_u16(const std::uint16_t* a, int ow, std::uint32_t* o) {
#if defined(__ARM_NEON)
    uint32x4_t l = vmovl_u16(vld1_u16(a)), c = l;
    for (int x = 0; x < ow; ++x) {
        const uint32x4_t r = vmovl_u16(vld1_u16(a + 4u * std::size_t(x + 1 < ow ? x + 1 : x)));
        vst1q_u32(o + 4u * std::size_t(x), vaddq_u32(vaddq_u32(l, r), vshlq_n_u32(c, 1)));
        l = c;
        c = r;
    }
#else
    for (int x = 0; x < ow; ++x) {
        const std::size_t pl = 4u * std::size_t(x > 0 ? x - 1 : 0), pc = 4u * std::size_t(x), pr = 4u * std::size_t(x + 1 < ow ? x + 1 : x);
        for (std::size_t k = 0; k < 4; ++k) o[pc + k] = std::uint32_t(a[pl + k]) + 2u * std::uint32_t(a[pc + k]) + std::uint32_t(a[pr + k]);
    }
#endif
}
// o = [1 2 1] across pixels of a row of u32 values (edges clamped)
inline void h_u32(const std::uint32_t* a, int ow, std::uint32_t* o) {
#if defined(__ARM_NEON)
    uint32x4_t l = vld1q_u32(a), c = l;
    for (int x = 0; x < ow; ++x) {
        const uint32x4_t r = vld1q_u32(a + 4u * std::size_t(x + 1 < ow ? x + 1 : x));
        vst1q_u32(o + 4u * std::size_t(x), vaddq_u32(vaddq_u32(l, r), vshlq_n_u32(c, 1)));
        l = c;
        c = r;
    }
#else
    for (int x = 0; x < ow; ++x) {
        const std::size_t pl = 4u * std::size_t(x > 0 ? x - 1 : 0), pc = 4u * std::size_t(x), pr = 4u * std::size_t(x + 1 < ow ? x + 1 : x);
        for (std::size_t k = 0; k < 4; ++k) o[pc + k] = a[pl + k] + 2u * a[pc + k] + a[pr + k];
    }
#endif
}
// o = rm + 2 rc + rp over `row` lanes (a multiple of 4)
inline void v_u32(const std::uint32_t* rm, const std::uint32_t* rc, const std::uint32_t* rp, std::size_t row, std::uint32_t* o) {
#if defined(__ARM_NEON)
    for (std::size_t i = 0; i < row; i += 4)
        vst1q_u32(o + i, vaddq_u32(vaddq_u32(vld1q_u32(rm + i), vld1q_u32(rp + i)), vshlq_n_u32(vld1q_u32(rc + i), 1)));
#else
    for (std::size_t i = 0; i < row; ++i) o[i] = rm[i] + 2u * rc[i] + rp[i];
#endif
}
// the bytes of (rm + 2 rc + rp + 8192) >> 14 (clamped to 255, as blur()) over `row` lanes; returns the smallest alpha
// byte (lanes 3 mod 4) of the row, at most 255
inline std::uint8_t v_out(const std::uint32_t* rm, const std::uint32_t* rc, const std::uint32_t* rp, std::size_t row, std::uint8_t* out) {
#if defined(__ARM_NEON)
    const uint32x4_t rnd = vdupq_n_u32(8192u);
    uint32x4_t mn = vdupq_n_u32(255u);
    std::size_t i = 0;
    for (; i + 8 <= row; i += 8) {   // two pixels: the u32 sums narrowed with saturation (min(255, v), as blur())
        const uint32x4_t s0 = vshrq_n_u32(vaddq_u32(vaddq_u32(vaddq_u32(vld1q_u32(rm + i), vld1q_u32(rp + i)), vshlq_n_u32(vld1q_u32(rc + i), 1)), rnd), 14);
        const uint32x4_t s1 = vshrq_n_u32(vaddq_u32(vaddq_u32(vaddq_u32(vld1q_u32(rm + i + 4), vld1q_u32(rp + i + 4)), vshlq_n_u32(vld1q_u32(rc + i + 4), 1)), rnd), 14);
        mn = vminq_u32(mn, vminq_u32(s0, s1));
        vst1_u8(out + i, vqmovn_u16(vcombine_u16(vqmovn_u32(s0), vqmovn_u32(s1))));
    }
    if (i < row) {   // an odd ow: the last pixel
        const uint32x4_t s0 = vshrq_n_u32(vaddq_u32(vaddq_u32(vaddq_u32(vld1q_u32(rm + i), vld1q_u32(rp + i)), vshlq_n_u32(vld1q_u32(rc + i), 1)), rnd), 14);
        mn = vminq_u32(mn, s0);
        const uint16x4_t h = vqmovn_u32(s0);
        std::uint8_t t[8];
        vst1_u8(t, vqmovn_u16(vcombine_u16(h, h)));
        std::memcpy(out + i, t, 4);
    }
    return std::uint8_t(vgetq_lane_u32(mn, 3));
#else
    std::uint8_t amin = 255;
    for (std::size_t i = 0; i < row; ++i) {
        out[i] = std::uint8_t(std::min<std::uint32_t>(255u, (rm[i] + 2u * rc[i] + rp[i] + 8192u) >> 14));
        if ((i & 3) == 3) amin = std::min(amin, out[i]);
    }
    return amin;
#endif
}
}  // namespace fused_detail

// blur()'s bytes and return value, fused (see above); ow, oh >= 1 as blur() (exact_int: >= 4)
inline std::uint8_t blur_fused(const std::uint16_t* s, int ow, int oh, std::uint8_t* out) {
    namespace d = fused_detail;
    const std::size_t row = std::size_t(ow) * 4u;
    static thread_local std::vector<std::uint32_t> buf;   // grows to the largest picture once, never shrinks
    if (buf.size() < 7u * row) buf.resize(7u * row);
    std::uint32_t* const tmp = buf.data();
    std::uint32_t* const hh[3] = {tmp + row, tmp + 2u * row, tmp + 3u * row};   // H H of sum row k in hh[k % 3]
    std::uint32_t* const v1[3] = {tmp + 4u * row, tmp + 5u * row, tmp + 6u * row};   // V of the H H rows: row k in v1[k % 3]
    const auto up = [](int k) { return k > 0 ? k - 1 : 0; };
    const auto dn = [oh](int k) { return k + 1 < oh ? k + 1 : k; };
    std::uint8_t amin = 255;
    int nh = 0, nv = 0;   // the next H H row / V row to make
    for (int y = 0; y < oh; ++y) {
        // v1 rows up to dn(y) (each needs the H H rows up(k) .. dn(k); making H H row k + 1 overwrites row k - 2, making
        // V row k overwrites row k - 3: neither is read again)
        while (nv <= dn(y)) {
            while (nh <= dn(nv)) {
                d::h_u16(s + std::size_t(nh) * row, ow, tmp);
                d::h_u32(tmp, ow, hh[nh % 3]);
                ++nh;
            }
            d::v_u32(hh[up(nv) % 3], hh[nv % 3], hh[dn(nv) % 3], row, v1[nv % 3]);
            ++nv;
        }
        amin = std::min(amin, d::v_out(v1[up(y) % 3], v1[y % 3], v1[dn(y) % 3], row, out + std::size_t(y) * row));
    }
    return amin;
}

// fill_blur's bytes of an exact_int picture (out: (w / 8) x (h / 8) x 4)
inline std::uint8_t make(const std::uint8_t* rgba, int w, int h, std::uint8_t* out) {
    std::vector<std::uint16_t> s(std::size_t(w / 8) * std::size_t(h / 8) * 4u);
    sums(rgba, w, h, s.data());
    return blur(s.data(), w / 8, h / 8, out);
}

}  // namespace b3host::movie_fill

#endif
