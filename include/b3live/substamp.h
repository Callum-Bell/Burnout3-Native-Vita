#pragma once
// Per-frame submitter stamps in the flip log (B3VITA_GXM_SUBSTAMP=1, default 0): the render pipe's submitter (renderpipe.h
// run) stamps the start of each slot's run_jobs; the Vita device (b3gfx_gxm.cpp draw_frame_items) adds its draw_frame start,
// the frame's dynbuf fence waits and its draw count, appended to the frame's "flip" line (" sj <us> sd <us> fw <us> fn <n>
// dr <draws>", after " gd <us>": positional readers of the first 14 fields are unaffected). Two clock reads a frame (the
// process clock on the Vita). Off: one cached flag load a frame. Timing only.
#include "b3live/clock.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>

#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#endif

namespace b3live {

inline bool substamp_on() {
    static const bool on = [] {
        const char* e = std::getenv("B3VITA_GXM_SUBSTAMP");
        return e && *e == '1';
    }();
    return on;
}
// the flip log's clock: the Vita's process time in ns (as the device's now_ns); elsewhere clock_ns()
inline std::uint64_t substamp_now_ns() {
#if defined(__vita__)
    return std::uint64_t(sceKernelGetProcessTimeWide()) * 1000u;
#else
    return clock_ns();
#endif
}
// the submitter's run_jobs start for the frame it hands to draw_frame next (0: none since the device took the last)
inline std::atomic<std::uint64_t> g_sub_jobs_ns{0};

}  // namespace b3live
