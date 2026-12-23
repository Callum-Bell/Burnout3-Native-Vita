// playlog_game.h -- B3VITA_PLAYLOG=1: the game thread's part of the play log (b3live/playlog.h): once a game VBlank,
// after the game's VBlank, reads only:
//   - gWorld 0x522660 (race_probe.h / race_dips_log.h): a world up (+0x12AD10), the race cars (+0x12AD1C count, +0x12AD28
//     the list, car 0 the player's block +0x12AD50, 0x27D0 each; +0x18EA crashing), paused (+0x1437F0);
//   - the traffic system's 254 vehicles (+0x4DE0 + 0x127D0, 0x180 each; +0x174 bit 0 active, bit 2 crashing) every 15 VBlanks;
//   - the crashed-vehicle count 0x64517C (its rises);
//   - CB3MenuChoices 0x01E900B0 (+4 the top menu 0 World Tour / 1 Single Event / 2 Multiplayer, +8 the mode 0 race / 1 time
//     attack / 2 road rage / 3 crash) and the stage record 0x0051AD00 +0xA4 (the AI cars) every 15 VBlanks (the route's name
//     comes from b3live/route_hint.h);
//   - the takedown cameras started (takedown_log.h's count).
// Racing = native_play's race VBlank, no loading screen, the world up with its cars listed. Off (unset): one load and a
// branch a VBlank.
#ifndef B3NATIVE_PLAYLOG_GAME_H
#define B3NATIVE_PLAYLOG_GAME_H

#include "b3host/host.h"
#include "b3live/playlog.h"

#include <cstdint>

namespace b3native {

class PlaylogGame {
public:
    void vblank(std::uint64_t v, bool race_vblank, bool loading, unsigned takedown_cameras) {
        if (!b3live::playlog::on()) return;
        b3live::playlog::Shared& s = b3live::playlog::shared();
        s.vblank.store(v, std::memory_order_relaxed);
        const std::uint32_t n = ld<std::uint32_t>(kCarCount);
        const bool world = ld<std::uint64_t>(kWorldUp) != 0 && n >= 1 && n <= 6 && ld<std::uint32_t>(kCarList) == kCar0;
        const bool racing = race_vblank && !loading && world;
        const bool paused = racing && ld<std::uint8_t>(kWorld + 0x1437F0u) != 0;
        s.race.store(racing ? (paused ? 2u : 1u) : 0u, std::memory_order_relaxed);
        if (!racing) {
            crashing_ = 0;
            crashed_seen_ = ld<std::uint32_t>(kCrashedCount);
            s.crash_now.store(0, std::memory_order_relaxed);
            return;
        }
        s.cars.store(n, std::memory_order_relaxed);
        // crash starts (the flag's rising edges), the player apart from the rivals
        std::uint32_t now = 0;
        for (std::uint32_t i = 0; i < n; ++i)
            if (ld<std::uint8_t>(kCar0 + kCarSize * i + 0x18EAu) != 0) now |= 1u << i;
        const std::uint32_t rose = now & ~crashing_;
        crashing_ = now;
        if (rose & 1u) s.pcr.fetch_add(1, std::memory_order_relaxed);
        for (std::uint32_t i = 1; i < n; ++i)
            if (rose & (1u << i)) s.rcr.fetch_add(1, std::memory_order_relaxed);
        const std::uint32_t crashed = ld<std::uint32_t>(kCrashedCount);
        if (crashed > crashed_seen_ && crashed - crashed_seen_ < 64) s.tcr.fetch_add(crashed - crashed_seen_, std::memory_order_relaxed);
        crashed_seen_ = crashed;
        s.tdc.store(takedown_cameras, std::memory_order_relaxed);
        if (v % 15 == 0) {   // the traffic and the event, every 15 VBlanks
            std::uint32_t act = 0, wr = 0;
            for (unsigned k = 0; k < kTrafficN; ++k) {
                const std::uint8_t fl = ld<std::uint8_t>(kTraffic + kTrafficSize * k + 0x174u);
                if (!(fl & 1)) continue;
                ++act;
                if (fl & 4) ++wr;
            }
            s.traffic.store(act, std::memory_order_relaxed);
            s.wrecks.store(wr, std::memory_order_relaxed);
            traffic_crashing_ = wr != 0;
            s.top.store(ld<std::int32_t>(kChoices + 4u), std::memory_order_relaxed);
            s.mode.store(ld<std::int32_t>(kChoices + 8u), std::memory_order_relaxed);
            s.ai.store(ld<std::int32_t>(kStage + 0xA4u), std::memory_order_relaxed);
        }
        s.crash_now.store(((now & 1u) ? 1u : 0u) | ((now & ~1u) ? 2u : 0u) | (traffic_crashing_ ? 4u : 0u), std::memory_order_relaxed);
    }

private:
    using gaddr = b3host::gaddr;
    template <class T> static T ld(gaddr a) { return b3host::load<T>(a); }
    static constexpr gaddr kWorld = 0x00522660u;
    static constexpr gaddr kWorldUp = kWorld + 0x12AD10u, kCarCount = kWorld + 0x12AD1Cu, kCarList = kWorld + 0x12AD28u;
    static constexpr gaddr kCar0 = kWorld + 0x12AD50u;
    static constexpr std::uint32_t kCarSize = 0x27D0u;
    static constexpr gaddr kTraffic = kWorld + 0x4DE0u + 0x127D0u;
    static constexpr unsigned kTrafficN = 254;
    static constexpr std::uint32_t kTrafficSize = 0x180u;
    static constexpr gaddr kCrashedCount = 0x0064517Cu;
    static constexpr gaddr kChoices = 0x01E900B0u, kStage = 0x0051AD00u;
    std::uint32_t crashing_ = 0, crashed_seen_ = 0;
    bool traffic_crashing_ = false;
};

}  // namespace b3native

#endif
