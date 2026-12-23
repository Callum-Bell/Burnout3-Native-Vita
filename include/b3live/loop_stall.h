#pragma once
// The loop stall finder (B3NATIVE_LOOP_STALL_MS=N, 1-1000; default 0: off): each watched phase that takes N ms or more of
// wall time prints one line with its name, what it waits in, its start and end on the flip log's clock (us), and the wall
// and the thread's CPU time across it (runClocks): wall less CPU = preempted or waiting.
// The watched phases: draw_list's ten parts (view.cpp t60_at, the race list only), the static job's wait (static_fut_.wait),
// prefetch_cars, the loop's feed drain, scene update and frame_at (live.cpp), the feed drain's lock (livefeed.cpp
// drain_worker: Worker::mu). The phases nest, so one stall can print on two lines. Every 50 stalls a tally by phase.
// Lines: the first 1500 stalls each, then every 25th. Off: one cached flag load a site. Timing only.
#include "b3live/game_waits.h"   // thread_cpu_ns
#include "b3live/substamp.h"     // substamp_now_ns (the flip log's clock)

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace b3live {

inline std::uint64_t loop_stall_ns() {
    static const std::uint64_t ns = [] {
        const char* e = std::getenv("B3NATIVE_LOOP_STALL_MS");
        const int ms = e && *e ? std::atoi(e) : 0;
        return ms > 0 ? std::uint64_t(ms > 1000 ? 1000 : ms) * 1000000u : std::uint64_t(0);
    }();
    return ns;
}
inline bool loop_stall_on() { return loop_stall_ns() != 0; }

struct LoopStallMark {
    std::uint64_t w = 0, c = 0;   // wall (substamp_now_ns) and thread CPU (ns) at the phase's start; w == 0: off
};
inline LoopStallMark loop_stall_mark() {
    LoopStallMark m;
    if (!loop_stall_on()) return m;
    m.w = substamp_now_ns();
    if (m.w == 0) m.w = 1;
    m.c = game_waits::thread_cpu_ns();
    return m;
}
// a stall: its line (and the tally every 50); any thread (the tally under a mutex: stalls are rare)
inline void loop_stall_report(const char* phase, const char* where, std::uint64_t w0, std::uint64_t w1, std::uint64_t c0, std::uint64_t c1) {
    struct Row {
        const char* phase = nullptr;
        std::uint64_t n = 0, ns = 0, off = 0;
    };
    static constexpr int kRows = 24;
    static Row rows[kRows];
    static std::uint64_t stalls = 0;
    static std::mutex mu;
    const std::uint64_t wall = w1 - w0, cpu = c1 >= c0 && c0 ? c1 - c0 : 0, off = wall > cpu ? wall - cpu : 0;
    const double ms = 1e-6;
    std::lock_guard<std::mutex> lk(mu);
    ++stalls;
    for (int i = 0; i < kRows; ++i)
        if (rows[i].phase == phase || rows[i].phase == nullptr || (rows[i].phase && std::strcmp(rows[i].phase, phase) == 0)) {
            rows[i].phase = phase;
            ++rows[i].n;
            rows[i].ns += wall;
            rows[i].off += off;
            break;
        }
    if (stalls <= 1500 || stalls % 25 == 0)
        std::printf("[b3live] LOOP-STALL (B3NATIVE_LOOP_STALL_MS %llu) #%llu: %s (in %s): %.2f ms wall, T0 CPU %.2f ms, off CPU %.2f ms; start %llu us, end %llu us\n",
                    (unsigned long long)(loop_stall_ns() / 1000000u), (unsigned long long)stalls, phase, where, double(wall) * ms, double(cpu) * ms,
                    double(off) * ms, (unsigned long long)(w0 / 1000u), (unsigned long long)(w1 / 1000u));
    if (stalls % 50 == 0) {
        std::printf("[b3live] LOOP-STALL tally (B3NATIVE_LOOP_STALL_MS %llu): %llu stalls:", (unsigned long long)(loop_stall_ns() / 1000000u),
                    (unsigned long long)stalls);
        for (int i = 0; i < kRows && rows[i].phase; ++i)
            std::printf(" %s %llu (%.1f ms, off CPU %.1f ms);", rows[i].phase, (unsigned long long)rows[i].n, double(rows[i].ns) * ms,
                        double(rows[i].off) * ms);
        std::printf("\n");
    }
    std::fflush(stdout);
}
// the phase's end taken now, its line printed later (loop_stall_report): true for a stall (w1 / c1 then set; the CPU
// read for a stall only). For a phase that ends inside a lock: take it there, print once the lock is let go (the
// line's printf / fflush never held under the lock)
inline bool loop_stall_take(const LoopStallMark& m, std::uint64_t& w1, std::uint64_t& c1) {
    if (m.w == 0) return false;
    w1 = substamp_now_ns();
    if (w1 < m.w || w1 - m.w < loop_stall_ns()) return false;
    c1 = game_waits::thread_cpu_ns();
    return true;
}
// the phase's end: a line when it took the threshold or more (the CPU read then only)
inline void loop_stall_end(const char* phase, const char* where, const LoopStallMark& m) {
    std::uint64_t w1 = 0, c1 = 0;
    if (loop_stall_take(m, w1, c1)) loop_stall_report(phase, where, m.w, w1, m.c, c1);
}
// a phase as a scope (the end at its exit, any return)
struct LoopStallScope {
    const char* phase;
    const char* where;
    LoopStallMark m;
    LoopStallScope(const char* p, const char* w) : phase(p), where(w), m(loop_stall_mark()) {}
    ~LoopStallScope() { loop_stall_end(phase, where, m); }
    LoopStallScope(const LoopStallScope&) = delete;
    LoopStallScope& operator=(const LoopStallScope&) = delete;
};

}  // namespace b3live
