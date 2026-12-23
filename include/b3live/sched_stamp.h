// A tick's schedule stamp (b3r_submit_at, include/b3live/inproc.h InprocRecord::sched): the host steady-clock time (ns) its
// VBlank was due on the pacer's schedule (tools/native/fast_load.h Pacer::stamp_ns; 0: none). Bit 0 marks a VBlank that
// started more than a period late (catching up after a stall): the display clock leaves it out of the margin
// (src/b3replay/clock.h step_sched). The time is the stamp with bit 0 cleared.
#ifndef B3LIVE_SCHED_STAMP_H
#define B3LIVE_SCHED_STAMP_H

#include <cstdint>

namespace b3live {

// Catch-up (tools/native/catchup.h, B3NATIVE_CATCHUP): bits 1..2 hold the record's span - 1 (1..4): the game steps (in
// units of the game's minimum per frame) from this record to the next one. A catch-up frame runs N steps before one
// render and hands one record over, so its record stands for N steps of game time; the display clock
// (src/b3replay/clock.h step_sched) moves through it at the game's speed. 0 (span 1) for every ordinary record: the stamp
// with bits 0..2 cleared is the time (at most 7 ns off: nothing needs them).
constexpr std::uint64_t kSchedLate = 1;
constexpr std::uint64_t kSchedSpanMask = 6;   // bits 1..2
inline std::uint64_t sched_stamp(std::uint64_t ns, bool late, int span = 1) {
    if (!ns) return 0;
    const std::uint64_t sp = std::uint64_t(span < 1 ? 0 : span > 4 ? 3 : span - 1) << 1;
    return (ns & ~(kSchedLate | kSchedSpanMask)) | sp | (late ? kSchedLate : 0);
}
inline bool sched_late(std::uint64_t s) { return (s & kSchedLate) != 0; }
inline int sched_span(std::uint64_t s) { return s ? 1 + int((s & kSchedSpanMask) >> 1) : 1; }

}  // namespace b3live

#endif
