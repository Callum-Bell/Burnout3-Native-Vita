// race_probe.h -- native mode, drift harness: B3NATIVE_RACE_PROBE=<file>: one record per game tick of a race
//   gWorld 0x522660 (CB3World)                                        [C func_0019A550 = CB3World::Update]
//     +0x1C dt (f32, the tick's step), +0x20 the race timer (f32 s; the game-speed meter's "world time" 0x522680)
//     +0x12AD10 nonzero: a world is up (Update returns at once otherwise)
//     +0x1437F0 / +0x1437F1 paused (F1 = a streamed track not ready: the timer stops; Update returns before the cars)
//     +0x12AD1C race-car count, +0x12AD28 CB3RaceCar* [6] (+0x12AD40 is not a block count: 1 with 6 cars, [V])
//     +0x12AD50 + 0x27D0 i: race car i's block (the list's pointers point here; car 0 = the player)
//     +0x3C98C + 0x30 i: car i's CB3RaceCarPhysics* (UpdateRaceCarEffects' argument)
//     +0x4DE0 CB3TrafficSystem: +0x127D0 254 CB3TrafficVehicle of 0x180 [C scene_capture.cpp, capture.h] +0xA0 position
//     0x64517C crashed-vehicle count                                             [C scene_capture.cpp]
// The file (text, one line each; race_drift.py parses it): <hash>: word-wise 64-bit of the car blocks [0, 0x27D0), the
// cars' physics [0, 0x900), gWorld [0, 0x60) and the traffic array
//   race car block (CB3RaceCar), CB3Score at +0x10C0
//     +0x10C0 s16 race place, 1-based (CB3RacePosition::Update 0x154770 sorts by IsAheadOf and writes m + 1) [C]
//     +0x10C8 finished state (0 = racing; SetFinished 0x151780; CB3World::Update's timeout test) [C]
//     +0x10D4 the lap (score +0x14: -1 until the start line, 0.. after) [C capture.h ghost1 / speedrun1]
//     +0x133C score state (+0x27C: 0 countdown, 1 start, 2 racing, 3 finished) [IsAheadOf]
//     +0x1408 f32 / +0x140C / +0x1410 the progress IsAheadOf 0x15AE40 orders by
//     +0x16B4 health (score +0x5F4), +0x11C4 boost (CB3Burn +0x38) [C b3tune/tune.h]
//     +0x16CC finish time, +0x18EA crashing (StartCrashing / the crash camera) [C func_0019A550, scene_capture.cpp]
//   CB3RaceCarPhysics: +0xBC the speed (m/s; the W lane of +0xB0, player 1's speedometer source)
//   # race_probe 1 ...                                       header (the settings)
//   R <race> <tick> <vblank> <ncars> <setup hash>             a race begins (the first Update with the cars listed)
//   T <race> <sim> <tick> <vblank> <dt> <timer> <paused> <hash> one Update call
//   C <i> <x> <y> <z> <speed> <place> <lap> <plap> <psec> <pdist> <state> <fin> <crash> <health> <ftime> each car
//                                                             B3NATIVE_RACE_PROBE_TRAFFIC ticks (default 30, 0 = never)
#ifndef B3NATIVE_RACE_PROBE_H
#define B3NATIVE_RACE_PROBE_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "b3host/call.h"
#include "hook_table.h"
#include "platform.h"

namespace b3native {

class RaceProbe {
public:
    static constexpr b3host::gaddr kUpdate = 0x00135180u;   // CB3OnePlayerStage::Update (the race's step; not 0x19A550)
    static constexpr b3host::gaddr kWorld = 0x00522660u;
    static constexpr b3host::gaddr kTimer = kWorld + 0x20u;   // 0x522680, the game-speed meter's world time
    static constexpr b3host::gaddr kCarCount = kWorld + 0x12AD1Cu, kCarList = kWorld + 0x12AD28u;
    static constexpr b3host::gaddr kCar0 = kWorld + 0x12AD50u;
    static constexpr std::uint32_t kCarSize = 0x27D0u;
    static constexpr b3host::gaddr kPhysList = kWorld + 0x3C98Cu;
    static constexpr b3host::gaddr kTraffic = kWorld + 0x4DE0u + 0x127D0u;
    static constexpr unsigned kTrafficN = 254;
    static constexpr std::uint32_t kTrafficSize = 0x180u;
    static constexpr b3host::gaddr kCrashedCount = 0x0064517Cu;
    static constexpr std::uint32_t kPhysHashBytes = 0x900u;

