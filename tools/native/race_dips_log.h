// race_dips_log.h -- RACE-DROPS: what a race's frame-rate dips had in them that the log did not say.
//   "native_play: VBlank N: B3NATIVE_RACE_DIPS_LOG 1; avg / max over S race VBlanks, C with the player crashed
//   - CB3PhysicsManager 0x0055EF70 (wreck_slots.h, pileup_opts.h): the 64 detached body parts (CB3BodyPartPhysics,
//     +0xD2900, 0x4E0 each, the live bits at +0xE9218): live = in the pool, awake = the part vtable 0x4DE550, +0x216 !=
//     -1 and +0x20E == 0 (PARTCAP's test: an asleep part's world collide returns at once); the crashed-traffic list
//     (+0xE6100, the count at +0xE620C; awake: physics on +0x210 and +0x242C, +0x20E == 0)
//     0x30 each, the count at +0x1CB70; +0 the body's type: 0-2 race cars, 4 wrecks, the parts' own type ...);
//   - gWorld 0x522660 (race_probe.h): the race cars
//     list +0x3C98C (+0xBC speed), the traffic system's 254 vehicles (+0x4DE0 + 0x127D0, 0x180 each; +0x174 bit 0
//     active, bit 2 crashing), the crashed-vehicle count 0x64517C, the race timer +0x20.
#ifndef B3NATIVE_RACE_DIPS_LOG_H
#define B3NATIVE_RACE_DIPS_LOG_H

#include "b3host/host.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace b3native {

class RaceDipsLog {
public:
    static bool requested() {
        const char* e = std::getenv("B3NATIVE_RACE_DIPS_LOG");
        return e && *e == '1';
    }
    RaceDipsLog() : on_(requested()) {
        if (on_) std::printf("native_play: RACE-DIPS (B3NATIVE_RACE_DIPS_LOG 1): parts, wrecks, bodies, traffic, rivals near and the "
                             "player's place on the track every 300 game VBlanks of a race (reads only)\n");
    }
    // native_play, every game VBlank (its per-VBlank lines' place)
    void vblank(std::uint64_t v) {
        if (!on_) return;
        sample();
        if (v % 300 == 0) line(v);
    }

private:
    using gaddr = b3host::gaddr;
    static constexpr gaddr kMgr = 0x0055EF70u;
    static constexpr std::uint32_t kParts = 0xD2900u, kPartSize = 0x4E0u, kPartMask = 0xE9218u, kPool = 64u;
    static constexpr gaddr kPartVtable = 0x004DE550u;
    static constexpr std::uint32_t kWreckList = 0xE6100u, kWreckN = 0xE620Cu, kWreckMax = 64u;
    static constexpr std::uint32_t kBodies = 0x70u, kBodyCount = 0x1CB70u, kMaxBodies = (kBodyCount - kBodies) / 0x30u;
    static constexpr gaddr kWorld = 0x00522660u;
    static constexpr gaddr kCarCount = kWorld + 0x12AD1Cu, kCarList = kWorld + 0x12AD28u, kCar0 = kWorld + 0x12AD50u;
    static constexpr gaddr kWorldUp = kWorld + 0x12AD10u, kTimer = kWorld + 0x20u, kPhysList = kWorld + 0x3C98Cu;
    static constexpr gaddr kTraffic = kWorld + 0x4DE0u + 0x127D0u;
    static constexpr unsigned kTrafficN = 254;
    static constexpr std::uint32_t kTrafficSize = 0x180u;
    static constexpr gaddr kCrashedCount = 0x0064517Cu;
    static constexpr unsigned kTypes = 16;
    enum { kPartsLive, kPartsAwake, kWrecks, kWrecksAwake, kBodiesN, kTrafficActive, kTrafficCrashing, kRivalsNear, kN };

    struct Win {
        std::uint64_t samples = 0, crashed = 0;
        std::uint64_t sum[kN] = {}, max[kN] = {}, type_sum[kTypes] = {};
        bool start_set = false;
        int lap0 = 0, sec0 = 0;
        float dist0 = 0;
    };

    static bool ram(gaddr a, std::uint32_t n) { return a >= 0x00100000u && a + n <= 0x02000000u && b3host::host_pointer(a, n) != nullptr; }
    template <class T> static T ld(gaddr a) { return b3host::load<T>(a); }

    static bool race() {
        const std::uint32_t n = ld<std::uint32_t>(kCarCount);
        return ld<std::uint64_t>(kWorldUp) != 0 && n >= 1 && n <= 6 && ld<std::uint32_t>(kCarList) == kCar0;
    }

