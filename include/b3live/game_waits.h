#pragma once
// The game thread's waits by kind, for the player's crash spans (B3NATIVE_GAME_WAITS=1, default 0). Each wait on the game's
// side adds its wall time here; tools/native/takedown_log.h prints the change over each crash span, and native_play.cpp
// with each "VBlanks/s over the last 600" line. The kinds:
//   kHook       native_play.cpp's VBlank hook, entry to exit (kLagBound, kPacer, kFeedFull and kRamHash sit inside it)
//   kLagBound   the lag bound's wait for the picture (b3r_lag_wait)
//   kPacer      the pacer's sleep to the VBlank's wall-clock time
//   kFeedFull   the wait for the renderer's feed hold (b3r_feed_full)
//   kAudioJoin  the lagged IOP's join (src/native/platform_rwa.cpp AsyncRwa::vblank)
//   kCapJoin    the scene capture's helper joined (src/gameview/scene_capture.cpp)
//   kCapQueue   the capture worker behind: a free snapshot waited for
//   kMovie      the movie's wait for the worker's next picture (mpeg2_decoder.cpp Ahead::take; also in movie_hist by ms)
//   kRamHash    B3VITA_RAM_HASH's guest RAM hashes (~350 ms each on the Vita), also in g_meter.ram_hash_cpu_ns
// B3NATIVE_GAME_WAITS=2 adds the movie's own work in sceMpegGetPicture (platform_movie.cpp), CPU and wall:
//   kPartCopy     write_picture's copy_to_guest into the guest's slot
//   kPartConvert  write_picture's own conversion (a picture the worker did not convert)
//   kPartFeed     feed_from_ring: the ring's 64 KB into the in-step decoder
// Guest semaphore waits with no guest thread ready end in the VBlank hook. Off: one cached flag load a site. Wall time
// only: the game's state is the same.
#include "b3live/clock.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>   // thread_cpu_ns (runClocks)
#else
#include <time.h>   // thread_cpu_ns (CLOCK_THREAD_CPUTIME_ID where there is one)
#endif

