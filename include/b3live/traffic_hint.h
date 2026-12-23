// traffic_hint.h -- the race's traffic set as the game itself loads it (B3NATIVE_CARSET_GAME=1, default 0), so the renderer
// loads every traffic model on the loading screen, on any route and its first race (the learnt list is only written by
// playing, and mid-race model loads stall passes). The game reads its whole traffic set during the race's load (each
// PVEH/<class>/CARn.BTV read whole after its open) and opens no traffic file in the race.
// The platform's GTFS open (platform_gtfs.cpp drive_open, the game thread) calls opened() with every name the game opens: an
// open of a track's GAMEDATA.BGD (a race load's first file) or another route's track file starts a new set; an open of
// PVEH\<class>\<file>.BTV joins it. View::car_set_game queues each file's paints and LOD blocks. Names only.
#ifndef B3LIVE_TRAFFIC_HINT_H
#define B3LIVE_TRAFFIC_HINT_H

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace b3live {
namespace traffic_hint {

inline bool on() {
    static const bool v = [] { const char* e = std::getenv("B3NATIVE_CARSET_GAME"); return e && *e == '1'; }();
    return v;
}

struct State {
    std::mutex m;
    std::string route;                // "<AREA>_<ROUTE>" (upper case), the set's route
    std::vector<std::string> files;   // "PVEH/<CLASS>/<FILE>.BTV" (upper case), in the game's open order
    std::uint64_t gen = 0;            // a new set
};
inline State& state() {
    static State s;
    return s;
}

// the platform: the game opened `name` (e.g. "cdrom0:\PVEH\HEVY\CAR18.BTV;1")
inline void opened(const std::string& name) {
    if (!on()) return;
    std::vector<std::string> parts;
    std::string cur;
    for (char c : name) {
        if (c == '\\' || c == '/' || c == ':') {
            if (!cur.empty()) parts.push_back(cur);
            cur.clear();
        } else {
            cur += char(std::toupper(static_cast<unsigned char>(c)));
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    if (parts.empty()) return;
    if (const std::size_t semi = parts.back().find(';'); semi != std::string::npos) parts.back().resize(semi);
    State& s = state();
    for (std::size_t i = 0; i + 3 < parts.size(); ++i) {   // TRACKS, the area, the route, a file in it
        if (parts[i] != "TRACKS") continue;
        const std::string route = parts[i + 1] + "_" + parts[i + 2];
        std::lock_guard<std::mutex> lk(s.m);
        if (parts.back() == "GAMEDATA.BGD" || route != s.route) {
            s.route = route;
            s.files.clear();
            ++s.gen;
        }
        return;
    }
    const std::size_t n = parts.size();
    if (n < 3 || parts[n - 3] != "PVEH") return;
    const std::string& f = parts[n - 1];
    if (f.size() < 5 || f.compare(f.size() - 4, 4, ".BTV") != 0) return;
    const std::string tail = parts[n - 3] + "/" + parts[n - 2] + "/" + f;
    std::lock_guard<std::mutex> lk(s.m);
    if (s.route.empty()) return;   // (no race load seen yet: a front end page's traffic car)
    for (const std::string& x : s.files)
        if (x == tail) return;
    s.files.push_back(tail);
}

// the renderer: the names of `route`'s set past `seen` (a new set: from its start; `gen` / `seen` moved on). False: no
// set for that route.
inline bool take(const std::string& route, std::uint64_t& gen, std::size_t& seen, std::vector<std::string>& out) {
    out.clear();
    if (!on()) return false;
    State& s = state();
    std::lock_guard<std::mutex> lk(s.m);
    if (s.route.empty() || s.route != route) return false;
    if (s.gen != gen) { gen = s.gen; seen = 0; }
    for (std::size_t i = seen; i < s.files.size(); ++i) out.push_back(s.files[i]);
    seen = s.files.size();
    return true;
}

}  // namespace traffic_hint
}  // namespace b3live

#endif
