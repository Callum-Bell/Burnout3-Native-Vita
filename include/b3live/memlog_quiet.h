#pragma once
// B3NATIVE_MEMLOG_QUIET=1|2 (default 0): no memory log while a race is on screen. The two B3NATIVE_MEM_LOG lines (live.cpp
// LiveScene::mem_log on the render thread, scene_capture.cpp mem_log on the game thread) walk the heap under the malloc lock
// every 5 s on the Vita (scene update spikes). The main loop sets race_on() from last_race_view. 1: both logs return while it
// is set (their timers run on) and the first call after the race writes the deferred line. An explicit B3NATIVE_MEM_LOG wins.
// 2: the logs run; each one during a race is timed (wall and thread CPU), a line every 10 race logs and at exit. Logs only.
#include "b3live/clock.h"
#include "b3live/game_waits.h"   // thread_cpu_ns

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace b3live {
namespace memlog_quiet {

// 0 off, 1 quiet in races, 2 the race logs timed
inline int mode() {
    static const int m = [] {
        const char* e = std::getenv("B3NATIVE_MEMLOG_QUIET");
        const int v = e && *e ? std::atoi(e) : 0;
        if (v == 2) return 2;
        if (v != 1) return 0;
        const char* ml = std::getenv("B3NATIVE_MEM_LOG");
        return ml && *ml ? 0 : 1;   // (an explicit B3NATIVE_MEM_LOG wins)
    }();
    return m;
}

inline std::atomic<bool> g_race_on{false};   // set by the main loop (render thread), read by both logs
inline bool race_on() { return g_race_on.load(std::memory_order_relaxed); }
inline void set_race_on(bool v) { g_race_on.store(v, std::memory_order_relaxed); }

// one log's side (each touched by its own thread only, printed there)
struct Side {
    explicit Side(const char* t) : tag(t) {}
    const char* tag = "";               // "[b3live]" / "[B3SCENE]"
    bool deferred = false;              // 1: a log skipped since the last one written
    std::uint64_t skipped = 0, skipped_now = 0;   // 1: logs skipped in all, since the last written
    std::uint64_t n = 0, wall_ns = 0, wall_max = 0, cpu_ns = 0, cpu_max = 0, cpu_n = 0;   // 2: the race logs' times
    std::uint64_t t0 = 0, c0 = 0;
    bool timing = false, told = false;
    void banner() {   // once, with the switch on
        if (told || mode() == 0) return;
        told = true;
        std::printf("%s DT-CUT2 memlog quiet (B3NATIVE_MEMLOG_QUIET %d): %s\n", tag, mode(),
                    mode() == 1 ? "no memory log while a race is on screen (one deferred line at its end)"
                                : "the memory log kept, each one in a race timed");
        std::fflush(stdout);
    }
    // 1: true when this log is to be skipped (a race on screen); counts it
    bool skip() {
        if (!race_on()) return false;
        if (!deferred) skipped_now = 0;
        deferred = true;
        ++skipped;
        ++skipped_now;
        return true;
    }
    // 1: the log about to be written is the deferred one (and clears it)
    bool take_deferred() {
        if (!deferred) return false;
        deferred = false;
        return true;
    }
    void deferred_line() const {
        std::printf("%s DT-CUT2 memlog quiet (B3NATIVE_MEMLOG_QUIET 1): the deferred line, %llu logs skipped in the race (%llu in all)\n", tag,
                    (unsigned long long)skipped_now, (unsigned long long)skipped);
    }
    // 2: around a log written (timed only with a race on screen)
    void begin() {
        timing = race_on();
        if (!timing) return;
        c0 = game_waits::thread_cpu_ns();
        t0 = clock_ns();
    }
    void end() {
        if (!timing) return;
        timing = false;
        const std::uint64_t t1 = clock_ns(), c1 = game_waits::thread_cpu_ns();
        const std::uint64_t w = t1 - t0;
        ++n;
        wall_ns += w;
        wall_max = std::max(wall_max, w);
        if (c0 && c1 >= c0) {
            const std::uint64_t c = c1 - c0;
            cpu_ns += c;
            cpu_max = std::max(cpu_max, c);
            ++cpu_n;
        }
        if (n % 10 == 0) line(false);
    }
    void line(bool at_exit) const {
        const int m = mode();
        if (m == 2)
            std::printf("%s DT-CUT2 memlog quiet probe (B3NATIVE_MEMLOG_QUIET 2)%s: %llu race logs, %.3f / %.3f ms wall (mean / max), "
                        "%.3f / %.3f ms CPU (mean / max, %llu read)\n", tag, at_exit ? " at exit" : "", (unsigned long long)n,
                        n ? double(wall_ns) / double(n) / 1e6 : 0.0, double(wall_max) / 1e6, cpu_n ? double(cpu_ns) / double(cpu_n) / 1e6 : 0.0,
                        double(cpu_max) / 1e6, (unsigned long long)cpu_n);
        else if (m == 1)
            std::printf("%s DT-CUT2 memlog quiet (B3NATIVE_MEMLOG_QUIET 1)%s: %llu logs skipped with a race on screen%s\n", tag,
                        at_exit ? " at exit" : "", (unsigned long long)skipped, deferred ? " (the last race's line still deferred)" : "");
        if (m != 0) std::fflush(stdout);
    }
};

}  // namespace memlog_quiet
}  // namespace b3live
