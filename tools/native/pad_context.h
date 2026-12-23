// pad_context.h -- padskip (issue #14): the pad's and the keys' context (input_keys.h KeyCtx: the driving bindings or
// the menus'), from what the game does this VBlank.
// - driving: the accelerator read lately, no replay playing
// - playback: the accelerator read lately in a replay
// - menus: the rest.
#ifndef B3NATIVE_PAD_CONTEXT_H
#define B3NATIVE_PAD_CONTEXT_H

#include <cstdint>

namespace b3native {

constexpr std::uint32_t kReplayPlayback = 0x00665E53u;   // [C] the world's replay flag "in playback"
constexpr std::uint64_t kAccelRecentVBlanks = 4;         // the crash ticks run at 30 Hz: a call every 2 VBlanks there

// PADCTX_SPAN (B3NATIVE_PADCTX_SPAN=1, default 0: the fixed 4): "recent" spans the game frame.
constexpr std::uint64_t kAccelSpanMax = 32;
inline std::uint64_t pad_accel_span(unsigned min_vsync, std::uint64_t last_gap) {
    std::uint64_t s = kAccelRecentVBlanks;
    if (min_vsync > 0 && min_vsync < 16) s = s > 2u * min_vsync + 2u ? s : 2u * min_vsync + 2u;
    if (last_gap > 0 && last_gap < kAccelSpanMax) s = s > last_gap + 2u ? s : last_gap + 2u;
    return s < kAccelSpanMax ? s : kAccelSpanMax;
}

enum class PadContext : int { kMenus = 0, kDriving = 1, kPlayback = 2 };   // (b3r_pad_context's argument)

// `accel_recent`: GetAccelerator called within the last kAccelRecentVBlanks; `playback`: kReplayPlayback set; `film`: a
// film on the front end's decoder
inline PadContext pad_context(bool accel_recent, bool playback, bool film) {
    if (!accel_recent || film) return PadContext::kMenus;
    return playback ? PadContext::kPlayback : PadContext::kDriving;
}

inline const char* pad_context_name(PadContext c) {
    return c == PadContext::kDriving ? "driving" : c == PadContext::kPlayback ? "menus (replay playing)" : "menus";
}

}  // namespace b3native

#endif