    // The probe's file (B3NATIVE_RACE_PROBE), empty: off
    static std::string requested() {
        const char* e = std::getenv("B3NATIVE_RACE_PROBE");
        return e && *e && std::strcmp(e, "0") != 0 ? std::string(e) : std::string();
    }

    bool install(HookTable& hooks, const std::string& path) {
        if (!hooks.has_row(kUpdate)) {
            std::fprintf(stderr, "race_probe: 0x%08X has no native row: no probe\n", unsigned(kUpdate));
            return false;
        }
        f_ = std::fopen(path.c_str(), "wb");
        if (!f_) {
            std::fprintf(stderr, "race_probe: cannot write %s: no probe\n", path.c_str());
            return false;
        }
        buf_.resize(256u << 10);   // the Vita: a 256 KB buffer streamed to ux0, no big allocation
        std::setvbuf(f_, buf_.data(), _IOFBF, buf_.size());
        if (const char* e = std::getenv("B3NATIVE_RACE_PROBE_TRAFFIC")) traffic_every_ = static_cast<unsigned>(std::strtoul(e, nullptr, 10));
        if (const char* e = std::getenv("B3NATIVE_RACE_PROBE_HASH")) hash_on_ = *e != '0';
        if (const char* e = std::getenv("B3NATIVE_RACE_PROBE_WHEELS")) wheels_ = *e == '1';   // WHEEL-RESPAWN
        if (const char* e = std::getenv("B3NATIVE_POKE")) parse_pokes(e);
        std::string error;
        std::vector<Hook> set = {{kUpdate, HookLayer::kPort, &on_update, &next_}};
        if (const char* e = std::getenv("B3NATIVE_RACE_PROBE_DRAG"); e && *e) drag_ = std::strtof(e, nullptr);   // self-test: not exact
        if (!hooks.install("port:race_probe", set, &error)) {
            std::fprintf(stderr, "race_probe: %s: no probe\n", error.c_str());
            std::fclose(f_);
            f_ = nullptr;
            return false;
        }
        instance() = this;
        std::fprintf(f_, "# race_probe 1 traffic_every=%u hash=%d pokes=%zu drag=%.9g\n", traffic_every_, int(hash_on_),
                     pokes_.size(), double(drag_));
        std::printf("race_probe: a record per game tick to %s (CB3OnePlayerStage::Update 0x%08X wrapped; traffic every %u, hash %s, %zu poke(s))\n",
                    path.c_str(), unsigned(kUpdate), traffic_every_, hash_on_ ? "on" : "off", pokes_.size());
        std::fflush(stdout);
        return true;
    }
    ~RaceProbe() { close(); }
    void close() {
        if (!f_) return;
        if (in_race_) std::fprintf(f_, "E %u %llu end\n", race_, ull(sim_));
        std::fclose(f_);
        f_ = nullptr;
        std::printf("race_probe: %u race(s), %llu Update calls recorded\n", race_, ull(records_));
        if (instance() == this) instance() = nullptr;
    }
    // The race tick of the latest Update (scene_capture's shot tag): (race << 32) | sim, ~0 outside a race
    static std::uint64_t tag() {
        const RaceProbe* p = instance();
        return p && p->in_race_ ? (std::uint64_t(p->race_) << 32) | p->sim_ : ~0ull;
    }

private:
    struct Poke {
        std::uint64_t sim = 0;
        int base = 0;   // 0 absolute, 1 car block, 2 physics
        unsigned index = 0;
        std::uint32_t addr = 0, x = 0;
        bool done = false;
    };
    static unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }
    static RaceProbe*& instance() { static RaceProbe* p = nullptr; return p; }
    static std::uint32_t u32(b3host::gaddr a) { return b3host::load<std::uint32_t>(a); }
    static float f32(b3host::gaddr a) { const std::uint32_t w = u32(a); float f; std::memcpy(&f, &w, 4); return f; }
    static int dm(float f) { return static_cast<int>(f * 10.0f + (f < 0 ? -0.5f : 0.5f)); }

