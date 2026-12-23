// fastforward.h -- FAST LOADING's display rule (tools/native/fast_load.h): while native_play runs a load unpaced
// (b3r_fast_forward(1), src/b3replay/inproc.cpp)
#ifndef B3REPLAY_FASTFORWARD_H
#define B3REPLAY_FASTFORWARD_H

#include "b3live/clock.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace b3replay {

inline std::atomic<bool>& fast_forward() {
    static std::atomic<bool> on{false};
    return on;
}

inline std::atomic<bool>& scene_busy() {
    static std::atomic<bool> busy{false};
    return busy;
}

// the scene wait (b3r_scene_wait, native_play at a fast load's end, the game held) also asks the renderer to load the
// race's vehicle models then (View::preload_vehicles)
inline std::atomic<std::uint32_t>& vehicles_preload_asked() {
    static std::atomic<std::uint32_t> n{0};
    return n;
}
inline std::atomic<std::uint32_t>& vehicles_preload_done() {
    static std::atomic<std::uint32_t> n{0};
    return n;
}
// (Fable) true while a scene wait is waiting: the render thread preloads only then, and stops between models once the
// wait has ended (its cap, the game's quit); the wait marks its request answered as it ends, however it ends
inline std::atomic<bool>& vehicles_preload_open() {
    static std::atomic<bool> open{false};
    return open;
}

inline std::atomic<std::uint64_t>& scene_epoch() {
    static std::atomic<std::uint64_t> n{0};
    return n;
}

// b3r_lag_wait, src/b3replay/inproc.cpp; native_play's B3NATIVE_LAG_POLLS: the poll the picture has reached
inline std::atomic<std::uint32_t>& picture_poll() {
    static std::atomic<std::uint32_t> p{0};
    return p;
}

inline std::atomic<bool>& picture_live() {
    static std::atomic<bool> on{false};
    return on;
}

// what the wait may go on for past its cap, set by the renderer: the route's decode running on its worker or its GPU
// half on the render thread (route_building), the vehicle preload running (vehicles_preload_running)
inline std::atomic<bool>& route_building() {
    static std::atomic<bool> on{false};
    return on;
}
inline std::atomic<bool>& vehicles_preload_running() {
    static std::atomic<bool> on{false};
    return on;
}
inline std::atomic<bool>& window_away() {
    static std::atomic<bool> on{false};
    return on;
}

// the first race on a track with an empty HD texture cache built its route in 3.5 s (509 replacements converted), so
// the wait's cap (native_play's: the load's real-time length, at most 3 s) ended first
constexpr int kLagReliefMaxMs = 500;
inline bool lag_texrelief_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_LAG_TEXRELIEF"); return e && *e && *e != '0'; }();
    return on;
}
inline std::atomic<std::uint64_t>& lag_relief_since() {
    static std::atomic<std::uint64_t> t{0};
    return t;
}
// the render thread: around a front-end 2D rebuild (scopes do not nest: an inner one is a no-op)
struct LagReliefScope {
    bool own = false;
    explicit LagReliefScope(bool want = true) {
        if (!want || !lag_texrelief_on() || lag_relief_since().load(std::memory_order_relaxed) != 0) return;
        lag_relief_since().store(b3live::clock_ns() | 1u, std::memory_order_release);
        own = true;
    }
    ~LagReliefScope() {
        if (own) lag_relief_since().store(0, std::memory_order_release);
    }
    LagReliefScope(const LagReliefScope&) = delete;
    LagReliefScope& operator=(const LagReliefScope&) = delete;
};
// 1: a rebuild under way for at most kLagReliefMaxMs (the lag bound relieved); 2: one under way past the cap; 0: none
inline int lag_relief_state(std::uint64_t now_ns) {
    const std::uint64_t t = lag_relief_since().load(std::memory_order_acquire);
    if (t == 0) return 0;
    return now_ns < t || now_ns - t <= std::uint64_t(kLagReliefMaxMs) * 1000000ull ? 1 : 2;
}

constexpr int kSceneBuildMaxMs = 10000;
inline bool scene_wait_more(int waited_ms, int max_ms, bool building) {
    return waited_ms < max_ms || (building && waited_ms < kSceneBuildMaxMs);
}

}  // namespace b3replay

#endif
