// The workers' cores outside a race. In the menus core 0 is mostly idle (the game thread waits for the lag bound and the
// movie worker) while cores 1-3 are saturated; the race's placements keep core 0 to the game.
// B3NATIVE_FE_CORES (default 1): while the render thread shows no race view (front end, loading screens, results: live.cpp
// notes it each frame), the feed decoder and the tick-prep worker also run on core 0, below the game thread's priority
// (159): the feed decoder at its own 161, the tick-prep worker at B3NATIVE_FE_PREP_PRIO (default 162). Back in a race:
// their own masks and priorities. Scheduling only. Each worker applies the placement itself before its next job
// (sceKernelChangeThreadCpuAffinityMask on SELF) and logs each change. Header only; Vita calls only on the Vita.
#ifndef B3LIVE_FE_CORES_H
#define B3LIVE_FE_CORES_H

#include "b3live/core_mask.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>

#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#endif

namespace b3live {
namespace fe_cores {

inline bool enabled() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_FE_CORES"); return !(e && *e == '0'); }();
    return on;
}

// -1 nothing shown yet, 0 a race view, 1 no race view (the render thread's last frame)
inline std::atomic<int>& state() {
    static std::atomic<int> s{-1};
    return s;
}

// the render thread, once a frame: `front` = no race view in this frame
inline void note(bool front) {
    if (!enabled()) return;
    const int v = front ? 1 : 0;
    if (state().load(std::memory_order_relaxed) != v) state().store(v, std::memory_order_relaxed);
}

// B3NATIVE_FE_PREP_AWAY (1: cores 2+3; or a core spec as B3NATIVE_PREP_CORE takes): the tick-prep worker's front-end cores
// while the front-end HUD has globes (the World Tour globe page), else its usual front-end cores (B3NATIVE_FE_PREP_CORES,
// default 3). The render thread notes it once a frame (note_globe); the worker applies it before its next job. Scheduling
// only; core 2 holds the movie and audio workers.
inline unsigned prep_away_mask() {
    static const unsigned m = [] {
        const char* e = std::getenv("B3NATIVE_FE_PREP_AWAY");
        if (!(e && *e) || (e[0] == '0' && e[1] == 0)) return 0u;
        if (e[0] == '1' && e[1] == 0) return core_spec("23", "23").mask;
        return core_spec(e, "23").mask;
    }();
    return m;
}

// true: the HUD of the render thread's last frame is a front-end frame's with globes (kept only with FE_PREP_AWAY)
inline std::atomic<bool>& globe() {
    static std::atomic<bool> g{false};
    return g;
}

// the render thread, once a frame: `on` = a front-end frame whose HUD has globes
inline void note_globe(bool on) {
    if (prep_away_mask() == 0) return;
    if (globe().load(std::memory_order_relaxed) != on) globe().store(on, std::memory_order_relaxed);
}

// A worker's two placements (three with away_mask); apply() before each job (cheap when nothing changed)
struct Placement {
    const char* name = "";
    unsigned race_mask = 0;   // its own placement (0: not pinned)
    int race_prio = -1;       // (-1: left as it is)
    unsigned fe_mask = 0;
    int fe_prio = -1;
    unsigned away_mask = 0;   // the front end's cores while globe() (0: none, fe_mask then)
    int applied = 0;          // 0 its own placement (as the thread started), 1 the front end's, 2 the front end's with globes
    unsigned long long switches = 0;

    // the front end's placement: its own cores + core 0, priority `prio`
    void set(const char* n, unsigned mask, int own_prio, int prio) {
        name = n;
        race_mask = mask;
        race_prio = own_prio;
        fe_mask = mask ? (mask | 0x10000u) : 0u;   // not pinned: left alone
        fe_prio = prio;
    }
    void apply() {
        if (!enabled() || fe_mask == 0) return;
        int want = state().load(std::memory_order_relaxed) == 1 ? 1 : 0;
        if (want == 1 && away_mask != 0 && globe().load(std::memory_order_relaxed)) want = 2;
        if (want == applied) return;
        // Between the two front-end placements (1 <-> 2) the cores only: the priority is fe_prio in both, so it is left alone (not
        // re-set over a raise the thread holds)
        const bool prio_kept = want != 0 && applied != 0;
        (void)prio_kept;   // (read on the Vita only)
        applied = want;
        ++switches;
#if defined(__vita__)
        const unsigned mask = want == 2 ? away_mask : want ? fe_mask : race_mask;
        const int prio = want ? fe_prio : race_prio;
        const int rm = sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask));
        const int rp = !prio_kept && prio >= 64 && prio <= 191 ? sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio) : 0;
        char ctext[16];
        std::printf("[b3live] FE-4 %s: %s: core %s%s, priority %d%s (switch %llu)\n", name,
                    want == 2 ? "front end (globes: MENU-30 G5 FE_PREP_AWAY)" : want ? "front end" : "race",
                    core_text(mask, ctext), rm < 0 ? " (refused)" : "", sceKernelGetThreadCurrentPriority(), rp < 0 ? " (refused)" : "",
                    switches);
        std::fflush(stdout);
#endif
    }
};

}  // namespace fe_cores
}  // namespace b3live

#endif