    void parse_pokes(const char* s) {
        for (const char* q = s; q && *q;) {
            Poke p;
            char* end = nullptr;
            p.sim = std::strtoull(q, &end, 10);
            if (end == q || *end != ':') break;
            q = end + 1;
            if (std::strncmp(q, "car", 3) == 0 || std::strncmp(q, "phys", 4) == 0) {
                p.base = q[0] == 'c' ? 1 : 2;
                q += p.base == 1 ? 3 : 4;
                p.index = static_cast<unsigned>(std::strtoul(q, &end, 10));
                if (*end != '+') break;
                q = end + 1;
            }
            p.addr = static_cast<std::uint32_t>(std::strtoul(q, &end, 16));
            if (*end != ':') break;
            q = end + 1;
            p.x = static_cast<std::uint32_t>(std::strtoul(q, &end, 16));
            pokes_.push_back(p);
            q = *end == ',' ? end + 1 : end;
        }
    }

    static void on_update(const b3host::CallArgs& a, b3host::CallResult& r) {   // a.gpr[0]: the stage, not the world
        next_(a, r);
        if (RaceProbe* p = instance()) p->sample();
    }

    struct Hash {
        std::uint64_t h = 0xCBF29CE484222325ull;
        void range(b3host::gaddr a, std::uint32_t n) {
            const auto* p = static_cast<const std::uint8_t*>(b3host::host_pointer(a, n));
            if (!p) { word(0xDEADull ^ a); return; }
            for (std::uint32_t k = 0; k + 8 <= n; k += 8) {
                std::uint64_t w;
                std::memcpy(&w, p + k, 8);
                word(w);
            }
        }
        void word(std::uint64_t w) { h = (h ^ w) * 0x100000001B3ull; }
    };

    std::uint64_t hash_state(std::uint32_t ncars) const {
        Hash h;
        h.range(kWorld, 0x60);
        for (std::uint32_t i = 0; i < ncars; ++i) {
            h.range(kCar0 + kCarSize * i, kCarSize);
            if (const std::uint32_t ph = u32(kPhysList + 0x30u * i); b3host::host_pointer(ph, kPhysHashBytes)) h.range(ph, kPhysHashBytes);
        }
        h.range(kTraffic, kTrafficN * kTrafficSize);
        return h.h;
    }