namespace b3live {
namespace game_waits {

enum Kind : int { kHook = 0, kLagBound, kPacer, kFeedFull, kAudioJoin, kCapJoin, kCapQueue, kMovie, kRamHash, kCount };

constexpr int kMovieBins = 6;   // movie waits by ms: <1, 1-4, 4-8, 8-16, 16-33, 33+
struct Meter {
    std::atomic<std::uint64_t> ns[kCount] = {};
    std::atomic<std::uint64_t> n[kCount] = {};
    std::atomic<std::uint64_t> movie_hist[kMovieBins] = {};
    std::atomic<std::uint64_t> ram_hash_cpu_ns{0}, ram_hash_cpu_n{0};   // the hashes' game-thread CPU (both reads answered)
};
inline Meter g_meter;

// the switch's value: 0 off, 1 the waits, 2 the waits and the movie's parts
inline int level() {
    static const int v = [] {
        const char* e = std::getenv("B3NATIVE_GAME_WAITS");
        return e && *e == '1' ? 1 : e && *e == '2' ? 2 : 0;
    }();
    return v;
}
inline bool on() { return level() >= 1; }
inline bool parts_on() { return level() >= 2; }
inline void add(Kind k, std::uint64_t ns) {
    g_meter.ns[k].fetch_add(ns, std::memory_order_relaxed);
    g_meter.n[k].fetch_add(1, std::memory_order_relaxed);
}
// a movie wait (kMovie and its histogram bin)
inline void add_movie(std::uint64_t ns) {
    add(kMovie, ns);
    const std::uint64_t us = ns / 1000u;
    const int b = us < 1000u ? 0 : us < 4000u ? 1 : us < 8000u ? 2 : us < 16000u ? 3 : us < 33000u ? 4 : 5;
    g_meter.movie_hist[b].fetch_add(1, std::memory_order_relaxed);
}
// the calling thread's CPU time in ns (the Vita's runClocks; elsewhere CLOCK_THREAD_CPUTIME_ID; 0: unknown)
inline std::uint64_t thread_cpu_ns() {
#if defined(__vita__)
    SceKernelThreadInfo info{};
    info.size = sizeof info;
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0) return 0;
    return std::uint64_t(info.runClocks) * 1000u;
#elif defined(CLOCK_THREAD_CPUTIME_ID)
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
    return std::uint64_t(ts.tv_sec) * 1000000000u + std::uint64_t(ts.tv_nsec);
#else
    return 0;
#endif
}
// the movie's parts on the game thread: thread CPU and wall ns, calls, and the calls whose two CPU reads both
// answered (cpu_n)
enum Part : int { kPartCopy = 0, kPartConvert, kPartFeed, kPartCount };
struct PartMeter {
    std::atomic<std::uint64_t> cpu_ns[kPartCount] = {};
    std::atomic<std::uint64_t> wall_ns[kPartCount] = {};
    std::atomic<std::uint64_t> n[kPartCount] = {};
    std::atomic<std::uint64_t> cpu_n[kPartCount] = {};
};
inline PartMeter g_parts;
struct CpuScope {
    Part p;
    std::uint64_t t0 = 0, c0 = 0;
    explicit CpuScope(Part part) : p(part) {
        if (parts_on()) {
            c0 = thread_cpu_ns();
            t0 = clock_ns();
        }
    }
    ~CpuScope() {
        if (!t0) return;
        const std::uint64_t t1 = clock_ns();
        const std::uint64_t c1 = thread_cpu_ns();
        g_parts.wall_ns[p].fetch_add(t1 - t0, std::memory_order_relaxed);
        g_parts.n[p].fetch_add(1, std::memory_order_relaxed);
        if (c0 && c1 >= c0) {
            g_parts.cpu_ns[p].fetch_add(c1 - c0, std::memory_order_relaxed);
            g_parts.cpu_n[p].fetch_add(1, std::memory_order_relaxed);
        }
    }
    CpuScope(const CpuScope&) = delete;
    CpuScope& operator=(const CpuScope&) = delete;
};
// a scope's wall time under a kind (nothing, not even a clock read, when the switch is off)
struct Scope {
    Kind k;
    std::uint64_t t0 = 0;
    explicit Scope(Kind kind) : k(kind) {
        if (on()) t0 = clock_ns();
    }
    ~Scope() {
        if (t0) add(k, clock_ns() - t0);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};
// the totals now (a span's start / end)
struct Snapshot {
    std::uint64_t ns[kCount] = {}, n[kCount] = {};
    std::uint64_t movie_hist[kMovieBins] = {};
    std::uint64_t ram_hash_cpu = 0, ram_hash_cpu_n = 0;
    std::uint64_t part_cpu[kPartCount] = {}, part_wall[kPartCount] = {}, part_n[kPartCount] = {}, part_cpu_n[kPartCount] = {};
    static Snapshot take() {
        Snapshot s;
        for (int p = 0; p < kPartCount; ++p) {
            s.part_cpu[p] = g_parts.cpu_ns[p].load(std::memory_order_relaxed);
            s.part_wall[p] = g_parts.wall_ns[p].load(std::memory_order_relaxed);
            s.part_n[p] = g_parts.n[p].load(std::memory_order_relaxed);
            s.part_cpu_n[p] = g_parts.cpu_n[p].load(std::memory_order_relaxed);
        }
        for (int k = 0; k < kCount; ++k) {
            s.ns[k] = g_meter.ns[k].load(std::memory_order_relaxed);
            s.n[k] = g_meter.n[k].load(std::memory_order_relaxed);
        }
        for (int b = 0; b < kMovieBins; ++b) s.movie_hist[b] = g_meter.movie_hist[b].load(std::memory_order_relaxed);
        s.ram_hash_cpu = g_meter.ram_hash_cpu_ns.load(std::memory_order_relaxed);
        s.ram_hash_cpu_n = g_meter.ram_hash_cpu_n.load(std::memory_order_relaxed);
        return s;
    }
};

}  // namespace game_waits
}  // namespace b3live
