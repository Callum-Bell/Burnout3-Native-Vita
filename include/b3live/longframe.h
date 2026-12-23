#pragma once
// The loop thread's share of each long frame, for the Vita device's LONG-1 line (B3VITA_LONGFRAME=<VBlanks>, default 0;
// vita/src/b3gfx_gxm_freeze60.inc). The loop (live.cpp PassClock::end) adds each pass's parts; the device prints their
// change over a long frame's window. Off: one load of a cached flag a pass. Timing only.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace b3live {

struct LoopClock {
    std::atomic<std::uint64_t> passes{0};   // drawn passes
    std::atomic<std::uint64_t> own_ns{0};   // the pass's own time before its draw_frame call (list, HUD, joins, the front end's 2D)
    std::atomic<std::uint64_t> df_ns{0};    // its draw_frame call (with the render pipe: the hand-over to the submitter)
    std::atomic<std::uint64_t> prep_ns{0};  // of own_ns: waits for the tick-prep / HUD workers
    std::atomic<std::uint64_t> car_ns{0};   // of own_ns: car models loaded in the pass (the race's car set slices)
};
inline LoopClock g_loop_clock;

inline bool longframe_on() {
    static const bool on = [] {
        const char* e = std::getenv("B3VITA_LONGFRAME");
        return e && *e && std::atoi(e) > 0;
    }();
    return on;
}