    void sample() {   // the world at its fixed address (gWorld 0x522660)
        if (!f_) return;
        const std::uint32_t ncars = u32(kCarCount);
        const bool race = ncars >= 1 && ncars <= 6 && u32(kCarList) == kCar0;
        const std::uint64_t vb = platform_vblank();
        if (!race) {
            if (in_race_) {
                std::fprintf(f_, "E %u %llu end\n", race_, ull(sim_));
                in_race_ = false;
            }
            return;
        }
        const float timer = f32(kTimer);
        if (in_race_ && (ncars != ncars_ || timer + 1.0f < last_timer_)) {   // another race without an unlisted gap
            std::fprintf(f_, "E %u %llu end\n", race_, ull(sim_));
            in_race_ = false;
        }
        if (!in_race_) {
            in_race_ = true;
            ++race_;
            sim_ = 0;
            tick_ = 0;
            ncars_ = ncars;
            std::fprintf(f_, "R %u %llu %llu %u %016llx\n", race_, ull(tick_), ull(vb), ncars, ull(hash_state(ncars)));
        }
        last_timer_ = timer;
        ++tick_;
        ++records_;
        const bool paused = b3host::load<std::uint8_t>(kWorld + 0x1437F0u) != 0 || b3host::load<std::uint8_t>(kWorld + 0x1437F1u) != 0;
        if (!paused) ++sim_;
        const std::uint64_t h = hash_on_ ? hash_state(ncars) : 0;
        std::fprintf(f_, "T %u %llu %llu %llu %.9g %.9g %d %016llx\n", race_, ull(sim_), ull(tick_), ull(vb), double(f32(kWorld + 0x1Cu)),
                     double(timer), int(paused), ull(h));
        for (std::uint32_t i = 0; i < ncars; ++i) {
            const b3host::gaddr c = u32(kCarList + 4u * i);
            if (!b3host::host_pointer(c, kCarSize)) continue;
            const b3host::gaddr ph = u32(kPhysList + 0x30u * i);
            const float speed = b3host::host_pointer(ph, 0xC0) ? f32(ph + 0xBCu) : 0.0f;
            std::fprintf(f_, "C %u %.9g %.9g %.9g %.9g %d %d %d %d %.9g %d %d %d %.9g %.9g\n", i, double(f32(c + 0x30)), double(f32(c + 0x34)),
                         double(f32(c + 0x38)), double(speed), int(b3host::load<std::int16_t>(c + 0x10C0)),
                         int(b3host::load<std::int32_t>(c + 0x10D4)), int(b3host::load<std::int32_t>(c + 0x1410)),
                         int(b3host::load<std::int32_t>(c + 0x140C)), double(f32(c + 0x1408)), int(b3host::load<std::int32_t>(c + 0x133C)),
                         int(b3host::load<std::int32_t>(c + 0x10C8)), int(b3host::load<std::uint8_t>(c + 0x18EA)), double(f32(c + 0x16B4)),
                         double(f32(c + 0x16CC)));
        }
        unsigned active = 0, crashing = 0;
        long long sx = 0, sz = 0;
        const bool full = traffic_every_ && (sim_ % traffic_every_) == 0 && !paused;
        std::string line;
        if (full) line = "P";
        for (unsigned k = 0; k < kTrafficN; ++k) {
            const b3host::gaddr t = kTraffic + kTrafficSize * k;
            const std::uint8_t fl = b3host::load<std::uint8_t>(t + 0x174);
            if (!(fl & 1)) continue;
            ++active;
            if (fl & 4) ++crashing;
            const int x = dm(f32(t + 0xA0)), y = dm(f32(t + 0xA4)), z = dm(f32(t + 0xA8));
            sx += x;
            sz += z;
            if (full) {
                char b[48];
                std::snprintf(b, sizeof b, " %u:%d:%d:%d", k, x, y, z);
                line += b;
            }
        }
        std::fprintf(f_, "F %u %u %u %lld %lld\n", active, crashing, u32(kCrashedCount), sx, sz);
        if (wheels_) wheel_lines(ncars);
        if (full) std::fprintf(f_, "%s\n", line.c_str());
        for (Poke& p : pokes_) {
            if (p.done || race_ != 1 || p.sim != sim_ || paused) continue;
            b3host::gaddr a = p.addr;
            if (p.base == 1) a += kCar0 + kCarSize * p.index;
            if (p.base == 2) a += u32(kPhysList + 0x30u * p.index);
            if (!b3host::host_pointer(a, 4)) continue;
            b3host::store<std::uint32_t>(a, u32(a) ^ p.x);
            p.done = true;
            std::fprintf(f_, "K %u %llu %08x %08x\n", race_, ull(sim_), unsigned(a), unsigned(p.x));
        }
        if (drag_ != 1.0f && !paused && b3host::load<std::int32_t>(kCar0 + 0x133Cu) >= 2) {   // the self-test's drag, racing only
            for (std::uint32_t i = 0; i < ncars; ++i) {
                const b3host::gaddr ph = u32(kPhysList + 0x30u * i);
                if (!b3host::host_pointer(ph + 0xB0u, 12)) continue;
                for (std::uint32_t k = 0; k < 12; k += 4) b3host::store<float>(ph + 0xB0u + k, b3host::load<float>(ph + 0xB0u + k) * drag_);
            }
        }
    }
    static std::uint64_t platform_vblank() { return b3native::platform::vblank_count(); }

