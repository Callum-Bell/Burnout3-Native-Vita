// movie_csc.h -- a movie picture's Y / Cb / Cr planes to the linear RGBA image the renderer samples, on the CPU, with the
// IPU's colour conversion as the movie worker runs it (src/native/mpeg_dsp.h csc_chroma + csc_pixel, thresholds 0 / 0) and
// the feed's alpha (0x80 -> 0xFF), for pictures whose sides are multiples of 16. The reference for the GPU conversion
// (vita/shaders/movie_csc_f.cg: the same terms in floats, exact) and the fallback of Device::update_texture_yuv. Planes: Y
// w x h, then Cb, then Cr, (w / 2) x (h / 2) each (b3host/movie_image.h set_planes).
#ifndef B3HOST_MOVIE_CSC_H
#define B3HOST_MOVIE_CSC_H

#include <cstddef>
#include <cstdint>

namespace b3host {

inline void movie_csc_ref(const std::uint8_t* planes, int w, int h, std::uint8_t* rgba) {
    const std::uint8_t* Y = planes;
    const std::uint8_t* Cb = planes + std::size_t(w) * std::size_t(h);
    const std::uint8_t* Cr = Cb + std::size_t(w / 2) * std::size_t(h / 2);
    auto fin = [](int v) {   // (multiples of 64: >> 6 exact, then round off bit 0, clip)
        v >>= 6;
        v = (v + 1) >> 1;
        return std::uint8_t(v < 0 ? 0 : v > 255 ? 255 : v);
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const std::size_t c = std::size_t(y / 2) * std::size_t(w / 2) + std::size_t(x / 2);
            const int cr1 = int(Cr[c]) - 128, cb1 = int(Cb[c]) - 128;
            const int cr4 = (0x0CC * cr1) & ~0x3F, cr5 = (0x068 * cr1) & ~0x3F, cb4 = (0x032 * cb1) & ~0x3F, cb5 = (0x102 * cb1) & ~0x3F;
            const int y3 = (0x095 * (int(Y[std::size_t(y) * std::size_t(w) + std::size_t(x)]) - 16)) & ~0x3F;
            std::uint8_t* o = rgba + (std::size_t(y) * std::size_t(w) + std::size_t(x)) * 4u;
            o[0] = fin(y3 + cr4);
            o[1] = fin(y3 - cb4 - cr5);
            o[2] = fin(y3 + cb5);
            o[3] = 0xFF;
        }
}

}  // namespace b3host

#endif
