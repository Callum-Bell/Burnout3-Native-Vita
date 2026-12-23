#pragma once
// The race HUD's first appearance decodes ~100 textures on the feed's decode worker while the race runs.
// B3NATIVE_HUD_KEYS_CACHE=1: the HUD textures a run decoded are kept in a file (ux0:data/burnout3/cache/hud_keys.txt on
// the Vita; $B3NATIVE_HUD_KEYS_FILE elsewhere): per texture its decoder key, raster address, palette argument and a
// content hash (FNV-1a 64 of the bytes the decode reads). A later run, outside races, checks those rasters in guest memory
// (b3hud_publish, a few a poll); a match is grabbed early (scene_capture.cpp b3scene_texture) and decoded by the same
// path (HudDecoder::prewarm). B3NATIVE_HUD_WARM_LOAD=1: the view also makes their GPU textures on the loading screen.
// Same picture (same bytes, same code), unless the game changed a raster's pixels without changing its header (the
// staleness a second race already has).
// B3NATIVE_HUD_GSMEM_REUSE=1: one GsMemory per HudDecoder (reset at each decode call) instead of a zeroed 4 MB per call.
// The decode timer (always on, log only) is read by live.cpp's FIRST-USE and LAP lines.
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace b3live {
namespace hud_prewarm {

inline bool env_on(const char* name) {
    const char* e = std::getenv(name);
    return e && *e && *e != '0';
}
inline bool keys_on() { static const bool on = env_on("B3NATIVE_HUD_KEYS_CACHE"); return on; }
inline bool gsmem_reuse() { static const bool on = env_on("B3NATIVE_HUD_GSMEM_REUSE"); return on; }
inline bool warm_load() { static const bool on = env_on("B3NATIVE_HUD_WARM_LOAD"); return on; }
// B3NATIVE_HUD_KEYS_SAVE=1 (with HUD_KEYS_CACHE): the keys file also merged at a FIRST-USE burst line and every 600 race
// passes while the race keys grew, written on a thread of its own (one at a time).
inline bool keys_save() { static const bool on = env_on("B3NATIVE_HUD_KEYS_SAVE"); return on; }
// B3NATIVE_HUD_WARM_EARLY=1 (with HUD_WARM_LOAD): the warm window opens at the route's GPU half end (finish_rest), not at
// the car set's end.
inline bool warm_early() { static const bool on = env_on("B3NATIVE_HUD_WARM_EARLY"); return on; }
// B3NATIVE_HUD_WARM_LOAD_N=<n> (default 8): textures made a loading pass. With it or WARM_EARLY, a pass makes none while
// the Vita's free user memory is under B3NATIVE_HUD_WARM_FREE_MB (default 24).
inline int warm_n() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_HUD_WARM_LOAD_N"); return e && *e ? std::max(1, std::min(256, std::atoi(e))) : 0; }();
    return n;
}
inline int warm_free_mb() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_HUD_WARM_FREE_MB"); return e && *e ? std::max(0, std::atoi(e)) : 24; }();
    return n;
}