    static inline HookEntry next_ = nullptr;
    float drag_ = 1.0f;
    std::FILE* f_ = nullptr;
    std::vector<char> buf_;
    std::vector<Poke> pokes_;
    // WHEEL-RESPAWN (B3NATIVE_RACE_PROBE_WHEELS=1, log only): each race car's wheels as RenderVehicle draws them
    //   W <i> <199B> <n> then per wheel: <state> <x> <y> <z>, the wheel matrix's position in the car's frame: VehicleParams
    //   (car + 0x80) +0x40 w is local to EssentialParams +0x00 (the car's main matrix) unless its state (+0x4AC + w) is 3
    //   (world space: a wheel off): then the world position taken back into the car's frame. +0x199B: CB3RaceCar::Draw
    //   draws the car at +0x1920 instead (the frame used here too while it is set). <n> = vehicle data (+0x40) +0x0D.
    void wheel_lines(std::uint32_t ncars) {
        for (std::uint32_t i = 0; i < ncars; ++i) {
            const b3host::gaddr c = u32(kCarList + 4u * i);
            if (!b3host::host_pointer(c, kCarSize)) continue;
            const b3host::gaddr data = u32(c + 0x40u) & 0x01FFFFFFu;
            if (!b3host::host_pointer(data, 0x70)) continue;
            const int nw = std::min(6, std::max(0, int(b3host::load<std::int8_t>(data + 0x0Du))));
            const bool swap = b3host::load<std::uint8_t>(c + 0x199Bu) != 0;
            const b3host::gaddr mm = swap ? c + 0x1920u : c;
            float r[3][3], t[3];
            for (int k = 0; k < 3; ++k) {
                for (int j = 0; j < 3; ++j) r[k][j] = f32(mm + 0x10u * k + 4u * j);
                t[k] = f32(mm + 0x30u + 4u * k);
            }
            std::fprintf(f_, "W %u %d %d", i, int(swap), nw);
            const b3host::gaddr vp = c + 0x80u;
            for (int w = 0; w < nw; ++w) {
                const int st = b3host::load<std::uint8_t>(vp + 0x4ACu + w);
                float x = f32(vp + 0x40u * w + 0x30u), y = f32(vp + 0x40u * w + 0x34u), z = f32(vp + 0x40u * w + 0x38u);
                if (st == 3) {   // world -> the car's frame
                    const float d[3] = {x - t[0], y - t[1], z - t[2]};
                    x = d[0] * r[0][0] + d[1] * r[0][1] + d[2] * r[0][2];
                    y = d[0] * r[1][0] + d[1] * r[1][1] + d[2] * r[1][2];
                    z = d[0] * r[2][0] + d[1] * r[2][1] + d[2] * r[2][2];
                }
                std::fprintf(f_, " %d %.3f %.3f %.3f", st, double(x), double(y), double(z));
            }
            // then: P <the car's CB3RaceCarPhysics*> Z <the body zones' (VehicleParams +0x500, 8 x 0x40) largest difference
            // from identity> (Reset 0x3DAEE0 makes them identity; a deform moves them)
            float zdev = 0.0f;
            for (int zi = 0; zi < 8; ++zi)
                for (int k = 0; k < 4; ++k)
                    for (int j = 0; j < 3; ++j) {
                        const float want = (k == j) ? 1.0f : 0.0f;
                        zdev = std::max(zdev, std::fabs(f32(vp + 0x500u + 0x40u * zi + 0x10u * k + 4u * j) - want));
                    }
            std::fprintf(f_, " P %08x Z %.3f", unsigned(u32(kPhysList + 0x30u * i) & 0x01FFFFFFu), double(zdev));
            std::fputc('\n', f_);
        }
    }
    bool wheels_ = false;
    unsigned traffic_every_ = 30;
    bool hash_on_ = true;
    bool in_race_ = false;
    unsigned race_ = 0;
    std::uint32_t ncars_ = 0;
    float last_timer_ = 0;
    std::uint64_t sim_ = 0, tick_ = 0, records_ = 0;
};