    void sample() {
        if (!race()) return;
        std::uint64_t x[kN] = {};
        // the body parts
        const std::uint64_t mask = ld<std::uint64_t>(kMgr + kPartMask);
        for (unsigned i = 0; i < kPool; ++i) {
            if (!((mask >> i) & 1u)) continue;
            ++x[kPartsLive];
            const gaddr p = kMgr + kParts + kPartSize * i;
            if (ld<std::uint32_t>(p) == kPartVtable && ld<std::int8_t>(p + 0x216u) != -1 && ld<std::uint8_t>(p + 0x20Eu) == 0) ++x[kPartsAwake];
        }
        // the crashed traffic (wrecks)
        const std::int32_t wn = ld<std::int32_t>(kMgr + kWreckN);
        const unsigned nw = wn < 0 ? 0u : std::min<unsigned>(unsigned(wn), kWreckMax);
        x[kWrecks] = nw;
        for (unsigned i = 0; i < nw; ++i) {
            const gaddr w = ld<std::uint32_t>(kMgr + kWreckList + 4u * i);
            if (!ram(w, 0x2430u)) continue;
            if (ld<std::uint8_t>(w + 0x210u) != 0 && ld<std::uint8_t>(w + 0x242Cu) != 0 && ld<std::uint8_t>(w + 0x20Eu) == 0) ++x[kWrecksAwake];
        }
        // the active bodies by type
        const std::uint32_t nb = std::min<std::uint32_t>(ld<std::uint32_t>(kMgr + kBodyCount), kMaxBodies);
        x[kBodiesN] = nb;
        for (std::uint32_t i = 0; i < nb; ++i) {
            const std::uint8_t t = ld<std::uint8_t>(kMgr + kBodies + i * 0x30u);
            ++w_.type_sum[t < kTypes ? t : kTypes - 1];
        }
        // the traffic system
        for (unsigned k = 0; k < kTrafficN; ++k) {
            const std::uint8_t fl = ld<std::uint8_t>(kTraffic + kTrafficSize * k + 0x174u);
            if (!(fl & 1)) continue;
            ++x[kTrafficActive];
            if (fl & 4) ++x[kTrafficCrashing];
        }
        // the rivals within 40 m of the player's car
        const std::uint32_t ncars = ld<std::uint32_t>(kCarCount);
        const float px = ld<float>(kCar0 + 0x30u), py = ld<float>(kCar0 + 0x34u), pz = ld<float>(kCar0 + 0x38u);
        for (std::uint32_t i = 1; i < ncars; ++i) {
            const gaddr c = ld<std::uint32_t>(kCarList + 4u * i);
            if (!ram(c, 0x40u)) continue;
            const float dx = ld<float>(c + 0x30u) - px, dy = ld<float>(c + 0x34u) - py, dz = ld<float>(c + 0x38u) - pz;
            if (dx * dx + dy * dy + dz * dz < 40.0f * 40.0f) ++x[kRivalsNear];
        }
        ++w_.samples;
        if (ld<std::uint8_t>(kCar0 + 0x18EAu) != 0) ++w_.crashed;
        for (int k = 0; k < kN; ++k) {
            w_.sum[k] += x[k];
            w_.max[k] = std::max(w_.max[k], x[k]);
        }
        if (!w_.start_set) {
            w_.start_set = true;
            w_.lap0 = ld<std::int32_t>(kCar0 + 0x10D4u);
            w_.sec0 = ld<std::int32_t>(kCar0 + 0x140Cu);
            w_.dist0 = ld<float>(kCar0 + 0x1408u);
        }
    }

    void line(std::uint64_t v) {
        if (!w_.samples) return;   // (no race VBlank in the window)
        const double n = double(w_.samples);
        auto a = [&](int k) { return double(w_.sum[k]) / n; };
        auto m = [&](int k) { return (unsigned long long)w_.max[k]; };
        std::string types;
        for (unsigned t = 0; t < kTypes; ++t) {
            const double avg = double(w_.type_sum[t]) / n;
            if (avg < 0.05) continue;
            char b[32];
            std::snprintf(b, sizeof b, "%s%u %.1f", types.empty() ? "" : ", ", t, avg);
            types += b;
        }
        const bool in_race = race();
        const gaddr ph = in_race ? ld<std::uint32_t>(kPhysList) : 0;
        const float speed = ph && ram(ph, 0xC0u) ? ld<float>(ph + 0xBCu) : 0.0f;
        std::printf("native_play: VBlank %llu: RACE-DIPS (B3NATIVE_RACE_DIPS_LOG 1; avg / max over %llu race VBlanks, %llu with the player "
                    "crashed): parts live %.1f / %llu, awake %.1f / %llu; wrecks %.1f / %llu, awake %.1f / %llu; bodies %.1f / %llu (by type %s); "
                    "traffic active %.1f / %llu, crashing %.1f / %llu, crashed total %u; rivals within 40 m %.1f / %llu of %u; player lap %d "
                    "section %d dist %.1f place %d speed %.1f m/s (at the window's start lap %d section %d dist %.1f), race timer %.1f s\n",
                    (unsigned long long)v, (unsigned long long)w_.samples, (unsigned long long)w_.crashed, a(kPartsLive), m(kPartsLive),
                    a(kPartsAwake), m(kPartsAwake), a(kWrecks), m(kWrecks), a(kWrecksAwake), m(kWrecksAwake), a(kBodiesN), m(kBodiesN),
                    types.empty() ? "-" : types.c_str(), a(kTrafficActive), m(kTrafficActive), a(kTrafficCrashing), m(kTrafficCrashing),
                    ld<std::uint32_t>(kCrashedCount), a(kRivalsNear), m(kRivalsNear),
                    in_race ? unsigned(ld<std::uint32_t>(kCarCount) - 1u) : 0u,
                    in_race ? int(ld<std::int32_t>(kCar0 + 0x10D4u)) : -1, in_race ? int(ld<std::int32_t>(kCar0 + 0x140Cu)) : -1,
                    in_race ? double(ld<float>(kCar0 + 0x1408u)) : 0.0, in_race ? int(ld<std::int16_t>(kCar0 + 0x10C0u)) : 0, double(speed),
                    w_.lap0, w_.sec0, double(w_.dist0), in_race ? double(ld<float>(kTimer)) : 0.0);
        std::fflush(stdout);
        w_ = Win{};
    }

    bool on_;
    Win w_;
};

}  // namespace b3native

#endif
