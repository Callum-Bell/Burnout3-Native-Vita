// records.h -- media1: where a run's Time Attack ghosts (ghost.h) and speedrun best times (speedrun.h) are read and
// written. Two kinds of run do not make the player's own records:
//   - a replay playing (native_play --replay passes --replay-playback)
//   - a run whose mod set changes gameplay
//   - a SINGLE EVENT race with the SELECT OPTIONS page's TRAFFIC / LAPS / RIVALS not the game's
//   - a SINGLE EVENT ELIMINATOR
//   - a SINGLE EVENT race driven with a heavyweight (tools/native/heavy_race.h)
//   - a race with PC SETTINGS > GAME > GAMEPLAY's MIRROR MODE (bit 11) or CRASHBREAKER IN EVERY MODE outside Crash mode
//   - a SINGLE EVENT Road Rage with ROAD RAGE PARTS (tools/native/road_rage_parts.h): bit 25, "-loose-parts".
//   - a race with any of GAME > PARTY MODES (tools/native/party_modes.h): bit 24, "options-party".
//   - a race with TRAFFIC CHECK
//   - a SINGLE EVENT race with a traffic vehicle as the player's car (tools/native/traffic_cars.h)
#ifndef B3REPLAY_RECORDS_H
#define B3REPLAY_RECORDS_H

#include <cstdint>
#include <filesystem>
#include <string>

namespace b3replay::records {

struct Run {
    bool playback = false;      // a replay playing
    std::string gameplay_set;   // b3mod::gameplay_set_hash (16 hex); "": no mod changes gameplay
    std::uint64_t race_options = 0;   // the race's record word (0: the game's own race)
};

// the folder of a race's options, from the race's records word (64 bits; bit 15 set: options; every owner of every bit:
// tests/test_bit_owners.cpp).
inline std::string options_folder(std::uint64_t w) {
    if (!(w & 0x8000u)) return "";
    const unsigned t = unsigned(w & 3u) | unsigned(w >> 16 & 1u) << 2, l = unsigned(w >> 2 & 15u), r = unsigned(w >> 6 & 7u),
                   m = unsigned(w >> 20 & 7u);
    static const char* const kTraffic[6] = {"off", "light", "normal", "heavy", "busy", "extreme"};
    std::string s = "options";
    if (w & 0x4000u) s += "-eliminator";
    if (w & 0x0200u) s += "-timed";        // TIMED ELIMINATION (raceopts' word bit 9)
    if (w & 0x2000u) s += "-heavyweights";   // heavyseries
    if (w & 0x0800u) s += "-mirror";          // gameopts
    if (w & 0x1000u) s += "-crashbreaker";
    if (w & 0x01000000ull) s += "-party";      // any PARTY MODE (tools/native/party_modes.h; records word bit 24)
    if (w & 0x0400u) s += "-manual";       // TRANSMISSION Manual (raceopts' word bit 10)
    if (w & 0x10000000u) s += "-trafficcars";   // trafficseries
    if (w & 0x20000000u) s += "-extracars";     // customseries
    if (t != 2 && t < 6) s += std::string("-traffic-") + kTraffic[t];
    if (l) s += "-laps-" + std::to_string(l);
    if (r) s += "-rivals-" + std::to_string(r);
    if (w & 0x20000u) s += "-standing-start";
    if (w & 0x40000u) s += "-roadrage-ai";
    if (w & 0x80000u) s += "-all-points";
    if (m >= 1 && m <= 4) { static const int kMin[5] = {0, 1, 2, 3, 5}; s += "-time-limit-" + std::to_string(kMin[m]); }
    if (w & 0x800000u) s += "-varied-traffic";
    if (w & 0x2000000u) s += "-loose-parts";   // ROAD RAGE PARTS (bit 25)
    if (const unsigned c = unsigned(w >> 35 & 7u); c >= 1 && c <= 7) {   // RIVALS' CARS
        static const char* const kCars[8] = {"", "compact", "muscle", "coupe", "sports", "super", "heavyweights", "same"};
        s += std::string("-rival-cars-") + kCars[c];
    }
    if (w & 0x4000000000ull) s += "-rival-cars-mixed";   // RIVALS' CARS Mixed (bit 38)
    if (const unsigned d = unsigned(w >> 32 & 7u); d >= 1 && d <= 4) {   // DEFORMATION
        static const char* const kDeform[5] = {"", "none", "50", "150", "200"};
        s += std::string("-deformation-") + kDeform[d];
    }
    if (const unsigned k = unsigned(w >> 26 & 3u); k == 1 || k == 2)   // TRAFFIC CHECK Revenge / Extreme
        s += k == 1 ? "-trafficcheck" : "-trafficcheck-extreme";
    return s;
}

// The folder the run reads from (and writes to, when it writes): `base` itself, or its set's folder. "" stays "".
inline std::string folder(const std::string& base, const Run& r) {
    if (base.empty()) return base;
    std::filesystem::path p(base);
    if (!r.gameplay_set.empty()) p /= "modded-" + r.gameplay_set;
    if (const std::string o = options_folder(r.race_options); !o.empty()) p /= o;
    return p.string();
}
// Whether the run writes its records at all (a folder given, and not a replay playing)
inline bool writes(const std::string& base, const Run& r) { return !base.empty() && !r.playback; }

}  // namespace b3replay::records

#endif