// Keys on page (B3NATIVE_KEYS_ON_PAGE=<reference log>): the --keys script re-anchored to the menu's page changes
class KeysOnPage {
public:
    static constexpr b3host::gaddr kMenuPage = 0x01E90430u;   // CB3MenuPageManager +0x1F0 (fast_load.h kMenuCurrentPage)
    // null: off (unset, or the reference log has no page lines)
    static std::unique_ptr<KeysOnPage> requested(const std::vector<std::uint64_t>& key_vblanks) {
        const char* e = std::getenv("B3NATIVE_KEYS_ON_PAGE");
        if (!e || !*e) return nullptr;
        auto k = std::make_unique<KeysOnPage>();
        if (!k->load(e, key_vblanks)) return nullptr;
        return k;
    }
    bool load(const char* path, const std::vector<std::uint64_t>& key_vblanks) {
        std::FILE* f = std::fopen(path, "r");
        if (!f) { std::fprintf(stderr, "keys_on_page: cannot read %s: keys at their VBlanks\n", path); return false; }
        char line[512];
        std::uint32_t last = 0xFFFFFFFFu;
        while (std::fgets(line, sizeof line, f)) {
            const char* p = std::strstr(line, "native_play: VBlank ");
            unsigned long long v = 0;
            unsigned page = 0;
            if (p && std::sscanf(p, "native_play: VBlank %llu: menu page %x", &v, &page) == 2 && page != last) {
                ref_.push_back({v, page});
                last = page;
            }
        }
        std::fclose(f);
        if (ref_.empty()) { std::fprintf(stderr, "keys_on_page: no page lines in %s (B3NATIVE_PAGE_LOG=1): keys at their VBlanks\n", path); return false; }
        for (std::uint64_t e : key_vblanks) {
            int k = -1;
            for (std::size_t j = 0; j < ref_.size() && ref_[j].first <= e; ++j) k = int(j);
            anchor_.push_back(k);
            offset_.push_back(k < 0 ? e : e - ref_[std::size_t(k)].first);
        }
        std::printf("keys_on_page: %zu key events tied to %zu page changes of %s (B3NATIVE_KEYS_ON_PAGE)\n", key_vblanks.size(), ref_.size(), path);
        std::fflush(stdout);
        return true;
    }
    // every VBlank before the keys: this run's page changes
    void vblank(std::uint64_t v) {
        const std::uint32_t page = b3host::load<std::uint32_t>(kMenuPage);
        if (page == last_) return;
        last_ = page;
        const std::size_t k = seen_.size();
        seen_.push_back(v);
        if (k < ref_.size() && ref_[k].second != page)
            std::printf("keys_on_page: VBlank %llu: page change %zu is to %08X, the reference's to %08X\n", static_cast<unsigned long long>(v), k,
                        unsigned(page), unsigned(ref_[k].second));
        else if (k < ref_.size() && v != ref_[k].first)
            std::printf("keys_on_page: VBlank %llu: page change %zu (%08X) %+lld VBlanks from the reference\n", static_cast<unsigned long long>(v), k,
                        unsigned(page), static_cast<long long>(v) - static_cast<long long>(ref_[k].first));
        std::fflush(stdout);
    }
    bool due(std::size_t i, std::uint64_t v) const {
        if (i >= anchor_.size()) return false;
        const int k = anchor_[i];
        if (k < 0) return offset_[i] <= v;
        if (std::size_t(k) >= seen_.size()) return false;
        return seen_[std::size_t(k)] + offset_[i] <= v;
    }

private:
    std::vector<std::pair<std::uint64_t, std::uint32_t>> ref_;
    std::vector<int> anchor_;
    std::vector<std::uint64_t> offset_, seen_;
    std::uint32_t last_ = 0xFFFFFFFFu;
};

}  // namespace b3native

#endif