// B3VITA_LONGFRAME_SPLIT=1 (with B3VITA_LONGFRAME > 0): the loop pass's phases added too, printed as a second line
// "[b3gfx] LONG-1 split frame F: ...". The phases:
//   a race pass's stages (live.cpp, 60 mode): kLpSwap to the swapchain wait's end, kLpPre the loop's top to the list,
//   kLpArm the HUD arm, kLpList draw_list, kLpPost the list to draw_frame, kLpDraw draw_frame (the pipe's hand-over);
//   parts of kLpPre: kLpFeed the feed drain, kLpScene the scene update, kLpFrameAt the frame's interpolation;
//   parts of kLpList (race list only): kLpCars the car lists, kLpPopcorn the popcorn draw, kLpParticles the particle
//   draw, kLpStatic the static part's join;
//   parts of kLpPopcorn: kLpPopBack the build on the loop thread, kLpPopWait the wait for the helper's build;
//   parts of kLpParticles: kLpPartWait the wait for the helper, kLpPartHere builds on the loop thread;
//   kLpSync the render pipe's synced calls' waits (renderpipe.h sync), kLpSyncN their count;
//   kLpFeedLock (of kLpFeed): the drain's wait for the feed worker's queue mutex alone (livefeed.cpp drain_worker).
// The phases nest: each is printed as measured, never a sum. Timing only.
enum LoopPhase : int {
    kLpSwap = 0, kLpPre, kLpArm, kLpList, kLpPost, kLpDraw, kLpStages,   // (kLpStages: the stages' passes, a count)
    kLpFeed, kLpScene, kLpFrameAt, kLpCars, kLpPopcorn, kLpPopBack, kLpPopWait, kLpParticles, kLpPartWait, kLpPartHere,
    kLpStatic, kLpSync, kLpSyncN, kLpFeedLock,
    // More phases (appended so the indices above keep their values; under B3VITA_LONGFRAME_SPLIT):
    //   draw_list's other parts: kLpDlHead, kLpDlEffects (effects + headlights), kLpDlCrash (crash / barriers),
    //   kLpDlCorona (coronas + rain), kLpDlSparks (sparks + flash), kLpDlAfter (prefetch, merge, checks);
    //   of kLpDlSparks: kLpSparkWait the waits for the sparks helper, kLpSparkHere builds on the loop;
    //   of kLpPost: kLpPostWire, kLpPostStaAhead, kLpPostLabels, kLpHudJoin, kLpHudAhead, kLpPostOverlays;
    //   HUD jobs: kLpHudStealHere, kLpHudWorkWait, kLpHudHere; counts kLpHudAdoptN / kLpHudFellN;
    //   of kLpArm: kLpArmFutWait, kLpArmSpecWait;
    //   the static job: kLpStaQueue / kLpStaRun (submit to start, start to end), kLpStaSteal / kLpStaStealN, kLpStaWait,
    //   kLpStaEmit.
    kLpDlHead, kLpDlEffects, kLpDlCrash, kLpDlCorona, kLpDlSparks, kLpDlAfter, kLpSparkWait, kLpSparkHere,
    kLpPostWire, kLpPostStaAhead, kLpPostLabels, kLpHudJoin, kLpHudAhead, kLpPostOverlays,
    kLpHudStealHere, kLpHudWorkWait, kLpHudHere, kLpHudAdoptN, kLpHudFellN, kLpArmFutWait, kLpArmSpecWait,
    kLpStaQueue, kLpStaRun, kLpStaSteal, kLpStaStealN, kLpStaWait, kLpStaEmit,
    // B3NATIVE_FRAMEAT_BINS=1|2 (with B3VITA_LOOP_BINS): what is inside the frame_at window, on its own "[b3live] FRAMEAT"
    // line: ls.frame and blend.apply apart, the lead-path passes, frame_at's vehicles / traffic / cameras / props, LiveScene::
    // frame's parts, and per-pass vehicle counts. =2 also times each vehicle's copy and lerp. Timing only.
    kLpFaLsFrame, kLpFaBlend, kLpFaLeadN, kLpFaVeh, kLpFaSince, kLpFaVanish, kLpFaCams, kLpFaProps, kLpFaLights, kLpFaHold, kLpFaFov,
    kLpFaOrbit, kLpFaReset, kLpFaVehN, kLpFaMatchN, kLpFaZonesN, kLpFaVanishN, kLpFaCopy, kLpFaLerp, kLpCount
};
inline constexpr int kLpFaFirst = kLpFaLsFrame;   // (LOOP-BINS / the split print the phases before it; FRAMEAT the rest)
inline constexpr const char* kLpNames[] = {
    "swapchain", "to the list", "HUD arm", "draw_list", "after the list", "draw_frame", "stages", "feed drain", "scene update",
    "frame_at", "car lists", "popcorn", "popcorn built here", "popcorn helper wait", "particles", "particles helper wait",
    "particles built here", "static join", "synced calls wait", "synced calls", "feed lock wait",
    "dl head", "dl effects", "dl crash", "dl coronas", "dl sparks+flash", "dl after", "sparks helper wait", "sparks built here",
    "post wire", "post static ahead", "post labels", "HUD join", "HUD ahead", "post overlays",
    "HUD job run here", "HUD job wait", "HUD rebuild here", "HUD adopted", "HUD fell back", "arm job wait", "arm ahead wait",
    "static queued", "static run", "static stolen run", "static stolen", "static wait", "static emit",
    "ls.frame", "blend.apply", "lead passes", "vehicles copy+lerp", "traffic_since_tick", "traffic_vanishing", "cameras",
    "props+anim", "frame_lights", "crash_hold", "apply_fov", "race_orbit", "Frame reset", "vehicles", "matched in b", "zones_valid",
    "vanishing added", "vehicle copy (=2)", "vehicle lerp (=2)"};
static_assert(sizeof(kLpNames) / sizeof(kLpNames[0]) == kLpCount, "a name per LoopPhase");
inline bool loop_phase_is_count(int k) {
    return k == kLpStages || k == kLpSyncN || k == kLpHudAdoptN || k == kLpHudFellN || k == kLpStaStealN || k == kLpFaLeadN || k == kLpFaVehN ||
           k == kLpFaMatchN || k == kLpFaZonesN || k == kLpFaVanishN;
}
struct LoopPhases {
    std::atomic<std::uint64_t> v[kLpCount] = {};
};
inline LoopPhases g_loop_phases;

inline bool longframe_split_on() {
    static const bool on = [] {
        const char* e = std::getenv("B3VITA_LONGFRAME_SPLIT");
        return longframe_on() && e && *e == '1';
    }();
    return on;
}
inline void loop_phase_add(int k, std::uint64_t v) { g_loop_phases.v[k].fetch_add(v, std::memory_order_relaxed); }