inline std::uint64_t fnv(const std::uint8_t* p, std::size_t n, std::uint64_t h = 14695981039346656037ULL) {
    for (std::size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
// The decoder's key of raster `r` with palette argument `pal` from its header bytes [0, 0xC8) (hud.cpp texture():
// size / format, upload pointer, palette table, name, address, palette; TEX0 +0x3C left out: the texture cache rewrites
// its TBP). Odd: 0 is never a key.
inline std::uint64_t header_key(const std::uint8_t* h, std::uint32_t r, int pal) {
    std::uint64_t key = fnv(h + 0x0C, 0x1C);
    key = fnv(h + 0x90, 0x10, key);
    key = fnv(h + 0xA8, 0x20, key);
    key = fnv(reinterpret_cast<const std::uint8_t*>(&r), 4, key);
    return fnv(reinterpret_cast<const std::uint8_t*>(&pal), 4, key) | 1ULL;
}
// The content hash of raster `r` (its upload block and each DMAref'd packet, as hud.cpp raster_file reads them); 0: not
// readable. `read(addr, dst, n)` -> bool: the guest memory (game thread) or the feed's image (decoder).
template <class Read>
std::uint64_t content_hash(std::uint32_t r, Read&& read) {
    std::uint8_t h[0xC8];
    if (!read(r, h, 0xC8)) return 0;
    std::uint32_t up;
    std::memcpy(&up, h + 0x24, 4);
    up &= 0x0FFFFFFFU;
    std::uint8_t blk[16 + 64 * 16];
    if (!up || !read(up, blk, 16)) return 0;
    std::uint32_t n;
    std::memcpy(&n, blk, 4);
    if (n == 0 || n > 16 || !read(up, blk, 16 + 64 * n)) return 0;
    std::uint64_t c = fnv(blk, 16 + 64 * n);
    std::uint8_t buf[1024];
    for (std::uint32_t k = 0; k < n; ++k) {
        std::uint32_t ref, src;
        std::memcpy(&ref, blk + 16 + 64 * k + 48, 4);
        std::memcpy(&src, blk + 16 + 64 * k + 52, 4);
        src &= 0x0FFFFFFFU;
        if (((ref >> 28) & 7U) != 3U) continue;
        std::uint32_t left = (ref & 0xFFFFU) * 16U, at = src;
        while (left) {
            const std::uint32_t m = left < sizeof buf ? left : std::uint32_t(sizeof buf);
            if (!read(at, buf, m)) return 0;
            c = fnv(buf, m, c);
            at += m;
            left -= m;
        }
    }
    return c | 1ULL;
}

struct Entry {
    std::uint64_t key = 0, content = 0;
    std::uint32_t raster = 0;
    int palette = 0;
    std::uint32_t tries = 0;   // (the side holding it: checks so far)
};
struct State {
    std::mutex mu;
    std::vector<Entry> guest;     // the file's entries not grabbed yet (the game thread checks them)
    std::vector<Entry> grabbed;   // grabbed, not yet taken by the decoder
    std::atomic<bool> armed{false};   // the renderer: not drawing a race (front end, loading screens)
    std::atomic<std::uint32_t> n_file{0}, n_grabbed{0}, n_decoded{0}, n_dropped{0};
    std::atomic<std::uint64_t> grab_ns{0}, prewarm_ns{0};
};
inline State& state() { static State s; return s; }

// Item 0: every new texture decoded (the race's first use or a prewarm) and its time on the decoding thread
struct Timer {
    std::atomic<std::uint64_t> decoded{0}, ns{0}, gsmem_made{0};
};
inline Timer& timer() { static Timer t; return t; }

// The keys file: $B3NATIVE_HUD_KEYS_FILE, else ux0:data/burnout3/cache/hud_keys.txt on the Vita, else none
inline const std::string& keys_path() {
    static const std::string p = [] {
        if (const char* e = std::getenv("B3NATIVE_HUD_KEYS_FILE"); e && *e) return std::string(e);
#if defined(__vita__)
        return std::string("ux0:data/burnout3/cache/hud_keys.txt");
#else
        return std::string();
#endif
    }();
    return p;
}
constexpr std::size_t kMaxEntries = 2048;
// "B3HK 1" then one line a texture: key content raster palette (hex, palette signed decimal); a line that does not
// parse is skipped (every entry is checked against guest memory before use anyway)
inline std::vector<Entry> load_file(const std::string& path) {
    std::vector<Entry> v;
    if (path.empty()) return v;
    std::FILE* f = std::fopen(path.c_str(), "r");
    if (!f) f = std::fopen((path + ".tmp").c_str(), "r");   // a safe write cut between its remove and rename
    if (!f) return v;
    char line[160];
    if (!std::fgets(line, sizeof line, f) || std::strncmp(line, "B3HK 1", 6) != 0) { std::fclose(f); return v; }
    while (std::fgets(line, sizeof line, f) && v.size() < kMaxEntries) {
        unsigned long long k = 0, c = 0;
        unsigned r = 0;
        int pal = 0;
        if (std::sscanf(line, "%llx %llx %x %d", &k, &c, &r, &pal) != 4 || (k & 1ULL) == 0 || (c & 1ULL) == 0 || r == 0) continue;
        Entry e;
        e.key = k;
        e.content = c;
        e.raster = r;
        e.palette = pal;
        v.push_back(e);
    }
    std::fclose(f);
    return v;
}
// `have` (this run's decoded textures) first, then the file's other entries, at most kMaxEntries; written only when it
// adds an entry. Returns the entries written (0: unchanged / no file). `safe`: written to <path>.tmp, then renamed over the
// old file (a killed process never leaves a cut file).
inline std::size_t save_file(const std::string& path, const std::vector<Entry>& have, bool safe = false) {
    if (path.empty() || have.empty()) return 0;
    const std::vector<Entry> was = load_file(path);
    std::unordered_set<std::uint64_t> seen;
    for (const Entry& e : was) seen.insert(e.key ^ (e.content * 0x9E3779B97F4A7C15ULL));
    bool adds = false;
    for (const Entry& e : have) adds = adds || !seen.count(e.key ^ (e.content * 0x9E3779B97F4A7C15ULL));
    if (!adds) return 0;
    std::vector<Entry> out;
    std::unordered_set<std::uint64_t> put;
    for (const std::vector<Entry>* src : {&have, &was})
        for (const Entry& e : *src)
            if (out.size() < kMaxEntries && put.insert(e.key ^ (e.content * 0x9E3779B97F4A7C15ULL)).second) out.push_back(e);
    const std::string to = safe ? path + ".tmp" : path;
    std::FILE* f = std::fopen(to.c_str(), "w");
    if (!f) return 0;
    std::fprintf(f, "B3HK 1\n");
    for (const Entry& e : out)
        std::fprintf(f, "%016llx %016llx %08x %d\n", static_cast<unsigned long long>(e.key), static_cast<unsigned long long>(e.content),
                     unsigned(e.raster), e.palette);
    if (std::fclose(f) != 0) return 0;
    if (safe) {
        std::remove(path.c_str());   // (the Vita's rename does not replace a file)
        if (std::rename(to.c_str(), path.c_str()) != 0) return 0;
    }
    return out.size();
}

}  // namespace hud_prewarm
}  // namespace b3live
