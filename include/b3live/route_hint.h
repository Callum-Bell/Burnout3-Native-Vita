// route_hint.h -- the race's route as soon as the game opens a file of its track folder (B3NATIVE_ROUTE_EARLY=1), so
// the renderer starts the route's decode then instead of at the STATIC.DAT header (read seconds later).
// The platform's GTFS open (src/native/platform_gtfs.cpp drive_open, the game thread) calls opened() with every name the
// game opens; while native_play says a loading screen is up (set_loading), a name with a TRACKS/<area>/<route>/ part
// becomes the hint (area and route, upper case); live.cpp takes it and, if that route's STATIC.DAT has a race route's unit
// count (16+), starts its decode at once. Header only; wall-time information for the renderer only.
#ifndef B3LIVE_ROUTE_HINT_H
#define B3LIVE_ROUTE_HINT_H

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace b3live {
namespace route_hint {

inline bool on() {
    static const bool v = [] { const char* e = std::getenv("B3NATIVE_ROUTE_EARLY"); return e && *e && *e != '0'; }();
    return v;
}

struct State {
    std::mutex m;
    std::string area, route, file;   // the hint (upper case) and the file whose open gave it
    std::uint64_t seq = 0;
    std::uint64_t ns = 0;            // when (steady clock)
    std::atomic<bool> loading{false};
};
inline State& state() {
    static State s;
    return s;
}

inline std::uint64_t now_ns() {
    return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// native_play: a loading screen is up / gone
inline void set_loading(bool up) {
    if (!on()) return;
    State& s = state();
    if (up && !s.loading.load(std::memory_order_relaxed)) {   // a new load: the same route again gives a new hint
        std::lock_guard<std::mutex> lk(s.m);
        s.area.clear();
        s.route.clear();
    }
    s.loading.store(up, std::memory_order_relaxed);
}

// the platform: the game opened `name` (e.g. "cdrom0:\TRACKS\US\C2_V1\GAMEDATA.BGD;1")
inline void opened(const std::string& name) {
    if (!on() || !state().loading.load(std::memory_order_relaxed)) return;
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
    for (std::size_t i = 0; i + 3 < parts.size(); ++i) {   // TRACKS, the area, the route, a file in it
        if (parts[i] != "TRACKS") continue;
        State& s = state();
        std::lock_guard<std::mutex> lk(s.m);
        if (s.area == parts[i + 1] && s.route == parts[i + 2]) return;
        s.area = parts[i + 1];
        s.route = parts[i + 2];
        s.file = parts.back();
        s.ns = now_ns();
        ++s.seq;
        return;
    }
}

// the renderer: the hint newer than `seen` (true: area / route / file / its time set, `seen` moved on)
inline bool take(std::uint64_t& seen, std::string& area, std::string& route, std::string& file, std::uint64_t& ns) {
    if (!on()) return false;
    State& s = state();
    std::lock_guard<std::mutex> lk(s.m);
    if (s.seq == seen) return false;
    seen = s.seq;
    area = s.area;
    route = s.route;
    file = s.file;
    ns = s.ns;
    return true;
}

}  // namespace route_hint
}  // namespace b3live

#endif