// B3VITA_LOOP_BINS=1 (with B3VITA_LONGFRAME_SPLIT): every race pass's phase changes binned by crash and frame kind (tick /
// in-between), so the means cover every pass. Every 600 race passes one "[b3live] LOOP-BINS ..." line per bin. Timing only.
inline bool loop_bins_on() {
    static const bool on = [] {
        const char* e = std::getenv("B3VITA_LOOP_BINS");
        return longframe_split_on() && e && *e == '1';
    }();
    return on;
}
// (kLpFaLsFrame ...): B3NATIVE_FRAMEAT_BINS 0 / 1 / 2, only with LOOP_BINS on
inline int frameat_bins() {
    static const int m = [] {
        const char* e = std::getenv("B3NATIVE_FRAMEAT_BINS");
        const int v = e && *e ? std::atoi(e) : 0;
        const int r = v == 1 || v == 2 ? v : 0;
        if (r && !loop_bins_on())
            std::printf("[b3live] FRAMEAT (B3NATIVE_FRAMEAT_BINS %d): off (it needs B3VITA_LOOP_BINS 1 with B3VITA_LONGFRAME_SPLIT 1)\n", r);
        return loop_bins_on() ? r : 0;
    }();
    return m;
}
inline void loop_bins_pass(bool crash, int kind) {
    struct Bins {
        std::uint64_t last[kLpCount] = {};
        std::uint64_t sum[2][2][kLpCount] = {}, over5[2][2][kLpCount] = {}, n[2][2] = {};
        std::uint64_t passes = 0, lines = 0;
        bool primed = false;
    };
    static Bins b;
    const int c = crash ? 1 : 0, k = kind == 1 ? 1 : 0;
    for (int i = 0; i < kLpCount; ++i) {
        const std::uint64_t v = g_loop_phases.v[i].load(std::memory_order_relaxed);
        const std::uint64_t d = b.primed && v >= b.last[i] ? v - b.last[i] : 0;
        b.last[i] = v;
        b.sum[c][k][i] += d;
        if (d > 5000000u && !loop_phase_is_count(i)) ++b.over5[c][k][i];
    }
    if (!b.primed) {   // (the first pass: the totals since the start, not one pass's)
        b.primed = true;
        return;
    }
    ++b.n[c][k];
    if (++b.passes % 600 != 0) return;
    ++b.lines;
    for (int cc = 1; cc >= 0; --cc)
        for (int kk = 0; kk < 2; ++kk) {
            const std::uint64_t n = b.n[cc][kk];
            if (!n) continue;
            // (built whole, then one printf so other threads' lines can't cut into it). The prefix stays in printf's own format: GCC
            // turns printf("%s\n", s) into puts(s), which the Vita's log wrap must also catch (vita/src/vita_printf.cpp)
            static char line[4096];
            int at = std::snprintf(line, sizeof line, " (B3VITA_LOOP_BINS 1; block %llu of 600 race passes) %s %s passes %llu:",
                                   (unsigned long long)b.lines, cc ? "crash" : "driving", kk ? "in-between" : "tick", (unsigned long long)n);
            for (int i = 0; i < kLpFaFirst && at > 0 && at < int(sizeof line); ++i) {
                if (i == kLpStages) continue;
                if (loop_phase_is_count(i))
                    at += std::snprintf(line + at, sizeof line - std::size_t(at), " %s %.2f a pass;", kLpNames[i], double(b.sum[cc][kk][i]) / double(n));
                else
                    at += std::snprintf(line + at, sizeof line - std::size_t(at), " %s %.2f (%llu);", kLpNames[i],
                                        double(b.sum[cc][kk][i]) / double(n) / 1e6, (unsigned long long)b.over5[cc][kk][i]);
            }
            std::printf("[b3live] LOOP-BINS%s\n", line);
            if (const int fa = frameat_bins(); fa > 0) {   // the frame_at window's parts, the same bin
                at = std::snprintf(line, sizeof line, " (B3NATIVE_FRAMEAT_BINS %d; block %llu of 600 race passes) %s %s passes %llu: frame_at %.2f;", fa,
                                   (unsigned long long)b.lines, cc ? "crash" : "driving", kk ? "in-between" : "tick", (unsigned long long)n,
                                   double(b.sum[cc][kk][kLpFrameAt]) / double(n) / 1e6);
                for (int i = kLpFaFirst; i < kLpCount && at > 0 && at < int(sizeof line); ++i) {
                    if (fa < 2 && (i == kLpFaCopy || i == kLpFaLerp)) continue;
                    if (loop_phase_is_count(i))
                        at += std::snprintf(line + at, sizeof line - std::size_t(at), " %s %.2f a pass;", kLpNames[i], double(b.sum[cc][kk][i]) / double(n));
                    else
                        at += std::snprintf(line + at, sizeof line - std::size_t(at), " %s %.3f (%llu);", kLpNames[i],
                                            double(b.sum[cc][kk][i]) / double(n) / 1e6, (unsigned long long)b.over5[cc][kk][i]);
                }
                std::printf("[b3live] FRAMEAT%s\n", line);
            }
        }
    std::fflush(stdout);
    for (int cc = 0; cc < 2; ++cc)
        for (int kk = 0; kk < 2; ++kk) {
            b.n[cc][kk] = 0;
            for (int i = 0; i < kLpCount; ++i) b.sum[cc][kk][i] = b.over5[cc][kk][i] = 0;
        }
}

