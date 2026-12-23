#pragma once
// The long-flip line's sources (B3VITA_LONGFLIP=<n> VBlanks, 0..1000; default 0; PLAY's kDefaults 5): any flip n or more
// VBlanks after the previous prints one line (b3gfx_gxm.cpp flip_drain) over its window (its own span plus 4 VBlanks).
// Three small rings, filled only while the switch is on (one cached flag load each when off):
//   - the game frames (tools/native/catchup.h: NextFrame's clock read at the step's start, UpdatePostRenderWait's entry at
//     its end): REALTIME k and the frame's busy ms;
//   - the render passes (src/b3replay/live.cpp's 60-mode per-pass stamps: top, after the swapchain, the list, the CPU end,
//     draw_frame's end);
//   - the game thread's GTFS reads of 1 ms or more (src/native/platform_gtfs.cpp), with their kind.
// Timing / log only (exact). Lines capped at B3VITA_LONGFLIP_MAX (default 400).
#include "b3live/clock.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace b3live {

inline int longflip_min() {
    static const int v = [] {
        const char* e = std::getenv("B3VITA_LONGFLIP");
        return e && *e ? std::clamp(std::atoi(e), 0, 1000) : 0;
    }();
    return v;
}
inline bool longflip_on() { return longflip_min() > 0; }

// a ring of small records: written by one thread, read (a snapshot, racy by a record at most) by another
template <class R, unsigned N>
struct LongflipRing {
    R rec[N];
    std::atomic<unsigned> head{0};   // records written so far
    void push(const R& r) {
        const unsigned h = head.load(std::memory_order_relaxed);
        rec[h % N] = r;
        head.store(h + 1, std::memory_order_release);
    }
};

// the game frames: REALTIME's k, the busy span (the step's start to the post-render wait), the end (clock_ns)
struct LongflipStep {
    std::uint64_t end_ns = 0, busy_ns = 0, vblank = 0;
    int k = 0;
};
inline LongflipRing<LongflipStep, 16>& longflip_steps() { static LongflipRing<LongflipStep, 16> r; return r; }
// the render passes: kind 0 tick frame, 1 in-between, 2 other; the stages
struct LongflipPass {
    std::uint64_t end_ns = 0, pass_ns = 0, swap_ns = 0, list_ns = 0, draw_ns = 0;
    int kind = 0;
    std::uint64_t seq = 0;   // the loop's pass sequence (b3live/longframe.h LoopPassRec's; the line's "pass seqs")
};
inline LongflipRing<LongflipPass, 16>& longflip_passes() { static LongflipRing<LongflipPass, 16> r; return r; }
// the game thread's GTFS reads of 1 ms or more: own 1 (the game thread's own host read), 2 (a read-ahead wait)
struct LongflipRead {
    std::uint64_t end_ns = 0, ns = 0, kb = 0, at = 0;
    int kind = 0;
};
inline LongflipRing<LongflipRead, 16>& longflip_reads() { static LongflipRing<LongflipRead, 16> r; return r; }
// The race frames' phases (tools/native/phase_meter.h, B3NATIVE_PHASES=1 with B3VITA_LONGFLIP on): one record a race frame
// (func_00132600), its phases in us (pre, step, post, kick: the VBlanks delivered on the game thread, draw), the gap from
// the previous frame's exit, the steps it ran and its end (clock_ns). Appended to the LONG-FLIP line.
struct LongflipPhases {
    std::uint64_t end_ns = 0, vblank = 0;
    std::uint32_t us[6] = {};   // pre, step, post, kick, draw, out (before the frame)
    std::uint32_t steps = 0;
};
inline LongflipRing<LongflipPhases, 16>& longflip_phases() { static LongflipRing<LongflipPhases, 16> r; return r; }

}  // namespace b3live
