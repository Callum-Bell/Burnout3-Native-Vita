// boot_screen.h -- the game's first loading screen (kind 0, the boot's LOADING band) as the game side sees it, for the
// renderer's boot hold and boot frame (live.cpp; B3VITA_BOOT_HOLD / B3VITA_BOOT_FRAME, set by vita_main.cpp for
// B3VITA_SPLASH=2). native_play sets `from` to the VBlank the band went up on and `to` to the VBlank it went, once each per
// run; the renderer compares them with the shown tick's VBlank (Tick::vblank). 0: not yet.
#ifndef B3LIVE_BOOT_SCREEN_H
#define B3LIVE_BOOT_SCREEN_H

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace b3live {
namespace boot_screen {

inline std::atomic<std::uint64_t>& band_from() {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>& band_to() {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// native_play: a loading screen went up (`kind`: D_01E900B0) / gone, at VBlank `v`
inline void loading(bool up, std::uint32_t kind, std::uint64_t v) {
    if (up) {
        std::uint64_t none = 0;
        if (kind == 0 && v != 0) band_from().compare_exchange_strong(none, v, std::memory_order_release);
    } else if (band_from().load(std::memory_order_acquire) != 0) {
        std::uint64_t none = 0;
        band_to().compare_exchange_strong(none, v, std::memory_order_release);
    }
}

// the renderer: the tick drawn at VBlank `vb` shows the band (it went up at or before it and had not gone)
inline bool band_at(std::uint64_t vb) {
    const std::uint64_t a = band_from().load(std::memory_order_acquire);
    if (a == 0 || vb < a) return false;
    const std::uint64_t b = band_to().load(std::memory_order_acquire);
    return b == 0 || vb < b;
}

// The boot frame's file (B3VITA_BOOT_FRAME writes it, B3VITA_SPLASH=2 reads it): a header of six words, then the
// picture's w x h RGBA bytes (rows top first, no padding: A8B8G8R8 in a 32-bit word, the display's format):
// magic, version, w, h, then the pictures' FNV-1a 64 (low word, high word).
constexpr std::uint32_t kFrameMagic = 0x46423342u;   // "B3BF"
constexpr std::uint32_t kFrameVersion = 1;
constexpr std::size_t kFrameHeader = 24;
constexpr const char* kFrameFile = "bootsplash.bin";   // in ux0:data/burnout3/cache on the Vita
inline std::uint64_t frame_fnv(const std::uint8_t* p, std::size_t n, std::uint64_t h = 0xCBF29CE484222325ull) {
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

}  // namespace boot_screen
}  // namespace b3live

#endif
