// playlog.h -- B3VITA_PLAYLOG=1 (default 0; the owner play-log eboot's PLAY default through cmake B3VITA_PLAYLOG_BUILD=1):
// the race's frame rate and what its slow frames waited on, as the owner plays, one line every ~5 s of race and one at
// each race's end, into ux0:data/burnout3/logs/playlog_<n>.txt (vita_main.cpp picks <n> and keeps the newest 20 files /
// 20 MB). Log only: nothing the game computes reads any of it.
// This header holds what the other threads hand the render thread (relaxed atomics; one writer each):
//   - the game thread (tools/native/playlog_game.h, native_play's VBlank loop): race or not, the cars, the traffic, the
//     menu choices that name the event, the crash / takedown counts and the crash state now;
//   - the meter (vita_main.cpp's beat): user memory free, the heap, the clocks, the battery's temperature.
// The render thread's part (the frames, the flips, the passes, the GPU busy, the lines) is vita/src/b3gfx_gxm_playlog.inc,
// built on what is stamped anyway (the flip ring, b3live/longflip.h's rings, draw_frame's stamps, gpu_watch's busy): no
// clock read and no file write is added to the game or render thread's frame.
#ifndef B3LIVE_PLAYLOG_H
#define B3LIVE_PLAYLOG_H

#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace b3live {
namespace playlog {

inline bool on() {
    static const bool v = [] { const char* e = std::getenv("B3VITA_PLAYLOG"); return e && *e == '1'; }();
    return v;
}

struct Shared {
    // the game thread (playlog_game.h)
    std::atomic<std::uint32_t> race{0};          // 0 not racing, 1 racing, 2 the race paused
    std::atomic<std::uint32_t> cars{0};          // race cars (the player included)
    std::atomic<std::uint32_t> traffic{0};       // traffic vehicles active (sampled every 15 VBlanks)
    std::atomic<std::uint32_t> wrecks{0};        // traffic vehicles crashing (the same sample)
    std::atomic<std::int32_t> top{-1}, mode{-1}, ai{-1};   // CB3MenuChoices +4 / +8, the stage's AI cars
    std::atomic<std::uint32_t> crash_now{0};     // bit 0 the player crashing, bit 1 a rival crashing, bit 2 traffic crashing (the log's crash: bits 0 / 1)
    std::atomic<std::uint32_t> pcr{0}, rcr{0}, tcr{0}, tdc{0};   // ever: player crash starts, rival crash starts, crashed traffic count rises, takedown cameras
    std::atomic<std::uint64_t> vblank{0};        // the game's VBlank
    // the meter (vita_main.cpp)
    std::atomic<std::int32_t> free_mb{-1}, heap_mb{-1}, low_mb{-1};   // user free now, heap in use, user free's lowest since the last take
    std::atomic<std::int32_t> arm{0}, bus{0}, gpu{0}, xbar{0}, bat_temp{0}, bat_pct{-1};
};
inline Shared& shared() {
    static Shared s;
    return s;
}

// the meter: user free (MB) now; the lowest kept until the render thread takes it
inline void note_mem(int free_mb, int heap_mb) {
    Shared& s = shared();
    s.free_mb.store(free_mb, std::memory_order_relaxed);
    s.heap_mb.store(heap_mb, std::memory_order_relaxed);
    const int lo = s.low_mb.load(std::memory_order_relaxed);
    if (free_mb >= 0 && (lo < 0 || free_mb < lo)) s.low_mb.store(free_mb, std::memory_order_relaxed);
}
inline int take_low_mb() { return shared().low_mb.exchange(-1, std::memory_order_relaxed); }

}  // namespace playlog
}  // namespace b3live

#endif