// Each race pass also leaves a record of its own, numbered with the loop's pass sequence: every phase's change from the
// end of the previous pass to its own stage add (the split's draw_frame window mixes two passes). The split line ends with
// the newest pass in its window and the records over the long flip's window. Racy by a record at most. Timing only.
struct LoopPassRec {
    std::uint64_t seq = 0, end_ns = 0;   // (end_ns: the pass's draw_frame end, b3live::now_ns / clock_ns)
    std::uint64_t ph[kLpFaFirst] = {};
    int kind = 0;   // 0 a tick frame, 1 an in-between frame
};
struct LoopPassRing {
    static constexpr unsigned kN = 16;
    LoopPassRec rec[kN];
    std::atomic<unsigned> head{0};
};
inline LoopPassRing& loop_pass_ring() {
    static LoopPassRing r;
    return r;
}
// the newest record's seq * 2 + kind (0: none yet); the device's lf_frame stamps it into the split ring
inline std::atomic<std::uint64_t> g_loop_pass_last{0};
// the phases' totals at the last pass end (loop thread only)
inline std::uint64_t* loop_pass_base_totals() {
    static std::uint64_t last[kLpFaFirst] = {};
    return last;
}
// a pass that leaves no record (front end, a race pass without the stamps): its parts are not the next pass's
inline void loop_pass_base() {
    std::uint64_t* last = loop_pass_base_totals();
    for (int i = 0; i < kLpFaFirst; ++i) last[i] = g_loop_phases.v[i].load(std::memory_order_relaxed);
}
// right after the pass's stage adds: its record (the phases' change since the pass before's end)
inline void loop_pass_push(std::uint64_t seq, int kind, std::uint64_t end_ns) {
    std::uint64_t* last = loop_pass_base_totals();
    LoopPassRing& r = loop_pass_ring();
    const unsigned h = r.head.load(std::memory_order_relaxed);
    LoopPassRec& p = r.rec[h % LoopPassRing::kN];
    p.seq = seq;
    p.end_ns = end_ns;
    p.kind = kind == 1 ? 1 : 0;
    for (int i = 0; i < kLpFaFirst; ++i) {
        const std::uint64_t v = g_loop_phases.v[i].load(std::memory_order_relaxed);
        p.ph[i] = v >= last[i] ? v - last[i] : 0;
        last[i] = v;
    }
    r.head.store(h + 1, std::memory_order_release);
    g_loop_pass_last.store(seq * 2 + std::uint64_t(p.kind), std::memory_order_release);
}

}  // namespace b3live
