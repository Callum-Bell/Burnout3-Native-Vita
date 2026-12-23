#include "view.h"
#include "b3gfx/perf.h"   // r9B: the tick-prep worker stages
#include "b3gfx/batch.h"  // the GXM backend's instanced runs (B3_BATCH_STATS)
#include "b3gfx/rmark.h"  // the render thread's marks (B3VITA_RPROF)
#include "b3live/longframe.h"   // draw_list's parts in the LONG-1 split (B3VITA_LONGFRAME_SPLIT)
#include "b3live/sync_tag.h"    // the synced device calls by draw_list part (B3NATIVE_RENDER_PIPE_SYNC_TAG)
#include "b3live/loop_stall.h"  // the loop stall finder (B3NATIVE_LOOP_STALL_MS)
#include "b3live/route_hint.h"     // the game's loading screen (car_set_step's hold)
#include "b3live/traffic_hint.h"   // B3NATIVE_CARSET_GAME: the traffic files the game opened
#include "b3host/movie_fill.h"   // the side fill in integers (fill_blur), the movie worker's fill
#include "nativeaudio.h"   // the rain's sound
#include "photomode.h"     // the rain off under the pause menu and in photo mode
#include "carmatch.h"   // match_car
#include "thumb_release.h"
#include "b3port/user_dir.h"   // the cars folders
#include "../../tools/native/extra_series.h"   // the folders read as the game reads them
#include "carlook.h"
#include "ghost.h"
#include "taillights.h"   // taillights

#include <fstream>
#include <functional>

#include "globe.h"
#include "fastforward.h"   // LagReliefScope
#include "loadarena.h"     // B3NATIVE_LOAD_ARENA: the route load's buffers out of the heap
#include "splitlayout.h"
#include "b3asset/postfx.h"

#include <algorithm>
#include <optional>
#include <atomic>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <mutex>    // B3_CAR_SET_CLEAR once
#include <thread>   // RACE-HITCH H1 (car_set_step's bounded wait)
#include <filesystem>
#include <set>
#if defined(__GLIBC__) || defined(__vita__)
#include <malloc.h>
#endif
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>   // the HUD build's thread CPU time (runClocks)
#include <psp2/kernel/cpu.h>         // sceKernelGetCpuId (B3NATIVE_PREP_RAISE_SAFE)
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/sysmem.h>      // sceKernelGetFreeMemorySize (the memory floor)
#else
#include <ctime>
#endif
#include <tuple>

#include "b3asset/car.h"
#include "b3asset/enviro.h"
#include "b3asset/png.h"
#include "b3asset/discfs.h"
#include "b3asset/export.h"
#include "b3asset/hdpack.h"
#include "b3report/sysinfo.h"   // the process's memory around the HD prepare (the preload line)
#include "b3asset/track.h"
#include "routecache.h"

namespace fs = std::filesystem;

namespace b3replay {

// night: the players' own headlights a bit brighter than the other cars' (not a sim)
constexpr float kPlayerBeamGain = 1.5f;

// B3NATIVE_WORLD_BATCH's one default (read at the route's load by the build and the reorder). The rule: default 2 if it
// saves >= 2 ms in the heavy-track window and the shots show only tie pixels.
constexpr int kWorldBatchDefault = 0;
static int world_batch_mode() {
    const char* e = std::getenv("B3NATIVE_WORLD_BATCH");
    return e && *e ? std::atoi(e) : kWorldBatchDefault;
}
namespace {

// ---- asset matching -------------------------------------------------------------------------------------------------

// The route whose STATIC.DAT has the captured file size (+0x04) and unit count (+0x54).
float route_score(const fs::path& route, const std::vector<std::uint8_t>& st, const std::vector<const Tick*>& samples) {
    std::vector<std::uint8_t> sm;
    if (!b3asset::read_file((route / "STREAMED.DAT").string(), sm)) return 1e30f;
    auto u32 = [](const std::vector<std::uint8_t>& d, std::size_t o) {
        std::uint32_t v = 0;
        if (o + 4 <= d.size()) std::memcpy(&v, d.data() + o, 4);
        return v;
    };
    auto f32 = [&](std::size_t o) { float v = 0; if (o + 4 <= sm.size()) std::memcpy(&v, sm.data() + o, 4); return v; };
    std::int16_t nunits = 0;
    std::memcpy(&nunits, st.data() + 0x54, 2);
    const std::size_t utab = u32(st, 0x58);
    std::vector<float> d;
    for (const Tick* tp : samples) {
        const auto& t = *tp;
        if (!t.cam.valid || t.current_unit < 0 || t.current_unit >= nunits) continue;
        const std::size_t hi = u32(st, utab + 16 * std::size_t(t.current_unit));
        if (hi + 0x50 > sm.size()) continue;
        float c[3] = {};
        for (int q = 0; q < 4; ++q)
            for (int k = 0; k < 3; ++k) c[k] += f32(hi + 0x10 + 16 * std::size_t(q) + 4 * std::size_t(k)) / 4;
        const float dx = t.cam.m.r[3][0] - c[0], dz = t.cam.m.r[3][2] - c[2];
        d.push_back(std::sqrt(dx * dx + dz * dz));
    }
    if (d.empty()) return 1e30f;
    std::nth_element(d.begin(), d.begin() + std::ptrdiff_t(d.size() / 2), d.end());
    return d[d.size() / 2];
}

}  // namespace

std::string find_route(const std::string& game, std::uint32_t size, int units, const std::vector<const Tick*>& samples) {
    std::vector<fs::path> found;
    std::vector<std::uint8_t> st_found;
    std::string best;
    float best_score = 0;
    // the disc folder or the disc image (b3asset/discfs.h)
    for (const auto& area : b3asset::disc::list_dir(fs::path(game) / "TRACKS")) {
        if (!area.dir) continue;
        for (const auto& route : b3asset::disc::list_dir(area.path)) {
            const fs::path st = route.path / "STATIC.DAT";
            if (b3asset::disc::file_size(st) != static_cast<std::int64_t>(size)) continue;
            std::vector<std::uint8_t> d;
            if (!b3asset::read_file(st.string(), d) || d.size() < 0x60) continue;
            std::int16_t n = 0;
            std::memcpy(&n, d.data() + 0x54, 2);
            if (n != units) continue;
            const float score = route_score(route.path, d, samples);
            if (best.empty() || score < best_score || (score == best_score && route.path.string() < best)) {
                best = route.path.string();
                best_score = score;
            }
        }
    }
    return best;
}

namespace {
// The disc's car files (PVEH/<class>/*.BGV and *.BTV) appended to `out`, as scan_cars has always read them.
void scan_disc_cars(const std::string& game, std::vector<CarFile>& out) {
    for (const auto& cls : b3asset::disc::list_dir(fs::path(game) / "PVEH")) {   // folder or image
        if (!cls.dir) continue;
        for (const auto& f : b3asset::disc::list_dir(cls.path)) {
            std::string e = f.path.extension().string();
            for (char& c : e) c = char(std::toupper(static_cast<unsigned char>(c)));
            if (e != ".BGV" && e != ".BTV") continue;
            CarFile cf{f.path.string(), {}, {}};
#if defined(__vita__)
            // the head only (the whole file on first use: car_bytes); a disc folder's file is read directly
            if (!b3asset::disc::is_image(game)) {
                if (b3asset::disc::file_size(cf.path) <= 0xE00) continue;
                if (std::FILE* fh = std::fopen(cf.path.c_str(), "rb")) {
                    cf.head.resize(0x1000);
                    cf.head.resize(std::fread(cf.head.data(), 1, cf.head.size(), fh));
                    std::fclose(fh);
                }
                if (cf.head.size() > 0x4C) out.push_back(std::move(cf));
                continue;
            }
#endif
            if (b3asset::read_file(cf.path, cf.bytes) && cf.bytes.size() > 0xE00) {
                cf.head.assign(cf.bytes.begin(), cf.bytes.begin() + std::min<std::size_t>(cf.bytes.size(), 0x1000));
                out.push_back(std::move(cf));
            }
        }
    }
}

#if defined(__vita__)
// B3VITA_CARSCAN_CACHE=1, default 0: the disc part of scan_cars from one cache file,
// ux0:data/burnout3/cache/carscan.bin
constexpr std::uint32_t kCarScanMagic = 0x53433342u;   // "B3CS"
constexpr std::uint32_t kCarScanVersion = 1;
bool carscan_cache_on() {
    static const bool on = [] { const char* e = std::getenv("B3VITA_CARSCAN_CACHE"); return e && *e == '1'; }();
    return on;
}
std::string carscan_cache_path() {
    return (routecache::dir().empty() ? std::string("ux0:data/burnout3/cache") : routecache::dir()) + "/carscan.bin";
}
std::uint64_t carscan_fnv(const std::uint8_t* p, std::size_t n) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}
bool carscan_ext(const char* name) {   // .BGV / .BTV, any case (scan_disc_cars' test)
    std::string e = fs::path(name).extension().string();
    for (char& c : e) c = char(std::toupper(static_cast<unsigned char>(c)));
    return e == ".BGV" || e == ".BTV";
}
// the key: the disc folder and the PVEH folders' listings; `cars`: the car files the listing names that the scan keeps
// (over 0xE00 bytes). false: a listing cannot be read
bool carscan_key(const std::string& game, std::string& key, std::size_t& cars) {
    key = "game " + game + "\n";
    cars = 0;
    const std::string top = (fs::path(game) / "PVEH").string();
    auto listing = [&key, &cars](const std::string& dir, std::vector<std::string>* dirs) {
        const SceUID d = sceIoDopen(dir.c_str());
        if (d < 0) return false;
        key += "dir " + dir + "\n";
        SceIoDirent e;
        std::memset(&e, 0, sizeof e);
        while (sceIoDread(d, &e) > 0) {
            if (std::strcmp(e.d_name, ".") != 0 && std::strcmp(e.d_name, "..") != 0) {
                const bool is_dir = SCE_S_ISDIR(e.d_stat.st_mode);
                const SceDateTime& m = e.d_stat.st_mtime;
                char b[128];
                std::snprintf(b, sizeof b, " %s %lld %04u%02u%02u%02u%02u%02u.%06u\n", is_dir ? "d" : "f",
                              static_cast<long long>(e.d_stat.st_size), unsigned(m.year), unsigned(m.month), unsigned(m.day),
                              unsigned(m.hour), unsigned(m.minute), unsigned(m.second), unsigned(m.microsecond));
                key += e.d_name;
                key += b;
                if (dirs && is_dir) dirs->push_back(e.d_name);
                if (!dirs && !is_dir && carscan_ext(e.d_name) && e.d_stat.st_size > 0xE00) ++cars;
            }
            std::memset(&e, 0, sizeof e);
        }
        sceIoDclose(d);
        return true;
    };
    std::vector<std::string> classes;
    if (!listing(top, &classes)) return false;
    for (const std::string& c : classes)
        if (!listing((fs::path(top) / c).string(), nullptr)) return false;
    return true;
}
bool carscan_load(const std::string& key, std::vector<CarFile>& out) {
    const SceUID fd = sceIoOpen(carscan_cache_path().c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    std::vector<std::uint8_t> b;
    const SceOff size = sceIoLseek(fd, 0, SCE_SEEK_END);
    if (size > 24 && size < (SceOff(16) << 20)) {
        sceIoLseek(fd, 0, SCE_SEEK_SET);
        b.resize(std::size_t(size));
        std::size_t got = 0;
        for (int n; got < b.size() && (n = sceIoRead(fd, b.data() + got, SceSize(b.size() - got))) > 0;) got += std::size_t(n);
        b.resize(got);
    }
    sceIoClose(fd);
    if (b.size() < 24) return false;
    const std::size_t end = b.size() - 8;
    std::uint64_t sum = 0;
    std::memcpy(&sum, b.data() + end, 8);
    if (carscan_fnv(b.data(), end) != sum) return false;
    std::size_t at = 0;
    auto u32 = [&](std::uint32_t& v) {
        if (at + 4 > end) return false;
        std::memcpy(&v, b.data() + at, 4);
        at += 4;
        return true;
    };
    std::uint32_t magic = 0, version = 0, klen = 0, count = 0;
    if (!u32(magic) || !u32(version) || magic != kCarScanMagic || version != kCarScanVersion || !u32(klen) || klen > end - at) return false;
    if (key.size() != klen || std::memcmp(key.data(), b.data() + at, klen) != 0) return false;
    at += klen;
    if (!u32(count) || count > 100000) return false;
    std::vector<CarFile> cars;
    cars.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t plen = 0, hlen = 0;
        if (!u32(plen) || plen > end - at) return false;
        CarFile cf;
        cf.path.assign(reinterpret_cast<const char*>(b.data() + at), plen);
        at += plen;
        if (!u32(hlen) || hlen > end - at || hlen <= 0x4C) return false;
        cf.head.assign(b.data() + at, b.data() + at + hlen);
        at += hlen;
        cars.push_back(std::move(cf));
    }
    if (at != end) return false;
    for (CarFile& c : cars) out.push_back(std::move(c));
    return true;
}
bool carscan_save(const std::string& key, const std::vector<CarFile>& cars) {
    std::vector<std::uint8_t> b;
    auto put = [&b](const void* p, std::size_t n) { b.insert(b.end(), static_cast<const std::uint8_t*>(p), static_cast<const std::uint8_t*>(p) + n); };
    auto u32 = [&put](std::uint32_t v) { put(&v, 4); };
    u32(kCarScanMagic);
    u32(kCarScanVersion);
    u32(std::uint32_t(key.size()));
    put(key.data(), key.size());
    u32(std::uint32_t(cars.size()));
    for (const CarFile& c : cars) {
        u32(std::uint32_t(c.path.size()));
        put(c.path.data(), c.path.size());
        u32(std::uint32_t(c.head.size()));
        put(c.head.data(), c.head.size());
    }
    const std::uint64_t sum = carscan_fnv(b.data(), b.size());
    put(&sum, 8);
    const std::string path = carscan_cache_path(), tmp = path + ".tmp";
    sceIoMkdir(fs::path(path).parent_path().string().c_str(), 0777);
    const SceUID fd = sceIoOpen(tmp.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return false;
    std::size_t done = 0;
    for (int n; done < b.size() && (n = sceIoWrite(fd, b.data() + done, SceSize(b.size() - done))) > 0;) done += std::size_t(n);
    sceIoClose(fd);
    if (done != b.size()) {
        sceIoRemove(tmp.c_str());
        return false;
    }
    sceIoRemove(path.c_str());   // (a rename does not replace a file)
    return sceIoRename(tmp.c_str(), path.c_str()) >= 0;
}
// true: `out` has the disc's cars, from the cache or from the scan (the cache then written); the line says which
bool scan_disc_cars_cached(const std::string& game, std::vector<CarFile>& out) {
    if (!carscan_cache_on() || b3asset::disc::has_overlay() || b3asset::disc::is_image(game)) return false;
    const auto t0 = std::chrono::steady_clock::now();
    auto ms = [&t0] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); };
    std::string key;
    std::size_t listed = 0;
    if (!carscan_key(game, key, listed)) {
        std::printf("[b3live] BOOT-CARSCAN (B3VITA_CARSCAN_CACHE 1): the PVEH listing not read: the scan as before, no cache\n");
        return false;
    }
    const double key_ms = ms();
    const std::size_t n0 = out.size();
    if (carscan_load(key, out)) {
        std::printf("[b3live] BOOT-CARSCAN (B3VITA_CARSCAN_CACHE 1): %zu car files from the cache in %.0f ms (the listing %.0f ms)\n",
                    out.size() - n0, ms(), key_ms);
        return true;
    }
    std::vector<CarFile> cars;
    scan_disc_cars(game, cars);
    const double scan_ms = ms() - key_ms;
    const bool whole = cars.size() == listed;   // every car file the listing names was read
    const bool saved = whole && carscan_save(key, cars);
    std::printf("[b3live] BOOT-CARSCAN (B3VITA_CARSCAN_CACHE 1): %zu car files scanned in %.0f ms (no cache, or another key; the listing "
                "%.0f ms, %zu named); the cache %s (%.0f ms in all)\n", cars.size(), scan_ms, key_ms, listed,
                saved ? "written" : whole ? "NOT written (a write failed)" : "NOT written (not every car file read)", ms());
    for (CarFile& c : cars) out.push_back(std::move(c));
    return true;
}
#endif
}  // namespace

// Car files whose header bytes 0x00..0x4C (version, size, counts, floats: nothing FixUp relocates) equal the captured
// vehicle data's.
std::vector<CarFile> scan_cars(const std::string& game) {
    std::vector<CarFile> out;
#if defined(__vita__)
    if (!scan_disc_cars_cached(game, out))   // B3VITA_CARSCAN_CACHE=1
#endif
        scan_disc_cars(game, out);
    // tools/native/extra_cars.h: the player's car mods and the imported prototype cars raced as extra cars, from their
    // folders, as the game's side reads them (extra_series.h extra_scan_all)
    for (const b3native::ExtraCar& c : extra_cars_now().cars) {   // (header-only until drawn: CarFile::full)
        CarFile cf;
        cf.path = c.model;
        cf.partial = true;
        std::ifstream f(b3io::u8path(cf.path), std::ios::binary);
        cf.bytes.resize(0x100);
        if (f.read(reinterpret_cast<char*>(cf.bytes.data()), 0x100)) {
            cf.head = cf.bytes;
            out.push_back(std::move(cf));
        }
    }
    return out;
}
// an extra car's file is header-only (`partial`) until drawn; the Vita's disc cars are head-only until first use (bytes
// empty). full() / car_bytes() read the whole file then.
std::atomic<std::uint32_t>& car_file_epoch() {
    static std::atomic<std::uint32_t> e{0};
    return e;
}
std::vector<std::uint8_t>& CarFile::full() const {
    loadarena::Scope heap(loadarena::kHeap);   // the car files stay across routes: the heap's, not an arena's
    used = car_file_epoch().load(std::memory_order_relaxed);   // REL-2 MEM-EVICT (an evicted file's bytes: read again below)
    if (partial) {
        partial = false;
        std::vector<std::uint8_t> b;
        if (b3asset::read_file(path, b) && b.size() > 0xE00) bytes = std::move(b);
        else {   // (Fable's review: empty, so every user skips it -- never the header taken for the whole file)
            bytes.clear();
            std::fprintf(stderr, "car files: %s cannot be read now: not drawn\n", path.c_str());
        }
    } else if (bytes.empty()) {
        b3asset::read_file(path, bytes);   // the Vita: on first use
        dropped = false;
    }
    return bytes;
}
const std::vector<std::uint8_t>& car_bytes(const CarFile& cf) { return cf.full(); }
// a model's CPU bytes, geometry and texture pixels apart
static void model_bytes(const b3asset::Model& m, std::size_t& geom, std::size_t& tex) {
    geom += m.vertices.capacity() * sizeof(b3asset::Vertex) + m.indices.capacity() * 4 + m.draws.capacity() * sizeof(b3asset::DrawRange) +
            m.transforms.capacity() * 64 + m.transform_tints.capacity() * 16;
    for (const auto& t : m.textures)
        for (const auto& l : t.levels) tex += l.rgba.capacity();
}
// B3_MODEL_CPU=1 keeps the models' CPU copies after their upload.
static bool keep_model_cpu() {
    static const bool keep = [] { const char* e = std::getenv("B3_MODEL_CPU"); return e && *e == '1'; }();
    return keep;
}
static void release_model_cpu(b3asset::Model& m) {
    if (keep_model_cpu()) return;
    std::vector<b3asset::Vertex>().swap(m.vertices);
    std::vector<std::uint32_t>().swap(m.indices);
    for (auto& t : m.textures)
        for (auto& l : t.levels) std::vector<std::uint8_t>().swap(l.rgba);
}
View::Mem View::mem() const {
    Mem m;
    for (const b3view::Scene* s : {&hi, &lo, &sky}) model_bytes(s->model, m.route_geom, m.route_tex);
    for (const CarFile& c : cars)
        if (!c.bytes.empty()) { ++m.car_files; m.car_file_bytes += c.bytes.capacity(); }
    for (const auto& [k, cm] : car_models)
        if (cm) { ++m.car_models; model_bytes(cm->scene.model, m.car_model_bytes, m.car_model_bytes); }
    return m;
}

// the two extra cars folders (B3_CUSTOM_CARS / B3_BETA_CARS, else <user data>/cars/custom and cars/beta)
b3native::ExtraScan extra_cars_now() {
    fs::path custom, beta;
    const fs::path u = b3io::user_dir();
    if (const char* e = std::getenv("B3_CUSTOM_CARS"); e && *e) custom = b3io::u8path(e);
    else if (!u.empty()) custom = u / "cars" / "custom";
    if (const char* e = std::getenv("B3_BETA_CARS"); e && *e) beta = b3io::u8path(e);
    else if (!u.empty()) beta = u / "cars" / "beta";
    return b3native::extra_scan_all(custom, beta);
}
int match_car(const std::vector<CarFile>& cars, const ModelHead& head, int* candidates) {
    // carmatch.h, the first 0x1000 bytes: the files whose bytes 0x00..0x4C are the header's, then of those the ones
    // whose later words are too (relocated by one load offset); none of those: the first of the former
    int found = -1, n = 0, first = -1;
    for (std::size_t i = 0; i < cars.size(); ++i) {
        const std::vector<std::uint8_t>& hb = cars[i].head;
        if (hb.size() < 0x4C || std::memcmp(hb.data(), head.data(), 0x4C) != 0) continue;
        if (first < 0) first = int(i);
        if (!head_tail_fits(hb.data(), hb.size(), head.data(), head.size())) continue;
        if (found < 0) found = int(i);
        ++n;
    }
    if (found < 0 && first >= 0) {   // (a header no file's relocated words fit: the old rule, said once per header)
        found = first;
        n = 1;
        std::fprintf(stderr, "car files: a vehicle header whose relocated words fit none of the files sharing its first 0x4C bytes: "
                             "drawn as %s (the first of them)\n", cars[std::size_t(first)].path.c_str());
    }
    if (candidates) *candidates = n;
    return found;
}

// ---- interpolation --------------------------------------------------------------------------------------------------

namespace {

struct Quat { float x, y, z, w; };
Quat to_quat(const float r[3][3]) {   // rows of a rotation (row-vector convention)
    const float tr = r[0][0] + r[1][1] + r[2][2];
    Quat q;
    if (tr > 0) { const float s = std::sqrt(tr + 1.0f) * 2; q = {(r[1][2] - r[2][1]) / s, (r[2][0] - r[0][2]) / s, (r[0][1] - r[1][0]) / s, 0.25f * s}; }
    else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) { const float s = std::sqrt(1 + r[0][0] - r[1][1] - r[2][2]) * 2; q = {0.25f * s, (r[1][0] + r[0][1]) / s, (r[2][0] + r[0][2]) / s, (r[1][2] - r[2][1]) / s}; }
    else if (r[1][1] > r[2][2]) { const float s = std::sqrt(1 + r[1][1] - r[0][0] - r[2][2]) * 2; q = {(r[1][0] + r[0][1]) / s, 0.25f * s, (r[2][1] + r[1][2]) / s, (r[2][0] - r[0][2]) / s}; }
    else { const float s = std::sqrt(1 + r[2][2] - r[0][0] - r[1][1]) * 2; q = {(r[2][0] + r[0][2]) / s, (r[2][1] + r[1][2]) / s, 0.25f * s, (r[0][1] - r[1][0]) / s}; }
    return q;
}
void from_quat(Quat q, float r[3][3]) {
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n > 0) { q.x /= n; q.y /= n; q.z /= n; q.w /= n; }
    r[0][0] = 1 - 2 * (q.y * q.y + q.z * q.z); r[0][1] = 2 * (q.x * q.y + q.z * q.w);     r[0][2] = 2 * (q.x * q.z - q.y * q.w);
    r[1][0] = 2 * (q.x * q.y - q.z * q.w);     r[1][1] = 1 - 2 * (q.x * q.x + q.z * q.z); r[1][2] = 2 * (q.y * q.z + q.x * q.w);
    r[2][0] = 2 * (q.x * q.z + q.y * q.w);     r[2][1] = 2 * (q.y * q.z - q.x * q.w);     r[2][2] = 1 - 2 * (q.x * q.x + q.y * q.y);
}
}  // namespace

// Rotation by slerp, row lengths (scale) and translation linearly.
Mat34 lerp(const Mat34& a, const Mat34& b, float t) {
    if (t <= 0) return a;
    if (t == 1) return b;
    t = std::min(t, 3.0f);
    float ra[3][3], rb[3][3], la[3], lb[3];
    for (int i = 0; i < 3; ++i) {
        la[i] = std::sqrt(a.r[i][0] * a.r[i][0] + a.r[i][1] * a.r[i][1] + a.r[i][2] * a.r[i][2]);
        lb[i] = std::sqrt(b.r[i][0] * b.r[i][0] + b.r[i][1] * b.r[i][1] + b.r[i][2] * b.r[i][2]);
        for (int j = 0; j < 3; ++j) { ra[i][j] = la[i] > 0 ? a.r[i][j] / la[i] : 0; rb[i][j] = lb[i] > 0 ? b.r[i][j] / lb[i] : 0; }
    }
    Quat qa = to_quat(ra), qb = to_quat(rb);
    float d = qa.x * qb.x + qa.y * qb.y + qa.z * qb.z + qa.w * qb.w;
    if (d < 0) { qb = {-qb.x, -qb.y, -qb.z, -qb.w}; d = -d; }
    Quat q;
    if (d > 0.9995f) {
        q = {qa.x + (qb.x - qa.x) * t, qa.y + (qb.y - qa.y) * t, qa.z + (qb.z - qa.z) * t, qa.w + (qb.w - qa.w) * t};
    } else {
        const float th = std::acos(d), s = std::sin(th), wa = std::sin((1 - t) * th) / s, wb = std::sin(t * th) / s;
        q = {qa.x * wa + qb.x * wb, qa.y * wa + qb.y * wb, qa.z * wa + qb.z * wb, qa.w * wa + qb.w * wb};
    }
    Mat34 o;
    float r[3][3];
    from_quat(q, r);
    for (int i = 0; i < 3; ++i) {
        const float l = la[i] + (lb[i] - la[i]) * t;
        for (int j = 0; j < 3; ++j) o.r[i][j] = r[i][j] * l;
    }
    for (int j = 0; j < 3; ++j) o.r[3][j] = a.r[3][j] + (b.r[3][j] - a.r[3][j]) * t;
    return o;
}

Vehicle lerp(const Vehicle& a, const Vehicle& b, float t) {
    Vehicle o = a;
    lerp_into(o, a, b, t);
    return o;
}

// lerp_into's statements for what a motion-only frame reads (main, body, the wheel angles and speed, the shadow's
// normal and distance), the same expressions: those fields equal lerp_into's
void lerp_motion_into(Vehicle& o, const Vehicle& a, const Vehicle& b, float t) {
    o.main = lerp(a.main, b.main, t);
    o.body = lerp(a.body, b.body, t);
    o.spin = a.spin + std::remainder(b.spin - a.spin, 6.2831853f) * t;
    o.steer = a.steer + (b.steer - a.steer) * t;
    o.speed = a.speed + (b.speed - a.speed) * t;
    for (int k = 0; k < 3; ++k) o.shadow.normal[k] = a.shadow.normal[k] + (b.shadow.normal[k] - a.shadow.normal[k]) * t;
    o.shadow.dist = a.shadow.dist + (b.shadow.dist - a.shadow.dist) * t;
}

// lerp's statements on `o`, a copy of `a` made by the caller (frame_at: in its list, no second copy); they read only a
// and b, so o is the same as lerp's whatever o is (a distinct object)
void lerp_into(Vehicle& o, const Vehicle& a, const Vehicle& b, float t) {
    o.main = lerp(a.main, b.main, t);
    o.body = lerp(a.body, b.body, t);
    for (int w = 0; w < a.nwheel && w < b.nwheel; ++w) o.wheel[w] = lerp(a.wheel[w], b.wheel[w], t);
    for (int k = 0; k < a.nbit && k < b.nbit; ++k) o.bit[k] = lerp(a.bit[k], b.bit[k], t);
    // released pieces (world matrices) as the wheels, when both ticks hold the same pieces; on board they are in the
    // vehicle's space and follow the interpolated main matrix
    if (a.pay_released && b.pay_released && a.npay == b.npay && std::equal(a.pay_list, a.pay_list + a.npay, b.pay_list))
        for (int k = 0; k < a.npay; ++k) o.pay[k] = lerp(a.pay[k], b.pay[k], t);
    // traffic wheel angles: the shorter way round (spin is an angle the game advances by speed / radius per tick)
    auto angle = [t](float x, float y) {
        float d = std::remainder(y - x, 6.2831853f);
        return x + d * t;
    };
    o.spin = angle(a.spin, b.spin);
    o.steer = a.steer + (b.steer - a.steer) * t;
    o.speed = a.speed + (b.speed - a.speed) * t;
    // zone matrices: element-wise (they are deformations, not rotations); not extrapolated past the newest tick (a
    // crash's crumple would overshoot and spring back)
    auto mix = [t](const Mat34& x, const Mat34& y) {
        Mat34 m;
        const float tz = std::min(t, 1.0f);
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 3; ++j) m.r[i][j] = x.r[i][j] + (y.r[i][j] - x.r[i][j]) * tz;
        return m;
    };
    if (a.zones_valid && b.zones_valid) {
        for (int z = 0; z < 8; ++z) o.zone[z] = mix(a.zone[z], b.zone[z]);
        for (int k = 0; k < a.nbit && k < b.nbit; ++k)
            for (int z = 0; z < 2; ++z) o.bit_zone[k][z] = mix(a.bit_zone[k][z], b.bit_zone[k][z]);
    }
    // shadow inputs: the frame with the car, the ground normal and distance linearly
    o.shadow.ess = lerp(a.shadow.ess, b.shadow.ess, t);
    for (int k = 0; k < 3; ++k) o.shadow.normal[k] = a.shadow.normal[k] + (b.shadow.normal[k] - a.shadow.normal[k]) * t;
    o.shadow.dist = a.shadow.dist + (b.shadow.dist - a.shadow.dist) * t;
}

namespace {

// The tick where the camera value of tick i first appeared: i itself if it changed against i - 1.

// The camera `get` picks of tick i at frac: between the tick where its current value appeared (k0) and the next change
// (k1); 2-tick frames move it every second tick. A value held longer than `reach` ticks either way is shown as is.
template <class Get>
Camera interp_camera(const Timeline& tl, std::size_t i, double frac, std::size_t reach, Get get, bool live = false) {
    const std::size_t first = tl.first(), last = tl.last();
    const auto changed = [&](std::size_t k) {
        if (k <= first) return true;
        const Camera& c = get(tl.at(k));
        const Camera& p = get(tl.at(k - 1));
        return std::memcmp(&c.m, &p.m, sizeof c.m) != 0 || c.half_h != p.half_h;
    };
    Camera out = get(tl.at(i));
    std::size_t k0 = i;
    while (k0 > first && i - k0 < reach && !changed(k0)) --k0;
    std::size_t k1 = i + 1;
    while (k1 <= last && k1 - i <= reach && !changed(k1)) ++k1;
    // live, the next key may not have arrived yet (2-tick frames change the camera every second tick, and the
    // low-latency display runs at the newest tick)
    const std::size_t cadence = std::size_t(std::clamp(tl.at(last).ticks_per_frame, 1, 4));
    if (live && changed(k0) && k1 > last && k0 > first && last - k0 < cadence) {
        std::size_t kp = k0 - 1;
        while (kp > first && k0 - kp < reach && !changed(kp)) --kp;
        if (changed(kp) && k0 - kp <= 2) {
            const Camera& c0 = get(tl.at(kp));
            const Camera& c1 = get(tl.at(k0));
            const double span = double(k0 - kp);
            const float u = float(1.0 + std::min((double(i - k0) + frac) / span, 1.0));
            float d2 = 0, dot = 0;
            for (int j = 0; j < 3; ++j) { d2 += (c1.m.r[3][j] - c0.m.r[3][j]) * (c1.m.r[3][j] - c0.m.r[3][j]); dot += c0.m.r[2][j] * c1.m.r[2][j]; }
            if (d2 < 25.0f * 25.0f && dot > 0.5f && u > 1.0f) {
                out = c1;
                out.m = lerp(c0.m, c1.m, u);
                out.half_w = c0.half_w + (c1.half_w - c0.half_w) * u;
                out.half_h = c0.half_h + (c1.half_h - c0.half_h) * u;
            }
            return out;
        }
    }
    if (changed(k0) && k1 <= last && k1 - i <= reach) {
        // (i - k0) + frac is the original's x - k0 (x = i + frac exactly), so u rounds the same
        const float u = float((double(i - k0) + frac) / double(k1 - k0));
        const Camera& c0 = get(tl.at(k0));
        const Camera& c1 = get(tl.at(k1));
        // a cut (another shot: > 25 m or > 60 degrees between the keys) is not interpolated
        float d2 = 0, dot = 0;
        for (int j = 0; j < 3; ++j) { d2 += (c1.m.r[3][j] - c0.m.r[3][j]) * (c1.m.r[3][j] - c0.m.r[3][j]); dot += c0.m.r[2][j] * c1.m.r[2][j]; }
        out = c0;
        if (d2 < 25.0f * 25.0f && dot > 0.5f) {
            out.m = lerp(c0.m, c1.m, std::clamp(u, 0.0f, 2.0f));   // u > 1 only past the newest tick (frac > 1)
            out.half_w = c0.half_w + (c1.half_w - c0.half_w) * u;   // zooms (the crash camera's fov changes)
            out.half_h = c0.half_h + (c1.half_h - c0.half_h) * u;
        }
    } else if (live && !changed(k0) && k1 <= last && changed(k1) && k1 - i <= cadence) {
        // the held pose blends into it over the one frame interval before it, as between any two keys (cuts excepted)
        const Camera& c0 = get(tl.at(k1 - cadence < first ? first : k1 - cadence));
        const Camera& c1 = get(tl.at(k1));
        const float u = float(std::clamp((double(i) + frac - double(k1 - cadence)) / double(cadence), 0.0, 1.0));
        float d2 = 0, dot = 0;
        for (int j = 0; j < 3; ++j) { d2 += (c1.m.r[3][j] - c0.m.r[3][j]) * (c1.m.r[3][j] - c0.m.r[3][j]); dot += c0.m.r[2][j] * c1.m.r[2][j]; }
        if (d2 < 25.0f * 25.0f && dot > 0.5f) {
            out = c0;
            out.m = lerp(c0.m, c1.m, u);
            out.half_w = c0.half_w + (c1.half_w - c0.half_w) * u;
            out.half_h = c0.half_h + (c1.half_h - c0.half_h) * u;
        }
    }
    return out;
}

}  // namespace

// vehicle v's brake level at tick i + alpha, from its brake bit in ticks i - 4 .. i + 1 (a tick without it: its bit at
// i)
static float brake_level_at(const Timeline& tl, std::size_t i, const Vehicle& v, float alpha) {
    const bool own = (v.lit & kLightBrake) != 0;
    bool bits[kBrakeTicks + 1];
    for (int k = 0; k <= kBrakeTicks; ++k) {
        const long j = long(i) - (kBrakeTicks - 1) + k;
        bits[k] = own;
        if (j < long(tl.first()) || j > long(tl.last()) || std::size_t(j) == i) continue;
        for (const Vehicle& u : tl.at(std::size_t(j)).vehicles)
            if (u.id == v.id && u.data == v.data) { bits[k] = (u.lit & kLightBrake) != 0; break; }
    }
    return brake_level(bits, alpha);
}

void View::frame_lights(const Timeline& tl, std::size_t i, double frac, Frame& f) const {
    if (!(night_on(f) || rain_on(f)) || tail_level() < 0.0f) return;   // a dry day: the game's lights, nothing to do
    i = std::clamp(i, tl.first(), tl.last());
    const float alpha = float(std::clamp(frac, 0.0, 1.0));
    for (Vehicle& v : f.vehicles) v.brake = brake_level_at(tl, i, v, alpha);
}

// frame_at's body (DT-CUT2 #4: Into = frame_at_into's, `f` reset by it with its vectors' storage kept and its vehicles
// left in place to be assigned over; frame_at: a fresh Frame)
template <bool Into>
static void frame_fill(const Timeline& tl, std::size_t i, double frac, bool interpolate, std::size_t reach, bool live, bool motion_only, Frame& f) {
    // b3live/longframe.h kLpFa*; B3NATIVE_FRAMEAT_BINS, off: no clock read: the parts below timed / counted
    const int fab = b3live::frameat_bins();
    auto fa_t = [fab]() -> std::uint64_t { return fab ? b3perf::now_ns() : 0; };
    auto fa_add = [fab](int k, std::uint64_t t0) { if (fab) b3live::loop_phase_add(k, b3perf::now_ns() - t0); };
    const std::size_t first = tl.first(), last = tl.last();
    i = std::clamp(i, first, last);
    f.tick = i;
    f.alpha = interpolate && i < last ? float(frac) : 0.0f;
    const auto& a = tl.at(i);
    const auto& b = tl.at(std::min(i + 1, last));
    std::memcpy(f.slot_unit, a.slot_unit, sizeof f.slot_unit);
    std::memcpy(f.slot_kind, a.slot_kind, sizeof f.slot_kind);
    std::memcpy(f.vis, a.vis, sizeof f.vis);
    std::memcpy(f.backdrops, a.backdrops, sizeof f.backdrops);
    std::memcpy(f.env_unit, a.env_unit, sizeof f.env_unit);   // reflect-tunnel
    f.env_car = a.env_car;
    f.env_track = a.env_track;
    f.props_off = a.props_off;
    f.current_unit = a.current_unit;
    f.water_on = a.water_on;
    f.hidden = a.hidden;
    f.crash = a.crash;
    f.fx.valid = a.effects_valid;
    f.fx.shadows_on = a.shadows_on;
    f.fx.effects_on = a.effects_on;
    f.fx.shadow_k = a.shadow_k;
    f.fx.now = a.now + (b.now - a.now) * f.alpha;   // the fades at the displayed time
    f.fx.trails = a.trails;
    f.hud = a.hud;
    f.carousel = a.carousel;
    f.fe_car = a.fe_car;
    f.fe_viewer = a.fe_viewer;
    f.race_time = a.race_time.race;   // todrace
    f.mirror = (a.race_time.game_options & 1u) != 0;   // gameopts (MIRROR MODE)
    f.fe_player = a.fe_player;   // padpaint
    f.route_size = a.route_size;   // fe2: the front end's showroom
    f.route_units = a.route_units;
    f.sun = a.sun;
    f.blur = a.blur;
    f.post = a.post;
    f.sun_now = a.now;
    if (a.lap.valid) {   // the lap's time at the displayed instant (a tick whose lap differs from the one before starts
                         // that lap: time 0; the game's timer there still holds the finished lap's)
        const std::size_t j = std::min(i + 1, last);
        auto lap_t = [&](std::size_t k) { return k > first && tl.at(k - 1).lap.index != tl.at(k).lap.index ? 0.0f : tl.at(k).lap.time; };
        const float ta = lap_t(i), tb = lap_t(j);
        f.time_attack = a.lap.time_attack;
        f.lap_index = a.lap.index;
        f.lap_time = b.lap.valid && b.lap.index == a.lap.index && tb >= ta ? ta + (tb - ta) * f.alpha : ta;
    }
    std::memcpy(f.fx.trail_vu, a.trail_vu, sizeof f.fx.trail_vu);
    std::memcpy(f.fx.trail_cam, a.trail_cam, sizeof f.fx.trail_cam);
    std::memcpy(f.fx.trail_alpha, a.trail_alpha, sizeof f.fx.trail_alpha);
    std::memcpy(f.fx.trail_name, a.trail_name, sizeof f.fx.trail_name);
    f.anim_valid = a.anim_valid;
    f.anim = a.anim;
    {   // the clock the captured state was made with: the poll comes before CB3World::Update in the tick, so tick i
        // holds Update(now of tick i - 1)
        const auto& p = tl.at(i > first ? i - 1 : i);
        f.anim_now = p.now + (a.now - p.now) * f.alpha;
        // the step behind tick i in whole 60ths (1..4; a clock reset or a first tick: 1/60). tools/native/catchup.h: a
        // catch-up frame's record stands for 2-4 steps of 1/30 s, so up to 8/60
        const float d = a.now - p.now;
        if (d > 0.025f && d < 0.145f) f.fx.tick_dt = float(int(d * 60.0f + 0.5f)) / 60.0f;
    }
    std::uint64_t fa0 = fa_t();   // props + anim (the scrolls here, the props below)
    if (f.alpha > 0 && a.anim_valid && b.anim_valid && b.anim.size() == a.anim.size())
        for (std::size_t k = 0; k < f.anim.size(); ++k) {
            // a continuous scroll (period 0: t = now x speed every tick) blended to the displayed time; not across a
            // clock reset (a race restart) or a frame change
            AnimMaterial& p = f.anim[k];
            const AnimMaterial& q = b.anim[k];
            if (p.material == q.material && p.period == 0.0f && q.period == 0.0f && std::fabs(q.t - p.t) < 1.0f)
                p.t += (q.t - p.t) * f.alpha;
        }
    fa_add(b3live::kLpFaProps, fa0);
    f.fx.coronas = a.coronas;
    f.fx.contact = a.contact;   // scrapes, sparks, popcorn (the tick's state, drawn as the tick's render drew them)
    f.fx.ticks_ahead = int(std::min<std::size_t>(last - i, 1000));   // WP-C step 7 (effects.h p60_shown_only)
    if (i < last) {   // the next tick's particle inputs, its builds started ahead in the 60 mode
        const ContactFx& nc = b.contact;
        ParticleTickIn& n = f.fx.particle_next;
        n.valid = b.effects_valid && b.effects_on && nc.particles_valid && nc.particle_prog && nc.particle_cam;
        if (n.valid) {
            n.skip = nc.particle_skip;
            n.crash = nc.scrapes_valid && nc.scrape_gate;
            const float d = b.now - a.now;   // its tick_dt as frame_at gives it to tick i + 1's frames
            if (d > 0.025f && d < 0.145f) n.tick_dt = float(int(d * 60.0f + 0.5f)) / 60.0f;   // (up to 8/60)
            n.prog = nc.particle_prog;
            n.cam = nc.particle_cam;
            for (int k = 0; k < 24; ++k) n.arrays[k] = nc.particles[k];
        }
    }
    f.fx.spark_cam914[0] = a.trail_cam[5][0];   // camera record 0 +0x170, +0x174, +0x178, +0x168
    f.fx.spark_cam914[1] = a.trail_cam[5][1];
    f.fx.spark_cam914[2] = a.trail_cam[5][2];
    f.fx.spark_cam914[3] = a.trail_cam[4][2];
    f.fx.tick_vblank = a.vblank;   // effects.h sparks_due: the delay line
    if (i < last) {                // the next tick's spark inputs, its build started ahead
        const ContactFx& nc = b.contact;
        SparkTickIn& n = f.fx.spark_next;
        n.valid = b.effects_valid && b.effects_on && nc.sparks_valid;
        if (n.valid) {
            std::memcpy(n.statics, nc.spark_statics, sizeof n.statics);
            std::memcpy(n.d1e31a20, nc.spark_d1e31a20, sizeof n.d1e31a20);
            n.cam_index = nc.cam_index;
            n.history_valid = nc.history_valid;
            n.history = nc.history;
            for (int k = 0; k < 6; ++k) n.sparks[k] = nc.sparks[k];
            n.cam914[0] = b.trail_cam[5][0];
            n.cam914[1] = b.trail_cam[5][1];
            n.cam914[2] = b.trail_cam[5][2];
            n.cam914[3] = b.trail_cam[4][2];
        }
    }
    // camera: between the tick where its current value appeared (k0) and the next change (k1); 2-tick frames move it
    // every second tick. A value held longer than `reach` ticks either way is shown as is.
    f.cam = a.cam;
    f.tick_cam = a.cam;   // the tick's own game camera (the popcorn program's set-up)
    fa0 = fa_t();   // the cameras
    if (interpolate) f.cam = interp_camera(tl, i, frac, reach, [](const Tick& t) -> const Camera& { return t.cam; }, live);
    // player 2's view of a split-screen tick, interpolated the same way
    f.split = a.split && a.view2.valid;
    if (f.split) {
        f.cam2 = a.view2.cam;
        f.tick_cam2 = a.view2.cam;
        f.view2 = a.view2;
        if (interpolate) f.cam2 = interp_camera(tl, i, frac, reach, [](const Tick& t) -> const Camera& { return t.view2.cam; }, live);
    }
    fa_add(b3live::kLpFaCams, fa0);
    fa0 = fa_t();
    const std::vector<float>& since = traffic_since_tick(tl, i);   // traffic-popin
    fa_add(b3live::kLpFaSince, fa0);
    // capacity only (traffic_vanishing may still add). B3NATIVE_VANISH_RESERVE: the vanishing cars' room too (the same
    // walk, memoised; no copy moved when they are added)
    f.vehicles.reserve(a.vehicles.size() + (traffic_vanish_reserve() ? traffic_vanishing_count(tl, i) : 0));
    fa0 = fa_t();   // the copy + lerp loop (=2: each car's copy and lerp apart)
    std::uint64_t fa_matched = 0, fa_zones = 0;
    [[maybe_unused]] std::size_t fa_vk = 0;   // DT-CUT2 #4 (Into): the list entry the next car is assigned over
    if constexpr (Into)   // (the last list's cars past this tick's count: let go; the rest assigned over below)
        if (f.vehicles.size() > a.vehicles.size()) f.vehicles.erase(f.vehicles.begin() + std::ptrdiff_t(a.vehicles.size()), f.vehicles.end());
    for (const auto& v : a.vehicles) {
        const Vehicle* w = nullptr;
        if (f.alpha > 0)
            for (const auto& u : b.vehicles) if (u.id == v.id && u.data == v.data) { w = &u; break; }
        // copied into the list once and interpolated there (lerp_into: lerp's own statements), where push_back(w ?
        // lerp(v, *w, alpha) : v) made the Vehicle and then moved it in (a second ~KB copy)
        const std::uint64_t c0 = fab == 2 ? b3perf::now_ns() : 0;
        if constexpr (Into) {   // DT-CUT2 #4: copy-assigned over the entry there
            if (fa_vk < f.vehicles.size()) f.vehicles[fa_vk] = v;
            else f.vehicles.push_back(v);
            Vehicle& o = f.vehicles[fa_vk++];
            const std::uint64_t c1 = fab == 2 ? b3perf::now_ns() : 0;
            if (w && motion_only) lerp_motion_into(o, v, *w, f.alpha);
            else if (w) lerp_into(o, v, *w, f.alpha);
            if (fab == 2) {
                b3live::loop_phase_add(b3live::kLpFaCopy, c1 - c0);
                b3live::loop_phase_add(b3live::kLpFaLerp, b3perf::now_ns() - c1);
            }
            if (fa_vk <= since.size()) o.since = since[fa_vk - 1];
        } else {
        f.vehicles.push_back(v);
        const std::uint64_t c1 = fab == 2 ? b3perf::now_ns() : 0;
        if (w && motion_only) lerp_motion_into(f.vehicles.back(), v, *w, f.alpha);
        else if (w) lerp_into(f.vehicles.back(), v, *w, f.alpha);
        if (fab == 2) {
            b3live::loop_phase_add(b3live::kLpFaCopy, c1 - c0);
            b3live::loop_phase_add(b3live::kLpFaLerp, b3perf::now_ns() - c1);
        }
        }
        if (fab) {
            fa_matched += w != nullptr;
            fa_zones += v.zones_valid;
        }
        if constexpr (!Into)
            if (f.vehicles.size() <= since.size()) f.vehicles.back().since = since[f.vehicles.size() - 1];
    }
    if (fab) {
        fa_add(b3live::kLpFaVeh, fa0);
        b3live::loop_phase_add(b3live::kLpFaVehN, f.vehicles.size());
        b3live::loop_phase_add(b3live::kLpFaMatchN, fa_matched);
        b3live::loop_phase_add(b3live::kLpFaZonesN, fa_zones);
    }
    if (f.split) {   // player 2's view fades its traffic against its own radius
        const std::vector<float>& since2 = traffic_since_tick(tl, i, 1);
        for (std::size_t k = 0; k < f.vehicles.size() && k < since2.size(); ++k) f.vehicles[k].since2 = since2[k];
    }
    fa0 = fa_t();
    const std::size_t fa_n0 = f.vehicles.size();
    traffic_vanishing(tl, i, f.fx.now, f.vehicles);   // traffic-popin: removed traffic fading out
    if (fab) {
        fa_add(b3live::kLpFaVanish, fa0);
        b3live::loop_phase_add(b3live::kLpFaVanishN, f.vehicles.size() - fa_n0);
    }
    fa0 = fa_t();   // the props (with the scrolls above)
    f.props.reserve(a.props.size());   // capacity only
    for (const auto& p : a.props) {   // dynamic props: matched by placement
        f.props.push_back(p);   // filled in place (the same fields as the local copy pushed before)
        if (f.alpha > 0 && !motion_only)   // (a motion-only frame draws no props)
            for (const auto& u : b.props) if (u.placement == p.placement) { f.props.back().m = lerp(p.m, u.m, f.alpha); break; }
    }
    fa_add(b3live::kLpFaProps, fa0);
}

Frame frame_at(const Timeline& tl, std::size_t i, double frac, bool interpolate, std::size_t reach, bool live, bool motion_only) {
    Frame f;
    frame_fill<false>(tl, i, frac, interpolate, reach, live, motion_only, f);
    return f;
}

// DT-CUT2 #4 (view.h frame_at_into): `out` as Frame{} with its vectors' storage kept (cleared; the vehicles left as
// they are: frame_fill<true> assigns over them, erases the surplus, pushes the rest)
void frame_at_into(const Timeline& tl, std::size_t i, double frac, bool interpolate, std::size_t reach, bool live, bool motion_only, Frame& out) {
    std::vector<Vehicle> veh;
    std::vector<Prop> props;
    std::vector<std::uint16_t> hidden;
    std::vector<AnimMaterial> anim;
    std::vector<std::shared_ptr<const TrailEmitter>> trails;
    std::vector<CoronaInputs::TrafficLight> tlights;
    std::vector<std::uint32_t> assigned;
    veh.swap(out.vehicles);
    props.swap(out.props);
    hidden.swap(out.hidden);
    anim.swap(out.anim);
    trails.swap(out.fx.trails);
    tlights.swap(out.fx.coronas.tlights);
    assigned.swap(out.fx.coronas.assigned);
    out = Frame{};
    props.clear();
    hidden.clear();
    anim.clear();
    trails.clear();
    tlights.clear();
    assigned.clear();
    out.vehicles.swap(veh);
    out.props.swap(props);
    out.hidden.swap(hidden);
    out.anim.swap(anim);
    out.fx.trails.swap(trails);
    out.fx.coronas.tlights.swap(tlights);
    out.fx.coronas.assigned.swap(assigned);
    frame_fill<true>(tl, i, frac, interpolate, reach, live, motion_only, out);
}

namespace {
// DT-CUT2 #1: the fields lerp_into(o, a, *b) will not write but an earlier lerp_into of o (a's copy; with another tick
// i + 1, or none) may have written, set to a's again (b null: every field lerp_into writes).
void vehicle_unlerp(Vehicle& o, const Vehicle& a, const Vehicle* b) {
    if (!b) {
        o.main = a.main;
        o.body = a.body;
        o.spin = a.spin;
        o.steer = a.steer;
        o.speed = a.speed;
        o.shadow.ess = a.shadow.ess;
        std::memcpy(o.shadow.normal, a.shadow.normal, sizeof o.shadow.normal);
        o.shadow.dist = a.shadow.dist;
    }
    const int nw = std::clamp(a.nwheel, 0, 6), nb = std::clamp(a.nbit, 0, 7);
    const int w0 = b ? std::clamp(std::min(a.nwheel, b->nwheel), 0, nw) : 0;
    const int b0 = b ? std::clamp(std::min(a.nbit, b->nbit), 0, nb) : 0;
    for (int k = w0; k < nw; ++k) o.wheel[k] = a.wheel[k];
    for (int k = b0; k < nb; ++k) o.bit[k] = a.bit[k];
    // (lerp_into's payload test, the same order)
    const bool pay = b && a.pay_released && b->pay_released && a.npay == b->npay && std::equal(a.pay_list, a.pay_list + a.npay, b->pay_list);
    if (a.pay_released && !pay)
        for (int k = 0, n = std::clamp(a.npay, 0, Vehicle::kMaxPayload); k < n; ++k) o.pay[k] = a.pay[k];
    if (a.zones_valid) {
        const bool z = b && b->zones_valid;
        if (!z) std::memcpy(o.zone, a.zone, sizeof o.zone);
        for (int k = z ? b0 : 0; k < nb; ++k)
            for (int q = 0; q < 2; ++q) o.bit_zone[k][q] = a.bit_zone[k][q];
    }
}
}  // namespace

// DT-CUT2 #1 (view.h frame_at_inplace): frame_fill's statements for what depends on frac, tick i + 1 and the timeline's
// bounds, on `f` as an earlier build of tick i left it.
void frame_at_inplace(const Timeline& tl, std::size_t i, double frac, bool interpolate, std::size_t reach, bool live, Frame& f) {
    const int fab = b3live::frameat_bins();   // CRASH60-D E (the same bins as frame_fill's)
    auto fa_t = [fab]() -> std::uint64_t { return fab ? b3perf::now_ns() : 0; };
    auto fa_add = [fab](int k, std::uint64_t t0) { if (fab) b3live::loop_phase_add(k, b3perf::now_ns() - t0); };
    const std::size_t first = tl.first(), last = tl.last();
    i = std::clamp(i, first, last);
    f.tick = i;
    f.alpha = interpolate && i < last ? float(frac) : 0.0f;
    const auto& a = tl.at(i);
    const auto& b = tl.at(std::min(i + 1, last));
    f.fx.now = a.now + (b.now - a.now) * f.alpha;
    if (a.lap.valid) {
        const std::size_t j = std::min(i + 1, last);
        auto lap_t = [&](std::size_t k) { return k > first && tl.at(k - 1).lap.index != tl.at(k).lap.index ? 0.0f : tl.at(k).lap.time; };
        const float ta = lap_t(i), tb = lap_t(j);
        f.time_attack = a.lap.time_attack;
        f.lap_index = a.lap.index;
        f.lap_time = b.lap.valid && b.lap.index == a.lap.index && tb >= ta ? ta + (tb - ta) * f.alpha : ta;
    } else {   // (Frame's defaults, as frame_fill leaves them)
        f.time_attack = false;
        f.lap_index = -1;
        f.lap_time = -1;
    }
    f.anim = a.anim;   // (the same size: no allocation)
    {
        const auto& p = tl.at(i > first ? i - 1 : i);
        f.anim_now = p.now + (a.now - p.now) * f.alpha;
        f.fx.tick_dt = 1.0f / 60.0f;   // (FrameEffects' default)
        const float d = a.now - p.now;
        if (d > 0.025f && d < 0.145f) f.fx.tick_dt = float(int(d * 60.0f + 0.5f)) / 60.0f;
    }
    std::uint64_t fa0 = fa_t();
    if (f.alpha > 0 && a.anim_valid && b.anim_valid && b.anim.size() == a.anim.size())
        for (std::size_t k = 0; k < f.anim.size(); ++k) {
            AnimMaterial& p = f.anim[k];
            const AnimMaterial& q = b.anim[k];
            if (p.material == q.material && p.period == 0.0f && q.period == 0.0f && std::fabs(q.t - p.t) < 1.0f)
                p.t += (q.t - p.t) * f.alpha;
        }
    fa_add(b3live::kLpFaProps, fa0);
    f.fx.ticks_ahead = int(std::min<std::size_t>(last - i, 1000));
    f.fx.particle_next = ParticleTickIn{};
    if (i < last) {
        const ContactFx& nc = b.contact;
        ParticleTickIn& n = f.fx.particle_next;
        n.valid = b.effects_valid && b.effects_on && nc.particles_valid && nc.particle_prog && nc.particle_cam;
        if (n.valid) {
            n.skip = nc.particle_skip;
            n.crash = nc.scrapes_valid && nc.scrape_gate;
            const float d = b.now - a.now;
            if (d > 0.025f && d < 0.145f) n.tick_dt = float(int(d * 60.0f + 0.5f)) / 60.0f;
            n.prog = nc.particle_prog;
            n.cam = nc.particle_cam;
            for (int k = 0; k < 24; ++k) n.arrays[k] = nc.particles[k];
        }
    }
    f.fx.spark_next = SparkTickIn{};
    if (i < last) {
        const ContactFx& nc = b.contact;
        SparkTickIn& n = f.fx.spark_next;
        n.valid = b.effects_valid && b.effects_on && nc.sparks_valid;
        if (n.valid) {
            std::memcpy(n.statics, nc.spark_statics, sizeof n.statics);
            std::memcpy(n.d1e31a20, nc.spark_d1e31a20, sizeof n.d1e31a20);
            n.cam_index = nc.cam_index;
            n.history_valid = nc.history_valid;
            n.history = nc.history;
            for (int k = 0; k < 6; ++k) n.sparks[k] = nc.sparks[k];
            n.cam914[0] = b.trail_cam[5][0];
            n.cam914[1] = b.trail_cam[5][1];
            n.cam914[2] = b.trail_cam[5][2];
            n.cam914[3] = b.trail_cam[4][2];
        }
    }
    f.cam = a.cam;
    fa0 = fa_t();
    if (interpolate) f.cam = interp_camera(tl, i, frac, reach, [](const Tick& t) -> const Camera& { return t.cam; }, live);
    fa_add(b3live::kLpFaCams, fa0);
    f.orbit_away[0] = 0.0f;   // (race_orbit's input: frame_fill's Frame has 0)
    f.orbit_away[1] = 0.0f;
    fa0 = fa_t();
    const std::vector<float>& since = traffic_since_tick(tl, i);
    fa_add(b3live::kLpFaSince, fa0);
    const std::size_t n = a.vehicles.size();
    if (f.vehicles.size() > n) f.vehicles.erase(f.vehicles.begin() + std::ptrdiff_t(n), f.vehicles.end());   // the vanishing cars (made again below)
    fa0 = fa_t();
    std::uint64_t fa_matched = 0;
    for (std::size_t k = 0; k < n && k < f.vehicles.size(); ++k) {
        const Vehicle& v = a.vehicles[k];
        Vehicle& o = f.vehicles[k];
        const Vehicle* w = nullptr;
        if (f.alpha > 0)
            for (const auto& u : b.vehicles) if (u.id == v.id && u.data == v.data) { w = &u; break; }
        vehicle_unlerp(o, v, w);
        if (w) lerp_into(o, v, *w, f.alpha);
        o.since = k < since.size() ? since[k] : v.since;
        o.brake = v.brake;   // (frame_lights: the caller's, after)
        fa_matched += w != nullptr;
    }
    if (fab) {
        fa_add(b3live::kLpFaVeh, fa0);
        b3live::loop_phase_add(b3live::kLpFaVehN, f.vehicles.size());
        b3live::loop_phase_add(b3live::kLpFaMatchN, fa_matched);
    }
    fa0 = fa_t();
    const std::size_t fa_n0 = f.vehicles.size();
    traffic_vanishing(tl, i, f.fx.now, f.vehicles);   // traffic-popin
    if (fab) {
        fa_add(b3live::kLpFaVanish, fa0);
        b3live::loop_phase_add(b3live::kLpFaVanishN, f.vehicles.size() - fa_n0);
    }
    fa0 = fa_t();
    for (std::size_t k = 0; k < a.props.size() && k < f.props.size(); ++k) {
        const Prop& p = a.props[k];
        f.props[k] = p;
        if (f.alpha > 0)
            for (const auto& u : b.props) if (u.placement == p.placement) { f.props[k].m = lerp(p.m, u.m, f.alpha); break; }
    }
    fa_add(b3live::kLpFaProps, fa0);
}

// ---- view.h frame_same: the whole Frame field by field ----------------------------------------------------
// FS_BITS: a field without padding (a scalar, an enum, an array of them, Mat34 or an array of Mat34) byte for byte
// (floats bitwise); FS_SUB: a struct's own comparer; FS_PTR: a shared_ptr by address
#define FS_BITS(fld) do { if (std::memcmp(&x.fld, &y.fld, sizeof x.fld) != 0) { w = #fld; return false; } } while (0)
#define FS_SUB(fn, fld) do { if (!fn(x.fld, y.fld, w)) { w = std::string(#fld ".") + w; return false; } } while (0)
#define FS_PTR(fld) do { if (x.fld.get() != y.fld.get()) { w = #fld; return false; } } while (0)
#define FS_VEC(fn, fld) do { if (!fs_vec(x.fld, y.fld, w, fn)) { w = std::string(#fld) + w; return false; } } while (0)
namespace {
template <class T, class F>
bool fs_vec(const std::vector<T>& x, const std::vector<T>& y, std::string& w, F&& eq) {
    if (x.size() != y.size()) {
        w = " size " + std::to_string(x.size()) + " vs " + std::to_string(y.size());
        return false;
    }
    for (std::size_t k = 0; k < x.size(); ++k)
        if (!eq(x[k], y[k], w)) {
            w = "[" + std::to_string(k) + "]." + w;
            return false;
        }
    return true;
}
template <class T>
bool fs_ptrs(const T* x, const T* y, std::size_t n) {   // arrays of shared_ptr by address
    for (std::size_t k = 0; k < n; ++k) if (x[k].get() != y[k].get()) return false;
    return true;
}
bool fs_ptr_el(const std::shared_ptr<const TrailEmitter>& x, const std::shared_ptr<const TrailEmitter>& y, std::string& w) {
    if (x.get() == y.get()) return true;
    w = "ptr";
    return false;
}
bool fs_scrape_el(const std::shared_ptr<const ScrapeEmitter>& x, const std::shared_ptr<const ScrapeEmitter>& y, std::string& w) {
    if (x.get() == y.get()) return true;
    w = "ptr";
    return false;
}
bool fs_cam(const Camera& x, const Camera& y, std::string& w) {
    FS_BITS(valid); FS_BITS(m); FS_BITS(half_w); FS_BITS(half_h); FS_BITS(znear); FS_BITS(zfar); FS_BITS(fov); FS_BITS(screen);
    FS_BITS(lod_pos); FS_BITS(lod_scale); FS_BITS(lod_dist); FS_BITS(chase); FS_BITS(crash);
    return true;
}
bool fs_vehicle(const Vehicle& x, const Vehicle& y, std::string& w) {
    FS_BITS(id); FS_BITS(data); FS_BITS(kind); FS_BITS(paint); FS_BITS(player); FS_BITS(lit);
    if (x.name != y.name) { w = "name"; return false; }
    FS_BITS(main); FS_BITS(body); FS_BITS(parts); FS_BITS(nwheel); FS_BITS(nbit); FS_BITS(wheel); FS_BITS(bit); FS_BITS(wheel_state);
    FS_BITS(bit_state); FS_BITS(deformed); FS_BITS(zones_valid); FS_BITS(zone); FS_BITS(bit_deformed); FS_BITS(bit_zone); FS_BITS(frustum);
    FS_BITS(radius); FS_BITS(model); FS_BITS(sh); FS_BITS(sh_count); FS_BITS(glass); FS_BITS(damage); FS_BITS(exploded); FS_BITS(explode_time);
    FS_BITS(wheel_speed); FS_BITS(npay); FS_BITS(pay_variant); FS_BITS(pay_released); FS_BITS(pay_list); FS_BITS(pay); FS_BITS(speed);
    FS_BITS(spin); FS_BITS(steer); FS_BITS(spin_axis); FS_BITS(steer_axis); FS_BITS(flags); FS_BITS(flags2); FS_BITS(unit); FS_BITS(cull_pos);
    FS_BITS(lifted); FS_BITS(listed); FS_BITS(listings); FS_BITS(cull); FS_BITS(listed2); FS_BITS(cull2); FS_BITS(listings2);
    FS_BITS(v1_known); FS_BITS(v1_unit); FS_BITS(v1_frustum); FS_BITS(v1_flags2); FS_BITS(v1_extra); FS_BITS(own_hidden2);
    FS_BITS(since); FS_BITS(brake); FS_BITS(gone); FS_BITS(since2); FS_BITS(gone2); FS_BITS(motion); FS_BITS(motion_known); FS_BITS(own_hidden);
    FS_BITS(shadow.cast); FS_BITS(shadow.ess); FS_BITS(shadow.normal); FS_BITS(shadow.dist); FS_BITS(shadow.darkness); FS_BITS(shadow.radius);
    FS_BITS(shadow.sup); FS_BITS(shadow.inf); FS_BITS(shadow.front_z); FS_BITS(shadow.rear_z); FS_BITS(shadow.cast2);
    FS_BITS(corona.valid); FS_BITS(corona.submit); FS_BITS(corona.lights); FS_BITS(corona.tail); FS_BITS(corona.brake);
    FS_BITS(corona.rear_red); FS_BITS(corona.red_boost); FS_BITS(corona.boost); FS_BITS(corona.zone); FS_BITS(corona.sort);
    FS_BITS(corona.submit2); FS_BITS(corona.sort2);
    FS_PTR(corona_tables);
    return true;
}
bool fs_prop(const Prop& x, const Prop& y, std::string& w) {
    FS_BITS(placement); FS_BITS(type); FS_BITS(m); FS_BITS(slot);
    return true;
}
bool fs_anim(const AnimMaterial& x, const AnimMaterial& y, std::string& w) {
    FS_BITS(material); FS_BITS(cur); FS_BITS(p12); FS_BITS(p13); FS_BITS(period); FS_BITS(t);
    return true;
}
bool fs_ramp(const CrashRampState& x, const CrashRampState& y, std::string& w) {
    FS_BITS(type); FS_BITS(corner); FS_BITS(m);
    return true;
}
bool fs_pickup(const CrashPickupState& x, const CrashPickupState& y, std::string& w) {
    FS_BITS(pos); FS_BITS(type); FS_BITS(taken);
    return true;
}
bool fs_finish(const FinishLineState& x, const FinishLineState& y, std::string& w) {
    FS_BITS(pos); FS_BITS(dir); FS_BITS(half_h); FS_BITS(half_w); FS_BITS(texture); FS_BITS(rgba);
    return true;
}
bool fs_crash(const CrashState& x, const CrashState& y, std::string& w) {
    FS_BITS(valid); FS_BITS(stage); FS_BITS(logic); FS_BITS(ramps_off); FS_VEC(fs_ramp, ramps); FS_VEC(fs_pickup, pickups);
    FS_BITS(cam_quat); FS_BITS(cam_pos); FS_BITS(barriers); FS_BITS(barrier_group); FS_BITS(crash_mode); FS_BITS(finish_known);
    FS_VEC(fs_finish, finish);
    return true;
}
bool fs_sun(const SunCam& x, const SunCam& y, std::string& w) {
    FS_BITS(valid); FS_BITS(gm0); FS_BITS(pos); FS_BITS(m); FS_BITS(f200); FS_BITS(f208); FS_BITS(f20C); FS_BITS(size); FS_BITS(offset);
    return true;
}
bool fs_blur(const RadialBlurIn& x, const RadialBlurIn& y, std::string& w) {
    FS_BITS(valid); FS_BITS(centre); FS_BITS(radius); FS_BITS(uv_scale); FS_BITS(colour); FS_BITS(amount); FS_BITS(flip); FS_BITS(texture);
    FS_BITS(on); FS_BITS(crashed);
    return true;
}
bool fs_post(const PostIn& x, const PostIn& y, std::string& w) {
    FS_BITS(valid); FS_BITS(bloom_on); FS_BITS(bloom_threshold); FS_BITS(bloom_intensity); FS_BITS(bloom_feedback); FS_BITS(bloom_reset);
    FS_BITS(bloom_freeze); FS_BITS(dir_on); FS_BITS(dir_point); FS_BITS(dir_centre); FS_BITS(dir_zoom); FS_BITS(dir_amount); FS_BITS(dir_time);
    FS_BITS(inputs); FS_BITS(flags); FS_BITS(boost_1c); FS_BITS(boost_20); FS_BITS(boost_on); FS_BITS(has_crash_obj); FS_BITS(crash_time);
    FS_BITS(now); FS_BITS(world_clock); FS_BITS(split_crash); FS_BITS(choice); FS_BITS(branch);
    return true;
}
bool fs_view2(const View2In& x, const View2In& y, std::string& w) {
    FS_BITS(valid); FS_SUB(fs_cam, cam); FS_BITS(track_valid); FS_BITS(track_on); FS_BITS(current_unit); FS_BITS(slot_unit); FS_BITS(slot_kind);
    FS_BITS(vis); FS_BITS(backdrops); FS_BITS(barriers); FS_BITS(barrier_group); FS_BITS(env_unit); FS_BITS(env_car); FS_BITS(unit_visible);
    FS_BITS(safe_units); FS_BITS(traffic_lists); FS_SUB(fs_post, post); FS_SUB(fs_blur, blur); FS_BITS(player_visible);
    return true;
}
bool fs_tlight(const CoronaInputs::TrafficLight& x, const CoronaInputs::TrafficLight& y, std::string& w) {
    FS_BITS(state); FS_BITS(count); FS_BITS(idx);
    return true;
}
bool fs_slot(const CoronaSlot& x, const CoronaSlot& y, std::string& w) {
    FS_BITS(pos); FS_BITS(col);
    return true;
}
bool fs_coronas(const CoronaInputs& x, const CoronaInputs& y, std::string& w) {
    FS_BITS(valid); FS_PTR(k); FS_BITS(cars_on); FS_BITS(traffic_on); FS_BITS(cam_point); FS_BITS(seed); FS_BITS(scales);
    FS_VEC(fs_tlight, tlights); FS_PTR(tl_coronas);
    if (x.assigned != y.assigned) { w = "assigned"; return false; }
    FS_BITS(tl_flat); FS_BITS(vu_cam_valid); FS_BITS(vu_cam.row); FS_BITS(check); FS_BITS(half);
    FS_VEC(fs_slot, game[0]); FS_VEC(fs_slot, game[1]); FS_VEC(fs_slot, game[2]);
    return true;
}
bool fs_contact(const ContactFx& x, const ContactFx& y, std::string& w) {
    FS_BITS(scrapes_valid); FS_BITS(scrape_gate); FS_BITS(scrape_params); FS_BITS(scrape_uvs); FS_VEC(fs_scrape_el, scrapes);
    FS_BITS(sparks_valid); FS_BITS(spark_statics); FS_BITS(spark_d1e31a20); FS_BITS(cam_index); FS_BITS(history_valid); FS_PTR(history);
    if (!fs_ptrs(x.sparks, y.sparks, 6)) { w = "sparks"; return false; }
    FS_BITS(spark_dt_valid); FS_BITS(spark_dt); FS_BITS(popcorn_valid); FS_BITS(popcorn_params);
    if (!fs_ptrs(x.popcorn, y.popcorn, 4)) { w = "popcorn"; return false; }
    FS_BITS(particles_valid); FS_BITS(particle_skip); FS_PTR(particle_prog); FS_PTR(particle_cam);
    if (!fs_ptrs(x.particles, y.particles, 24)) { w = "particles"; return false; }
    return true;
}
bool fs_pnext(const ParticleTickIn& x, const ParticleTickIn& y, std::string& w) {
    FS_BITS(valid); FS_BITS(skip); FS_BITS(crash); FS_BITS(tick_dt); FS_PTR(prog); FS_PTR(cam);
    if (!fs_ptrs(x.arrays, y.arrays, 24)) { w = "arrays"; return false; }
    return true;
}
bool fs_snext(const SparkTickIn& x, const SparkTickIn& y, std::string& w) {
    FS_BITS(valid); FS_BITS(statics); FS_BITS(d1e31a20); FS_BITS(cam_index); FS_BITS(history_valid); FS_PTR(history);
    if (!fs_ptrs(x.sparks, y.sparks, 6)) { w = "sparks"; return false; }
    FS_BITS(cam914);
    return true;
}
bool fs_fx(const FrameEffects& x, const FrameEffects& y, std::string& w) {
    FS_BITS(valid); FS_BITS(shadows_on); FS_BITS(effects_on); FS_BITS(shadow_k); FS_BITS(now); FS_BITS(tick_dt); FS_VEC(fs_ptr_el, trails);
    FS_BITS(trail_vu); FS_BITS(trail_alpha); FS_BITS(trail_name); FS_SUB(fs_coronas, coronas); FS_SUB(fs_contact, contact);
    FS_BITS(spark_cam914); FS_BITS(trail_cam); FS_SUB(fs_pnext, particle_next); FS_BITS(ticks_ahead); FS_SUB(fs_snext, spark_next);
    FS_BITS(tick_vblank);
    return true;
}
bool fs_frame(const Frame& x, const Frame& y, std::string& w) {
    FS_SUB(fs_cam, tick_cam); FS_BITS(orbit_away); FS_BITS(tick); FS_BITS(alpha); FS_BITS(race_time); FS_BITS(mirror); FS_SUB(fs_cam, cam);
    FS_VEC(fs_vehicle, vehicles); FS_BITS(slot_unit); FS_BITS(slot_kind); FS_BITS(vis); FS_BITS(backdrops); FS_BITS(env_unit); FS_BITS(env_car);
    FS_BITS(env_track); FS_BITS(props_off);
    if (x.hidden != y.hidden) { w = "hidden"; return false; }
    FS_BITS(current_unit); FS_BITS(water_on); FS_VEC(fs_prop, props); FS_SUB(fs_crash, crash); FS_SUB(fs_fx, fx); FS_BITS(anim_valid);
    FS_VEC(fs_anim, anim); FS_BITS(anim_now); FS_PTR(hud); FS_PTR(carousel); FS_BITS(fe_car); FS_BITS(fe_player); FS_BITS(fe_viewer);
    FS_BITS(route_size); FS_BITS(route_units); FS_SUB(fs_sun, sun); FS_BITS(sun_now); FS_SUB(fs_blur, blur); FS_SUB(fs_post, post);
    FS_BITS(split); FS_SUB(fs_cam, cam2); FS_SUB(fs_cam, tick_cam2); FS_SUB(fs_view2, view2); FS_BITS(time_attack); FS_BITS(lap_index);
    FS_BITS(lap_time);
    return true;
}
}  // namespace
#undef FS_BITS
#undef FS_SUB
#undef FS_PTR
#undef FS_VEC

bool frame_same(const Frame& a, const Frame& b, std::string* why) {
    std::string w;
    const bool same = fs_frame(a, b, w);
    if (!same && why) *why = w;
    return same;
}

// ---- the route's scenes and the draw list ---------------------------------------------------------------------------

// CMVIS (an untextured flag, Chgo_Flag*: PSMT4 64x64, 4 levels): B3NATIVE_TEXDUMP=<name prefix> writes each matching
// route texture's decoded levels (RGBA, level after level) to logs/tex_<name>.raw; a measurement only
static void cmvis_texdump(const b3asset::DecodedRaster& r) {
    static const char* const texdump = std::getenv("B3NATIVE_TEXDUMP");
    if (!texdump || !*texdump || r.hdr.name.rfind(texdump, 0) != 0) return;
#if defined(__vita__)
    const std::string path = "ux0:data/burnout3/logs/tex_" + r.hdr.name + ".raw";
#else
    const std::string path = "tex_" + r.hdr.name + ".raw";
#endif
    if (std::FILE* tf = std::fopen(path.c_str(), "wb")) {
        for (const auto& l : r.levels) std::fwrite(l.rgba.data(), 1, l.rgba.size(), tf);
        std::fclose(tf);
    }
    std::printf("[b3live] CMVIS texdump %s: %zu levels, %dx%d, psm 0x%x, translucent %d, max alpha 0x%02x -> %s\n", r.hdr.name.c_str(), r.levels.size(),
                r.levels.empty() ? 0 : r.levels[0].w, r.levels.empty() ? 0 : r.levels[0].h, unsigned(r.hdr.psm()), r.translucent ? 1 : 0,
                unsigned(r.max_alpha), path.c_str());
}

void View::clear(b3gfx::Device& dev) {
    hud_spec_wait(false);   // the prefetch's job done (it reads hud_textures) and its build dropped
    hud_spec_.ok = false;
    hud_spec_.uploaded = false;
    hud_spec_.hud.reset();
    hud_spec_.textures.clear();
    {   // the thumbnails' pictures on their way finished first (their models' resources go now)
        std::vector<std::uint8_t> drop;
        for (auto& [k, sl] : hud_thumb_textures) if (sl.job.on()) car_picture_take(dev, sl.job, true, drop);
        for (auto& [f, fit] : thumb_fit) if (fit.job.on()) car_picture_take(dev, fit.job, true, drop);
        for (PictureJob& j : thumb_orphans) car_picture_take(dev, j, true, drop);
        thumb_orphans.clear();
        thumb_only_models.clear();
    }
    rays_job.reset();   // its worker reads the scene cleared below
    resb_join(); resb_.reset();   // its thread reads the scene cleared below
    day_fittings_reset();   // TUNNEL LIGHTS: the same
    if (car_async_) {   // its worker done (a job in flight finished) before the device's resources and the files go
        car_async_line("route end");
        car_async_.reset();
        car_ready_.clear();   // (in the race only RC-1's halves are in it: made for this route's queue)
    }
    car_async_wait_.clear(); car_async_sent_.clear();
    dev.clear_resources();
    car_models.clear();
    car_heads_seen = 0; car_pairs_seen.clear(); car_queue.clear();   // dlworld fix 1
    car_set.clear(); car_set_path.clear(); car_set_open = false;
    car_set_stepping = false;
    car_set_fast.reset(); car_set_files_wait.clear();
    car_tail_jobs_.clear();
    lp_job_.reset(); lp_phase_ = 0;
    lp_fast.reset(); lp_sliced = false;
    garage_seen_.clear();
    garage_last_ = -1;
    for (auto& [file, pm] : paint_maps) pm.tex = b3gfx::kNone;   // their textures went with clear_resources (the maps stay)
    car_globals = b3view::CarGlobals{};
    hi = b3view::Scene{};
    lo = b3view::Scene{};
    sky = b3view::Scene{};
    wb_ = WorldBatch{};
    hi_unit.clear(); hi_inst.clear(); lo_unit.clear(); backdrop.clear(); barrier.clear(); always.clear(); prop_items.clear(); item_prop.clear(); always_prop_.clear();
    effects.clear();
    static_cache = StaticCache{};   // sixty R5
    for (auto& p : head_pool_)   // the free entries' old parts dropped (their texture ids are gone; none when off)
        if (p && p.use_count() == 1) p->clear();
    coronas.clear();
    view2_state.effects.clear();   // split screen: player 2's (swap_view2) went with clear_resources too
    view2_state.coronas.clear();
    hud_textures.clear();
    htp_.drop();   // the keys made again from the map
    hts_.map = nullptr;   // the next pass takes the map as its base again
    htp_seen_map_ = nullptr;
    htp_seen_size_ = 0;
    hud_textures_filtered.clear();   // accessibility
    hud_thumb_textures.clear();
    hud_thumb_free.clear();
    prompt_tex_filtered = b3gfx::kNone;
    prompt_tex_filter = 0;
    prompt_tex = b3gfx::kNone;   // released with the device's resources; the atlas is uploaded again
    prompt_atlas = PromptAtlas{};
    // the side fill's blurred textures were kept across clear_resources, so their ids named released textures after the
    // first track load
    fill_movie.clear();
    fill_still.clear();
    fill_still_filtered.clear();
    track_boxes.clear();
    lo_boxes.clear();
    hi_box_at.clear();
    env_lo_boxes.clear();     // reflect-tunnel
    hi_local_boxes.clear();   // with the scene (a new route of the same item count must not keep them)
    for (EnvKeep& k : env_keep) k = EnvKeep{};   // the kept maps went with clear_resources
    movie_tex.clear();
    movie_up.clear();
    movie_placeholder = b3gfx::kNone;
    hud_tex_jobs_.clear();   // their textures released (a build made ahead was dropped above)
    hud_spec_.tex_jobs.clear();
    ++movie_epoch_;
    hud_vb = hud_ib = b3gfx::kNone;
    hud_vb_alt_ = hud_ib_alt_ = b3gfx::kNone;
    hud_upload_swapped_ = false;
    if (hud_late_pending_) { hud_late_pending_ = false; ++hud_late_stats_.moot; }   // its buffers released
    host_ui_tex.clear();
    host_img_tex = b3gfx::kNone;
    host_img_name.clear();
    for (HostUiBuild& b : host_build) b = HostUiBuild{};
    hud_built.reset();
    hud_cache_drop();   // the kept builds name released textures
    hud_items.clear();
    frontend_globals = false;
    room = Showroom{};
    route.clear();
    route_size = 0;
    route_units = 0;
    crash_scene = b3view::CrashScene{};
    sun = b3view::Sun{};   // its corona texture went with clear_resources
    fallback_stage = -1;
}

int stage_by_id(const std::vector<b3asset::GameStage>& stages, std::uint64_t id) {
    for (const auto& s : stages) if (s.id == id) return s.index;
    return -1;
}

int start_stage(const std::vector<b3asset::GameStage>& stages, const Tick& first, int* fits) {
    std::vector<const Vehicle*> cars;
    for (const auto& v : first.vehicles) if (v.kind == VehicleKind::kRaceCar) cars.push_back(&v);
    int found = -1, n = 0;
    for (const auto& s : stages) {
        if (cars.empty() || s.starts.size() < cars.size()) continue;
        std::vector<bool> used(s.starts.size(), false);
        bool all = true;
        for (const Vehicle* c : cars) {
            bool hit = false;
            for (std::size_t k = 0; k < s.starts.size() && !hit; ++k) {
                float d2 = 0;
                for (int j = 0; j < 3; ++j) d2 += (c->main.r[3][j] - s.starts[k][std::size_t(j)]) * (c->main.r[3][j] - s.starts[k][std::size_t(j)]);
                if (!used[k] && d2 < 1.0f) { used[k] = true; hit = true; }
            }
            all = all && hit;
        }
        if (all) { found = s.index; ++n; }
    }
    if (fits) *fits = n;
    return n == 1 ? found : -1;
}

void quat_right(const float q[4], float out[3]) {
    const float x = q[0] * 1.4142135f, y = q[1] * 1.4142135f, z = q[2] * 1.4142135f, w = q[3] * 1.4142135f;
    out[0] = 1.0f - y * y - z * z;
    out[1] = x * y + w * z;
    out[2] = x * z - w * y;
}

// the CPU half of load_track (the files read, both models decoded). No device and no View state: any thread.
View::DecodeMem& View::decode_mem() {
    static DecodeMem m;
    return m;
}
// the heap in use (MB; 0 where malloc has no statistics)
static double heap_now_mb() {
#if defined(__GLIBC__)
    return double(::mallinfo2().uordblks) / 1048576.0;
#elif defined(__vita__)
    const std::size_t u = std::size_t(::mallinfo().uordblks), cut = loadarena::carved();   // (its block left out)
    return double(u > cut ? u - cut : 0) / 1048576.0;
#else
    return 0;
#endif
}
// the decode's buffers into decode_mem (the [b3mem] line), the heap's peak so far into p.heap_peak_mb
static void note_decode(TrackPrep& p) {
    p.heap_peak_mb = std::max(p.heap_peak_mb, heap_now_mb());
    std::size_t g = 0, t = 0;
    model_bytes(p.mh, g, t);
    model_bytes(p.ml, g, t);
    auto& m = View::decode_mem();
    m.files.store(p.st.capacity() + p.sm.capacity(), std::memory_order_relaxed);
    m.geom.store(g, std::memory_order_relaxed);
    m.tex.store(t, std::memory_order_relaxed);
}
static bool route_pieces() {
    static const bool on = [] { const char* e = std::getenv("B3_ROUTE_PIECES"); return !(e && *e == '0'); }();
    return on;
}

TrackPrep View::prepare_track(const std::string& route_dir, const std::string& game, fastroute::Load* fast) {
    // B3NATIVE_LOAD_ARENA: the decode's large buffers (the files, the route cache's read and models, the GS memories)
    // in the load arena; its workers' jobs too (fastroute::Pool::run_one). Off: nothing
    loadarena::Scope arena(loadarena::kLoad);
    TrackPrep p;
    p.route = route_dir;
    const auto t0 = b3live::FastClock::now();
    auto lap = [last = t0]() mutable {   // the phases' times (ms)
        const auto t = b3live::FastClock::now();
        const double ms = std::chrono::duration<double, std::milli>(t - last).count();
        last = t;
        return ms;
    };
    // the files load_prepared uploads from (GLOBAL.TXD once: the blur mask, the car slots, the crash objects)
    const auto read_rest = [&route_dir, &game](TrackPrep& q) {
        q.enviro_ok = b3view::read_route_enviro(route_dir, q.enviro);
        q.global_ok = b3asset::read_file(game + "/DATA/GLOBAL.TXD", q.global_txd);
        if (q.global_ok) {
            b3asset::GsMemory gm;
            q.blur_ok = b3asset::find_txd_raster(b3asset::Bytes{q.global_txd.data(), q.global_txd.size()}, "radialblurmask", gm, q.blur_mask) &&
                        !q.blur_mask.levels.empty();
            q.car_slots_n = b3view::decode_car_globals(q.global_txd, q.car_slots, &q.car_why);
        } else {
            q.car_why = "cannot read " + game + "/DATA/GLOBAL.TXD";
        }
        q.bgd_ok = b3asset::read_file(route_dir + "/GAMEDATA.BGD", q.bgd);
        if (q.enviro_ok && !q.enviro.sun_corona.levels.empty() && b3asset::route_has_sun(route_dir)) q.flare = b3view::Sun::read_flare(game);
    };
    // those on a worker from the start (their own files; only these fields of p written), not after the models and the
    // textures load_prepared makes of them converted there (the blur mask, the car slots, the crash objects)
    std::atomic<bool> rest_read{false};   // the job's read_rest done (else read again here: it threw)
    fastroute::DrainGuard drain{fast && fast->pool ? fast : nullptr};   // the jobs done before p goes, also on a throw
    if (fast && fast->pool)
        fast->pool->submit([&p, &read_rest, &rest_read, fast](fastroute::Scratch& s) {
            read_rest(p);
            rest_read = true;
            if (!fast->dev) return;
            auto prep = [fast](const b3asset::DecodedRaster& r) -> b3gfx::Device::PreparedTex {
                if (r.levels.empty() || !fast->room()) return nullptr;
                std::vector<b3gfx::TextureLevel> lv;
                for (const auto& l : r.levels) lv.push_back({l.w, l.h, l.rgba.data()});
                b3gfx::Device::PreparedTex t = fast->dev->prepare_texture(lv);
                return t && fast->take(t->bytes) ? t : nullptr;
            };
            if (p.blur_ok) p.blur_ready = prep(p.blur_mask);
            for (int k = 1; k <= p.car_slots_n && k < 5; ++k) p.slot_ready[k] = prep(p.car_slots[k]);
            if (p.global_ok && p.bgd_ok) {
                p.crash_ready.resize(12);
                for (int i = 0; i < 12; ++i) {
                    b3asset::DecodedRaster r;
                    if (b3asset::find_txd_raster(b3asset::Bytes{p.global_txd.data(), p.global_txd.size()}, b3view::crash_texture_name(i), s.gs(), r))
                        p.crash_ready[std::size_t(i)] = prep(r);
                }
            }
        });
    b3asset::hd_prefetch({route_dir + "/STATIC.DAT"});   // --hd-pack: the route's replacements read in parallel first
    b3asset::read_file(route_dir + "/STATIC.DAT", p.st);
    // routecache.h, B3NATIVE_ROUTE_KEY_FILE 1: where the route cache can be used (the same tests as cpath's below),
    // STREAMED.DAT is not read here
    const bool sm_later = routecache::key_file_on() && fast && fast->pool && route_pieces() && !b3asset::hd_textures() && !keep_model_cpu();
    bool sm_read = false;
    const auto read_sm = [&p, &route_dir, &sm_read] {
        b3asset::read_file(route_dir + "/STREAMED.DAT", p.sm);
        sm_read = true;
    };
    if (!sm_later) read_sm();
    note_decode(p);
    p.ms_read = lap();
    // not with an HD pack (its replacements come from the decode's GS memory) or B3_MODEL_CPU=1 (the pixels kept)
    p.pieces = route_pieces() && !b3asset::hd_textures() && !keep_model_cpu();
    // the route cache (routecache.h): the two models, the raster offsets and the water units from its file when the key
    // (the two files' hashes, the build) matches; else decoded below and written to it on a worker
    const std::string cpath = fast && fast->pool && p.pieces ? routecache::file_for(route_dir) : std::string();
    std::uint64_t ckey = 0;
    bool cached = false;
#if defined(B3_ROUTE_CODE_HASH)
    const char* const ccode = B3_ROUTE_CODE_HASH;
#else
    const char* const ccode = "";
#endif
    const auto sm_path = [&route_dir] {   // (the path as b3asset::read_file opens it)
#ifdef _WIN32
        return b3io::u8path(route_dir + "/STREAMED.DAT");
#else
        return fs::path(route_dir + "/STREAMED.DAT");
#endif
    };
    if (!cpath.empty()) {
        const double ms_name = lap();   // the cache's parts
        bool keyed = false;   // the key from STREAMED.DAT's samples off the file
        if (sm_later) keyed = routecache::key_file(p.st, sm_path(), ccode, ckey);
        if (!sm_read && (!keyed || routecache::io_check())) {
            read_sm();
            note_decode(p);
        }
        if (!keyed) ckey = routecache::key(p.st, p.sm, ccode);
        if (routecache::io_check()) {   // both keys (the file's samples, the file read whole)
            const std::uint64_t kb = routecache::key(p.st, p.sm, ccode);
            std::uint64_t kf = 0;
            const bool fok = keyed ? (kf = ckey, true) : routecache::key_file(p.st, sm_path(), ccode, kf);
            std::printf("[b3live] M1 route cache key check (B3NATIVE_ROUTE_IO_CHECK 1, B3NATIVE_ROUTE_KEY %d): from the file's samples 0x%016llx, "
                        "from STREAMED.DAT read whole (%.1f MB) 0x%016llx: %s\n",
                        routecache::key_mode(), (unsigned long long)kf, double(p.sm.size()) / 1048576.0, (unsigned long long)kb,
                        !fok ? "the file's key not taken (B3NATIVE_ROUTE_KEY 0 or not read), not compared" : kf == kb ? "equal" : "DIFFER (the whole file's key used)");
            ckey = kb;
        }
        if (routecache::key_log_on())
            std::printf("[b3live] M1 route cache key 0x%016llx (B3NATIVE_ROUTE_KEY_LOG 1; %s)\n", (unsigned long long)ckey,
                        keyed && !routecache::io_check() ? "STREAMED.DAT's samples off the file" : "STREAMED.DAT read whole");
        const double ms_key = lap();
        double ms_load[3] = {};
        routecache::Core c;
        const bool hit = routecache::load(cpath, ckey, c, ms_load);
        std::printf("[b3live] PLAY-3 route cache %s: %s; the file's name %.0f ms, the key %.0f ms, open %.0f, read %.0f, parse %.0f ms\n",
                    cpath.c_str(), hit ? "read" : "not read", ms_name, ms_key, ms_load[0], ms_load[1], ms_load[2]);
        std::fflush(stdout);
        p.ms_cache = ms_name + ms_key;
        if (hit) {
            p.mh = std::move(c.mh);
            p.ml = std::move(c.ml);
            p.rasters = std::move(c.rasters);
            p.water_units = std::move(c.water_units);
            p.ok = cached = true;
            note_decode(p);
            std::error_code ec;
            p.cache_mb = double(fs::file_size(cpath, ec)) / 1048576.0;
        }
        p.cache = cached ? 2 : 1;
        p.ms_cache += lap();
    }
    // a miss (or no cache file to look at): STREAMED.DAT read whole now for the decode; the key taken again from the
    // bytes read (the ones decoded): the key the new cache file is written with
    if (sm_later && !cached && !sm_read) {
        read_sm();
        note_decode(p);
        if (!cpath.empty()) {
            const std::uint64_t kb = routecache::key(p.st, p.sm, ccode);
            if (kb != ckey)
                std::printf("[b3live] M1 route cache key: from the file's samples 0x%016llx, from STREAMED.DAT read whole 0x%016llx: DIFFER (the "
                            "whole file's key written)\n", (unsigned long long)ckey, (unsigned long long)kb);
            ckey = kb;
        }
        p.ms_read += lap();
    }
    // each decode's GS memory (4 MB) freed after it; the geometry's growth slack trimmed (pieces)
    const auto trim = [&](b3asset::Model& m) {
        if (!p.pieces) return;
        m.vertices.shrink_to_fit();
        m.indices.shrink_to_fit();
    };
    b3asset::TrackOptions to;
    to.extra_backdrops = true;   // STATIC +0x28: the barriers func_0021C010 draws after the game data
    to.lines = true;             // the type-3 line meshes (wires, cables), high and LOD units
    if (p.pieces) { to.texture_pixels = false; to.raster_offsets = &p.rasters; }
    // B3NATIVE_ROUTE_JOIN_LATE=1, default 0; track.h pieces_out: the high model's BIG_CHUNKS pieces joined after
    // STREAMED.DAT is freed (below), not at the high read's end.
    static const bool join_late_on = [] { const char* e = std::getenv("B3NATIVE_ROUTE_JOIN_LATE"); return e && *e && *e != '0'; }();
    const bool join_late = join_late_on && p.pieces;
    b3asset::TrackOptions::Pieces late;
    if (!cached) {
        b3asset::GsMemory gs;
        to.pieces_out = join_late ? &late : nullptr;
        p.ok = b3asset::read_track({p.st.data(), p.st.size()}, {p.sm.data(), p.sm.size()}, to, gs, p.mh, &p.why);
        to.pieces_out = nullptr;
        note_decode(p);
        if (!join_late) trim(p.mh);
    }
    p.ms_hi = lap();
    // both models came from the route cache: the decode reads no model from here on, so its reserve goes now
    if (fast && cached) fast->decode_reserve = 0;
    // each high texture decoded from STATIC.DAT (as load_prepared's fill would) and converted for the GPU on the
    // workers, while this thread reads the LOD model.
    if (fast && fast->dev && p.ok && p.pieces) {
        p.ready.resize(p.mh.textures.size());
        for (std::size_t i = 0; i < p.mh.textures.size() && i < p.rasters.size(); ++i) {
            const std::size_t nlev = p.mh.textures[i].levels.size();
            if (nlev == 0 || !p.mh.textures[i].levels[0].rgba.empty()) continue;   // (fill's own test)
            b3view::ReadyTexture* out = &p.ready[i];
            const std::uint8_t* st = p.st.data();
            const std::size_t st_n = p.st.size(), at = p.rasters[i];
            fast->pool->submit([fast, out, st, st_n, at, nlev](fastroute::Scratch& s) {
                if (fast->held.load() >= fast->budget || !fast->room()) { ++fast->tex_over; return; }
                b3asset::DecodedRaster r;
                if (!b3asset::decode_raster({st, st_n}, at, s.gs(), r, 0) || r.levels.size() != nlev) { ++fast->tex_failed; return; }
                cmvis_texdump(r);
                std::vector<b3gfx::TextureLevel> lv;
                for (const auto& l : r.levels) lv.push_back({l.w, l.h, l.rgba.data()});
                b3gfx::Device::PreparedTex t = fast->dev->prepare_texture(lv);
                if (!t) { ++fast->tex_failed; return; }
                if (!fast->take(t->bytes)) { ++fast->tex_over; return; }
                for (const auto& l : r.levels) out->sizes.emplace_back(l.w, l.h);
                out->tex = std::move(t);
                ++fast->tex_ready;
            });
        }
    }
    if (p.ok && !cached) {
        to.lod = true;
        to.backdrops = to.instances = to.props = false;
        to.raster_offsets = nullptr;
        if (p.pieces) to.textures_from = &p.mh.textures;   // the same STATIC.DAT's table (the share test holds)
        {
            b3asset::GsMemory gs2;
            p.ok = b3asset::read_track({p.st.data(), p.st.size()}, {p.sm.data(), p.sm.size()}, to, gs2, p.ml, &p.why);
            note_decode(p);
        }
        trim(p.ml);
        // the LOD units' textures that build_scene will take from the high scene (its share test: the same count,
        // names, level counts and sizes) are never uploaded
        bool same = p.ok && !keep_model_cpu() && p.ml.textures.size() == p.mh.textures.size();
        for (std::size_t i = 0; same && i < p.ml.textures.size(); ++i) {
            const auto& a = p.ml.textures[i];
            const auto& b = p.mh.textures[i];
            same = a.name == b.name && a.levels.size() == b.levels.size() && !a.levels.empty() && a.levels[0].w == b.levels[0].w &&
                   a.levels[0].h == b.levels[0].h;
        }
        if (same)
            for (auto& t : p.ml.textures)
                for (auto& l : t.levels) std::vector<std::uint8_t>().swap(l.rgba);
    }
    p.ms_lo = lap();
    if (fast && !join_late) fast->decode_reserve = 0;   // the models read (the decode's growth over)
    if (p.ok && !(fast && fast->pool)) read_rest(p);   // (on a worker since the start)
    if (p.ok && p.pieces) {   // STREAMED.DAT's last reader is the water table
        if (!cached) p.water_units = b3view::WaterTable::read_units(p.st, p.sm);
        std::vector<std::uint8_t>().swap(p.sm);
    }
    if (join_late) {   // STREAMED.DAT freed: the high model's pieces joined now (then the reserve goes)
        if (p.ok) {
            if (!late.v.empty() || !late.i.empty()) b3asset::join_pieces(p.mh, late);
            trim(p.mh);   // (the side with one piece keeps its slack otherwise; the joined side is exact already)
        } else {
            late = b3asset::TrackOptions::Pieces{};
        }
        if (fast) fast->decode_reserve = 0;
    }
    note_decode(p);
    p.ms_rest = lap();
    if (fast) {   // every job of the load done (this thread runs queued ones meanwhile)
        fastroute::Scratch s;
        fast->pool->help_until_idle(s);
        p.ms_wait = lap();
        if (fast->pool && !rest_read) {
            p.blur_ready = nullptr;
            for (auto& t : p.slot_ready) t = nullptr;
            p.crash_ready.clear();
            if (p.ok) read_rest(p);
        }
    }
    // the cache's file. fastroute2: written here once the workers are done (its bytes, a copy of both models, not
    // beside the workers' results at the decode's peak); not written (cache 4) when the heap cannot take them
    if (!cpath.empty() && !cached && p.ok) {
        try {
            if (routecache::stream_on()) {   // B3NATIVE_BIG_CHUNKS 1: the same file, no image of it in the heap
                std::string why;
                std::uint64_t n = 0;
                p.cache = routecache::write_models(cpath, ckey, p.mh, p.ml, p.rasters, p.water_units, &why, &n) ? 3 : 4;
                p.cache_why = why;
                p.cache_mb = double(n) / 1048576.0;
                p.ms_cache += lap();
                p.ms = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count();
                return p;
            }
            const std::vector<std::uint8_t> bytes = routecache::bytes_of(ckey, p.mh, p.ml, p.rasters, p.water_units);
            std::string why;
            p.cache = routecache::write(cpath, bytes, &why) ? 3 : 4;
            p.cache_why = why;
            p.cache_mb = double(bytes.size()) / 1048576.0;
        } catch (const std::bad_alloc&) {
            p.cache = 4;
            p.cache_why = "out of memory";
        }
        p.ms_cache += lap();
    }
    p.ms = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count();
    return p;
}

bool View::load_track(b3gfx::Device& dev, const std::string& route_dir, std::string* why) {
    return load_prepared(dev, prepare_track(route_dir, game), why);
}

// SUN SHADOWS (remaster-features): the route's open-road light, the level a sunlit receiver's vertex light has (the
// track is prelit, its shadows baked into the vertex colours)
static float road_light_level(const b3view::Scene& sc) {
    const auto& m = sc.model;
    constexpr int kBins = 512;
    constexpr float kTop = 2.0f;
    std::vector<double> hist(kBins, 0.0);
    double total = 0.0;
    auto luma = [](std::uint32_t c) {
        return (0.299f * float(c & 0xFF) + 0.587f * float((c >> 8) & 0xFF) + 0.114f * float((c >> 16) & 0xFF)) / 128.0f;
    };
    for (std::size_t k = 0; k < m.draws.size() && k + sc.item_base < sc.items.size(); ++k) {
        const b3asset::DrawRange& d = m.draws[k];
        const b3gfx::DrawItem& it = sc.items[k + sc.item_base];
        if (d.transform >= 0 || it.shading != b3gfx::Shading::kTrack || it.blend == b3gfx::Blend::kAlpha || it.post_fog ||
            it.track_type == 2 || it.track_type == 3)
            continue;
        for (std::uint32_t i = d.first_index; i + 2 < d.first_index + d.index_count && i + 2 < m.indices.size(); i += 3) {
            const std::uint32_t a = m.indices[i], b = m.indices[i + 1], c = m.indices[i + 2];
            if (a >= m.vertices.size() || b >= m.vertices.size() || c >= m.vertices.size()) continue;
            const float* p0 = m.vertices[a].pos;
            const float* p1 = m.vertices[b].pos;
            const float* p2 = m.vertices[c].pos;
            const float u[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]}, v[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
            const float n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
            const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            if (!(len > 1e-6f) || std::fabs(n[1]) < 0.85f * len) continue;
            const float l = (luma(m.vertices[a].rgba) + luma(m.vertices[b].rgba) + luma(m.vertices[c].rgba)) / 3.0f;
            hist[std::size_t(std::clamp(int(l / kTop * kBins), 0, kBins - 1))] += 0.5 * len;
            total += 0.5 * len;
        }
    }
    if (!(total > 0.0)) return 0.75f;
    double acc = 0.0;
    for (int b = 0; b < kBins; ++b) {
        acc += hist[std::size_t(b)];
        if (acc >= 0.85 * total) return std::clamp((float(b) + 0.5f) * kTop / kBins, 0.25f, 1.5f);
    }
    return 0.75f;
}

// view.h load_prepared_begin / load_prepared_step: load_prepared's state between its phases
struct View::LpJob {
    TrackPrep p;
    b3asset::GsMemory fill_gs;
    std::function<bool(std::size_t, b3asset::Texture&)> fill;
    std::function<void(b3view::Scene&)> wb_hi, wb_lo;
    b3live::FastClock::time_point lp0{}, lp1{}, lp2{}, lp3{}, lp4{};
    std::string w;
    // view.h lp_sliced / texq_step: the high textures made before build_scene, a slice a pass.
    struct TexQ {
        std::mutex mu;
        std::vector<int> state;
        std::vector<b3gfx::Device::PreparedTex> prep;
        std::vector<std::vector<std::pair<int, int>>> sizes;
        std::vector<std::vector<b3asset::Image>> raw;
        std::atomic<int> inflight{0};
        // PERF-LOAD: bytes of the jobs' results not taken yet (decoded levels / prepared copies), their peak, and the most
        // results waiting at once
        std::vector<std::size_t> bytes;
        std::size_t held = 0, peak = 0;
        int waiting = 0, peak_waiting = 0;
    };
    std::shared_ptr<TexQ> tq;
    bool tq_started = false, tq_done = false;
    std::size_t tq_submit = 0, tq_take = 0;
    b3live::FastClock::time_point tq_t0{};
    // view.h load_split_mode: the piece of the phase next (0 at each phase's start), the high scene's steps, the unit
    // boxes' place
    int sub = 0;
    bool hs_begun = false;
    b3view::SceneSteps hs;
    int bx_stage = 0;
    std::vector<std::pair<int, std::vector<int>>> bx_hi;
    std::size_t bx_at = 0;
    std::map<int, std::vector<int>>::const_iterator bx_lo{};
};

int View::load_texq_mode() {
    static const int m = [] { const char* e = std::getenv("B3NATIVE_LOAD_TEXQ"); return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0; }();
    return m;
}
int View::load_split_mode() {
    static const int m = [] { const char* e = std::getenv("B3NATIVE_LOAD_SPLIT"); return e && *e ? std::clamp(std::atoi(e), 0, 1) : 0; }();
    return m;
}
double View::load_split_ms() {
    static const double v = [] { const char* e = std::getenv("B3NATIVE_LOAD_SPLIT_MS"); const double x = e && *e ? std::atof(e) : 12.0; return x > 0 ? x : 12.0; }();
    return v;
}

// one slice of the high textures' making (true: all made; build_scene next).
bool View::texq_step(b3gfx::Device& dev, LpJob& J) {
    TrackPrep& p = J.p;
    const auto t0 = b3live::FastClock::now();
    static const double slice_ms = [] { const char* e = std::getenv("B3NATIVE_LOAD_TEXQ_MS"); const double v = e && *e ? std::atof(e) : 8.0; return v > 0 ? v : 8.0; }();
    auto& texs = p.mh.textures;
    const std::size_t n = texs.size();
    const auto wanted = [&](std::size_t i) {   // (build_scene's fill test, and no worker's copy from the decode)
        return J.fill && i < p.rasters.size() && !texs[i].levels.empty() && texs[i].levels[0].rgba.empty() &&
               !(i < p.ready.size() && p.ready[i].tex);
    };
    if (!J.tq_started) {
        J.tq_started = true;
        J.tq_t0 = t0;
        lp_texq_made = lp_texq_workers = lp_texq_here = lp_texq_passes = 0;
        lp_texq_ms_here = lp_texq_wall = lp_texq_longest = 0;
        if (p.ready.size() < n) p.ready.resize(n);
        J.tq = std::make_shared<LpJob::TexQ>();
        J.tq->state.assign(n, 0);
        J.tq->prep.resize(n);
        J.tq->sizes.resize(n);
        J.tq->raw.resize(n);
        J.tq->bytes.assign(n, 0);
    }
    ++lp_texq_passes;
    fastroute::Load* fast = load_texq_mode() >= 2 && lp_fast && lp_fast->pool && lp_fast->dev ? lp_fast.get() : nullptr;
    const std::shared_ptr<LpJob> keep = lp_job_;   // (the jobs keep the decode's files alive)
    const std::shared_ptr<LpJob::TexQ> tq = J.tq;
    // B3NATIVE_LOAD_TEXQ_HOLD=<k>, default 0 (as before: only running jobs count): at most k textures submitted and not
    // taken yet, so the workers cannot run far ahead of the uploads holding every result (the same textures, the same order)
    static const int hold = [] { const char* e = std::getenv("B3NATIVE_LOAD_TEXQ_HOLD"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    if (fast) {
        const int window = 2 * std::max(1, fast->pool->threads());
        while (J.tq_submit < n && tq->inflight.load() < window && (hold <= 0 || J.tq_submit - J.tq_take < std::size_t(hold))) {
            const std::size_t i = J.tq_submit++;
            if (!wanted(i)) continue;
            const std::size_t nlev = texs[i].levels.size(), at = p.rasters[i];
            const bool plain = texs[i].original.empty();
            { std::lock_guard<std::mutex> l(tq->mu); tq->state[i] = 1; }
            ++tq->inflight;
            const b3gfx::Device* d = fast->dev;
            fast->pool->submit([keep, tq, i, nlev, at, plain, d](fastroute::Scratch& s) {
                int st = 4;
                b3gfx::Device::PreparedTex t;
                std::vector<std::pair<int, int>> sz;
                std::vector<b3asset::Image> raw;
                try {
                    const std::vector<std::uint8_t>& file = keep->p.st;
                    b3asset::DecodedRaster r;
                    if (b3asset::decode_raster({file.data(), file.size()}, at, s.gs(), r, 0) && r.levels.size() == nlev) {
                        cmvis_texdump(r);
                        bool bc = false;
                        for (const auto& l : r.levels) bc = bc || l.bc != 0;
                        if (plain && !bc) {
                            std::vector<b3gfx::TextureLevel> lv;
                            for (const auto& l : r.levels) lv.push_back({l.w, l.h, l.rgba.data()});
                            t = d->prepare_texture(lv);
                            if (t) {
                                for (const auto& l : r.levels) sz.emplace_back(l.w, l.h);
                                st = 2;
                            }
                        } else {
                            raw = std::move(r.levels);
                            st = 3;
                        }
                    }
                } catch (...) {
                    t.reset(); sz.clear(); raw.clear(); st = 4;
                }
                std::size_t b = 0;
                if (t) for (const auto& w : sz) b += std::size_t(w.first) * std::size_t(w.second) * 4u;
                for (const auto& l : raw) b += l.rgba.size();
                {
                    std::lock_guard<std::mutex> l(tq->mu);
                    tq->bytes[i] = b;
                    tq->held += b;
                    tq->peak = std::max(tq->peak, tq->held);
                    tq->peak_waiting = std::max(tq->peak_waiting, ++tq->waiting);
                    tq->state[i] = st;
                    tq->prep[i] = std::move(t);
                    tq->sizes[i] = std::move(sz);
                    tq->raw[i] = std::move(raw);
                }
                --tq->inflight;
            });
        }
    }
    double here = 0;
    while (J.tq_take < n) {
        const std::size_t i = J.tq_take;
        if (fast && i >= J.tq_submit) break;   // (not submitted yet: the next pass)
        int st = 0;
        b3gfx::Device::PreparedTex t;
        std::vector<std::pair<int, int>> sz;
        std::vector<b3asset::Image> raw;
        {
            std::lock_guard<std::mutex> l(tq->mu);
            st = tq->state[i];
            if (st == 1) break;   // (its job not done: the loading screen drawn meanwhile)
            if (st >= 2) {
                tq->held -= tq->bytes[i];
                --tq->waiting;
            }
            t = std::move(tq->prep[i]);
            sz = std::move(tq->sizes[i]);
            raw = std::move(tq->raw[i]);
        }
        const auto ti = b3live::FastClock::now();
        auto& tx = texs[i];
        if (st == 2 && sz.size() == tx.levels.size()) {   // (a)
            for (std::size_t k = 0; k < tx.levels.size(); ++k) {
                tx.levels[k].w = sz[k].first;
                tx.levels[k].h = sz[k].second;
                std::vector<std::uint8_t>().swap(tx.levels[k].rgba);
            }
            p.ready[i].made = dev.create_prepared(t);
            t.reset();
            ++lp_texq_workers;
            ++lp_texq_made;
        } else if (st == 3 && raw.size() == tx.levels.size()) {   // (b)
            tx.levels = std::move(raw);
            p.ready[i].made = b3view::upload_texture(dev, tx.levels, tx.original);
            for (auto& l : tx.levels) std::vector<std::uint8_t>().swap(l.rgba);
            ++lp_texq_workers;
            ++lp_texq_made;
        } else if (wanted(i)) {   // (c)
            t.reset();
            if (J.fill(i, tx)) {
                p.ready[i].made = b3view::upload_texture(dev, tx.levels, tx.original);
                for (auto& l : tx.levels) std::vector<std::uint8_t>().swap(l.rgba);
                ++lp_texq_here;
                ++lp_texq_made;
            }
        }
        ++J.tq_take;
        here += std::chrono::duration<double, std::milli>(b3live::FastClock::now() - ti).count();
        if (std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count() >= slice_ms) break;
    }
    lp_texq_ms_here += here;
    const double pass = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count();
    lp_texq_longest = std::max(lp_texq_longest, pass);
    if (J.tq_take < n) return false;
    J.tq_done = true;
    lp_texq_peak_mb = double(tq->peak) / 1048576.0;
    lp_texq_peak_waiting = tq->peak_waiting;
    J.tq.reset();
    lp_texq_wall = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - J.tq_t0).count();
    return true;
}

bool View::load_prepared(b3gfx::Device& dev, TrackPrep&& p, std::string* why) {
    // the route's textures and buffers go up in one batch (Device::upload_batch), submitted as it fills and at the end
    struct Batch { b3gfx::Device& d; Batch(b3gfx::Device& x) : d(x) { d.upload_batch(true); } ~Batch() { d.upload_batch(false); } } batch(dev);
    lp_sliced = false;   // in one call (live.cpp's phased path sets it before load_prepared_begin)
    if (!load_prepared_begin(dev, std::move(p), why)) return false;
    for (;;) {
        const int r = load_prepared_step(dev, why);
        if (r != 0) return r > 0;
    }
}

bool View::load_prepared_begin(b3gfx::Device& dev, TrackPrep&& p_in, std::string* why) {
    (void)dev;
    loadarena::Scope arena(loadarena::kRoute);   // the route's GPU half (what view.clear frees) in the route arena
    rays_job.reset();   // (a build of the route before reads `hi`, replaced below)
    lp_job_.reset();
    lp_phase_ = 0;
    lp_phase_max_ms = 0;
    lp_phase_max = -1;
    lp_step_stats.clear();
    effects.preload_reset();   // (a slice-wise preload a failed load left off)
    auto J = std::make_shared<LpJob>();
    J->p = std::move(p_in);
    TrackPrep& p = J->p;
    route = p.route;
    const std::vector<std::uint8_t>& st = p.st;
    if (st.size() >= 0x60) { route_size = std::uint32_t(st.size()); std::int16_t n = 0; std::memcpy(&n, st.data() + 0x54, 2); route_units = n; }
    if (!p.ok) {
        if (why) *why = p.why;
        return false;
    }
    // with p.pieces each high texture is decoded from STATIC.DAT just before its upload and freed after it
    if (p.pieces) {
        LpJob* j = J.get();
        J->fill = [j](std::size_t i, b3asset::Texture& t) {
            const std::vector<std::uint8_t>& st = j->p.st;
            if (i >= j->p.rasters.size()) return false;
            b3asset::DecodedRaster r;
            if (!b3asset::decode_raster({st.data(), st.size()}, j->p.rasters[i], j->fill_gs, r, 0) || r.levels.size() != t.levels.size()) return false;
            cmvis_texdump(r);
            t.levels = std::move(r.levels);
            return true;
        };
    }
    // view.h wb_: with B3NATIVE_WORLD_BATCH on, the units' static items grouped and their ranges laid out per group
    // before each scene's index buffer is made
    wb_ = WorldBatch{};
    static const int wb_env = world_batch_mode();
    if (wb_env > 0) {
        J->wb_hi = [this](b3view::Scene& s) { wb_reorder(s, true); };
        J->wb_lo = [this](b3view::Scene& s) { wb_reorder(s, false); };
    }
    resb_hooks(J->wb_hi, J->wb_lo);   // its layout in place of WP-W's when on
    J->lp0 = b3live::FastClock::now();   // the phases' times (lp_ms)
    lp_job_ = std::move(J);
    lp_phase_ = 1;
    return true;
}

int View::load_prepared_step(b3gfx::Device& dev, std::string* why) {
    if (!lp_job_) return -1;
    loadarena::Scope arena(loadarena::kRoute);
    const auto ts = b3live::FastClock::now();
    const int phase = lp_phase_;
    lp_again_ = false;
    lp_step_name_ = nullptr;
    const int r = load_prepared_phase(dev, why);
    const double ms = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - ts).count();
    if (ms > lp_phase_max_ms) { lp_phase_max_ms = ms; lp_phase_max = phase; }
    if (lp_step_name_) {   // this pass's piece (view.h lp_step_stats)
        LpStepStat* s = nullptr;
        for (auto& x : lp_step_stats)
            if (x.phase == phase && std::strcmp(x.name, lp_step_name_) == 0) { s = &x; break; }
        if (!s) {
            lp_step_stats.push_back({});
            s = &lp_step_stats.back();
            s->phase = phase;
            s->name = lp_step_name_;
        }
        s->max_ms = std::max(s->max_ms, ms);
        s->sum_ms += ms;
        ++s->n;
    }
    if (r != 0) { lp_job_.reset(); lp_fast.reset(); lp_sliced = false; }
    else if (!lp_again_) ++lp_phase_;
    return r;
}

int View::load_prepared_phase(b3gfx::Device& dev, std::string* why) {
    LpJob& J = *lp_job_;
    TrackPrep& p = J.p;
    const std::vector<std::uint8_t>& st = p.st;
    const std::vector<std::uint8_t>& sm = p.sm;
    std::string& w = J.w;
    static const int wb_env = world_batch_mode();
    // view.h load_split_mode: a phase's piece done, the next one on the next pass (`name`: this pass's piece); off:
    // false, the next piece at once (the same code in the same order either way)
    const bool split = lp_split_on();
    const auto piece = [&](const char* name) {
        if (!split) return false;
        lp_step_name_ = name;
        lp_again_ = true;
        return true;
    };
    auto index = [this](const b3view::Scene& sc, std::map<int, std::vector<int>>* units, std::map<int, std::vector<int>>* inst,
                    std::map<int, std::vector<int>>* bd, std::vector<int>* always) {
        for (std::size_t i = 0; i < sc.model.draws.size(); ++i) {
            const std::string& p = sc.model.draws[i].part;
            int k = 0;
            if (std::sscanf(p.c_str(), "unit %d", &k) == 1) {
                if (p.find("instance") != std::string::npos) { if (inst) (*inst)[k].push_back(int(i)); }
                else if (units) (*units)[k].push_back(int(i));
            } else if (std::sscanf(p.c_str(), "backdrop+28 %d", &k) == 1) { if (bd) barrier[k].push_back(int(i)); }
            else if (std::sscanf(p.c_str(), "backdrop %d", &k) == 1) { if (bd) (*bd)[k].push_back(int(i)); }
            else if (always && p == "prop") always->push_back(int(i));
        }
    };
    switch (lp_phase_) {
    case 1:
    // B3NATIVE_LOAD_TEXQ: the textures first, a slice a pass (only when the load runs one phase a pass)
    if (lp_sliced && load_texq_mode() > 0 && !J.tq_done) {
        texq_step(dev, J);
        lp_again_ = true;   // (build_scene on the pass after the last slice)
        if (split) lp_step_name_ = "textures (LOAD_TEXQ slices)";
        return 0;
    }
    if (split) {   // build_scene a step a pass (b3view::build_scene_step: the same calls in the same order)
        if (!J.hs_begun) {
            J.hs_begun = true;
            b3view::build_scene_begin(J.hs, std::move(p.mh), true, hi, nullptr, J.fill, J.wb_hi, p.ready.empty() ? nullptr : &p.ready);
        }
        const int r = b3view::build_scene_step(dev, J.hs, hi, why, load_split_ms());
        lp_step_name_ = J.hs.last;
        if (r < 0) return -1;
        if (r == 0) { lp_again_ = true; return 0; }
        J.lp1 = b3live::FastClock::now();
        return 0;
    }
    if (!b3view::build_scene(dev, std::move(p.mh), true, hi, why, nullptr, J.fill, J.wb_hi, p.ready.empty() ? nullptr : &p.ready))
        return -1;
    J.lp1 = b3live::FastClock::now();
    return 0;
    case 2: {
    if (J.sub == 0) {
        if (!b3view::build_scene(dev, std::move(p.ml), true, lo, why, &hi, {}, J.wb_lo))
            return -1;
        J.lp2 = b3live::FastClock::now();
        const auto lp0 = J.lp0, lp1 = J.lp1, lp2 = J.lp2;
        lp_ms[0] = std::chrono::duration<double, std::milli>(lp1 - lp0).count();
        lp_ms[1] = std::chrono::duration<double, std::milli>(lp2 - lp1).count();
        std::vector<b3view::ReadyTexture>().swap(p.ready);
        if (wb_env > 0) wb_fill();
        b3asset::hd_trim();
        road_light = road_light_level(hi);   // SUN SHADOWS: the open road's vertex light on this route
        std::fprintf(stderr, "%s: open road vertex light %.3f (sun shadows' reference)\n", route.c_str(), double(road_light));
        J.sub = 1;
        if (piece("LOD scene + road light")) return 0;
    }
    if (J.sub == 1) {
        // render3's game model: track_item shading is in hi/lo (build_scene with prelit); the sky and the frame
        // parameters come from the route's ENVIRO.DAT, kept in their own scene so the unit indices above stay valid
        sky = b3view::Scene{};
        sky.prelit = true;
        sky.enviro = std::move(p.enviro);
        if (!(p.enviro_ok && b3view::add_enviro(dev, sky))) std::fprintf(stderr, "%s: no ENVIRO.DAT (no sky / fog)\n", route.c_str());
        blur_mask = b3gfx::kNone;
        {   // the radial blur's mask (CB3RadialBlur::Prepare 0x2FAD90 finds "radialblurmask" among the global textures)
            if (p.blur_ok) {   // (read and decoded in prepare_track)
                std::vector<b3gfx::TextureLevel> lv;
                for (const auto& l : p.blur_mask.levels) lv.push_back({l.w, l.h, l.rgba.data()});
                blur_mask = p.blur_ready ? dev.create_prepared(p.blur_ready) : dev.create_texture(lv);
            } else {
                std::fprintf(stderr, "radial blur: no radialblurmask in %s/DATA/GLOBAL.TXD (no boost blur)\n", game.c_str());
            }
        }
        J.sub = 2;
        if (piece("sky + blur mask")) return 0;
    }
    if (!sky.has_enviro) {}
    else if (std::string sw; !sun.load(dev, sky.enviro, route, p.flare, &sw) || !sw.empty())
        std::fprintf(stderr, "%s: %s\n", route.c_str(), sw.empty() ? "no sun corona (Prepare skips this route)" : sw.c_str());
    J.lp3 = b3live::FastClock::now();
    J.sub = 0;
    if (split) lp_step_name_ = "sun";
    return 0;
    }
    case 3: {
    if (J.sub == 0) {
        index(hi, &hi_unit, &hi_inst, &backdrop, &always);
        for (const auto& [g, items] : barrier) for (int k : items) hi.items[std::size_t(k)].post_fog = true;   // drawn after the fog
        std::map<int, int> tr_prop;
        for (const auto& [tr, idx] : hi.model.prop_transforms) tr_prop[tr] = int(idx);
        for (std::size_t i = 0; i < hi.model.draws.size(); ++i)
            if (const auto it = tr_prop.find(hi.model.draws[i].transform); it != tr_prop.end()) {
                prop_items[it->second].push_back(int(i));
                item_prop[int(i)] = it->second;
            }
        // the props and the units' instances (lamp posts, signs, gantries, barriers) cast a sun shadow while the row is
        // on (b3gfx's caster pass reads the mark only then)
        const auto mark = [&](int k) {   // (and its bounding radius round the origin, scaled by the model matrix's largest axis)
            if (k < 0 || std::size_t(k) >= hi.items.size()) return;
            b3gfx::DrawItem& it = hi.items[std::size_t(k)];
            it.sun_caster = true;
            const std::size_t d = std::size_t(k) - hi.item_base;
            if (std::size_t(k) < hi.item_base || d >= hi.model.draws.size()) return;
            const auto& r = hi.model.draws[d];
            float r2 = 0;
            for (std::uint32_t i = r.first_index; i < r.first_index + r.index_count && i < hi.model.indices.size(); ++i) {
                const std::uint32_t vi = hi.model.indices[i];
                if (vi >= hi.model.vertices.size()) continue;
                const float* p = hi.model.vertices[vi].pos;
                r2 = std::max(r2, p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
            }
            const float* M = it.model;
            float s2 = 0;
            for (int c = 0; c < 3; ++c) s2 = std::max(s2, M[4 * c] * M[4 * c] + M[4 * c + 1] * M[4 * c + 1] + M[4 * c + 2] * M[4 * c + 2]);
            it.sun_radius = std::sqrt(r2 * s2);
        };
        for (const auto& [k, placement] : item_prop) { (void)placement; mark(k); }
        for (const auto& [u, ks] : hi_inst) { (void)u; for (int k : ks) mark(k); }
        index(lo, &lo_unit, nullptr, nullptr, nullptr);
        resb_start();   // kinds, classes, the conflict analysis's thread
        // the units' water choice (high block +0x6E / +0x6F / +0x70) and the water objects' items (b3view::WaterTable)
        if (p.pieces) water.build(hi, std::move(p.water_units));
        else water.build(hi, st, sm);
        J.sub = 1;
        if (piece("indexes + prop shadows + water")) return 0;
    }
    if (J.sub == 1) {
        car_globals = b3view::CarGlobals{};
        b3view::upload_car_globals(dev, p.car_slots, p.car_slots_n, car_globals, p.slot_ready);   // (made ahead where not null)
        if (!p.global_ok || p.car_slots_n < 4) {
            w = p.car_why;
            std::fprintf(stderr, "cars: %s (slots 1-4 untextured)\n", w.c_str());
        }
        if (sky.has_enviro) b3view::set_car_environment(dev, sky.enviro, car_globals);
        J.sub = 2;
        if (piece("car globals")) return 0;
    }
    if (!p.bgd_ok) { crash_scene = b3view::CrashScene{}; w.clear(); }   // (load_crash_scene: no GAMEDATA.BGD)
    else if (!b3view::load_crash_scene(dev, p.bgd, p.global_txd, crash_scene, &w, p.crash_ready.empty() ? nullptr : &p.crash_ready) && !w.empty()) std::fprintf(stderr, "%s\n", w.c_str());
    J.lp4 = b3live::FastClock::now();
    J.sub = 0;
    if (split) lp_step_name_ = "crash objects";
    return 0;
    }
    case 4:
    if (!effects.load(dev, game, &w)) { std::fprintf(stderr, "effects: %s (none drawn)\n", w.c_str()); w = "\x01"; }
    if (split) lp_step_name_ = "effects (GLOBAL.TXD)";
    return 0;
    case 5: {
    if (J.sub == 0) {
        if (w != "\x01") {
            if (!split) effects.preload(dev);   // the effect and corona textures used before
            else if (!effects.preload_step(dev, load_split_ms())) {   // the same, a slice a pass
                lp_step_name_ = "effect textures (slices)";
                lp_again_ = true;
                return 0;
            }
        }
        J.sub = 1;
        if (piece("effect textures (slices)")) return 0;
    }
    if (J.sub == 1) {
        if (w != "\x01") view2_state.effects.load_shared(dev, effects);   // split screen: player 2's view
        night_fixtures_load();
        if (night_at_load() || night_env_set()) dev.prepare_scene_depth();   // a night race: its pipelines now
        dev.reserve_pool();   // FIRST-USE F8 (B3VITA_POOL_RESERVE_MB; default 0: nothing)
#if !defined(__vita__)
        {   // trackrays.h: the walls the orbit camera stops at, on a worker. The items' placements and kinds are copied
            // here; the worker reads only the model's vertices and indices, which stay as they are until clear()
            struct Src { float M[16]; std::uint32_t first, count; };
            std::vector<Src> src;
            for (const auto* m : {&hi_unit, &hi_inst})
                for (const auto& [u, v] : *m) {
                    if (skip_units.count(u)) continue;
                    for (int k : v) {
                        if (k < 0 || std::size_t(k) >= hi.items.size() || std::size_t(k) < hi.item_base) continue;
                        const b3gfx::DrawItem& it = hi.items[std::size_t(k)];
                        const std::size_t d = std::size_t(k) - hi.item_base;
                        if (it.blend != b3gfx::Blend::kOpaque || d >= hi.model.draws.size()) continue;   // see-through: not a wall
                        Src e;
                        std::memcpy(e.M, it.model, sizeof e.M);   // the placement (column-major; identity for the units' meshes)
                        e.first = hi.model.draws[d].first_index;
                        e.count = hi.model.draws[d].index_count;
                        src.push_back(e);
                    }
                }
            const b3asset::Model* model = &hi.model;
            rays_job.start([model, src = std::move(src)] {
                std::vector<TrackRays::Tri> out;
                for (const Src& e : src)
                    for (std::uint32_t i = e.first; i + 2 < e.first + e.count && i + 2 < model->indices.size(); i += 3) {
                        TrackRays::Tri t;
                        bool ok = true;
                        for (int c = 0; c < 3 && ok; ++c) {
                            const std::uint32_t vi = model->indices[i + std::uint32_t(c)];
                            if (vi >= model->vertices.size()) { ok = false; break; }
                            const float* q = model->vertices[vi].pos;
                            for (int a = 0; a < 3; ++a) t.v[3 * c + a] = e.M[a] * q[0] + e.M[4 + a] * q[1] + e.M[8 + a] * q[2] + e.M[12 + a];
                        }
                        if (ok && TrackRays::keep(t.v)) out.push_back(t);
                    }
                return out;
            });
        }
        if (!keep_model_cpu()) rays_job.get();   // the walls built first
#endif
        resb_join();   // the conflict analysis done before the model's CPU copy goes
        J.sub = 2;
        if (piece("shared effects + night fixtures + pool")) return 0;
    }
    if (!keep_model_cpu()) {   // mac5's unit boxes read the vertices: made now, not at the first whole-track frame
        if (!split) build_track_boxes();
        else if (J.sub == 2) {   // the units' boxes a slice a pass, then the props' (g20_build) a pass
            const char* name = J.bx_stage == 3 ? "prop boxes (GPU-20)" : "unit boxes (slices)";
            if (!track_boxes_step(J, load_split_ms())) {
                lp_step_name_ = name;
                lp_again_ = true;
                return 0;
            }
            J.sub = 3;
            if (piece(name)) return 0;
        }
#if !defined(__vita__)
        env_boxes_fill();   // reflect-tunnel's boxes too (the PC's world env map; none on the Vita)
#endif
        for (b3view::Scene* s : {&hi, &lo, &sky}) release_model_cpu(s->model);
    }
    const auto lp2 = J.lp2, lp3 = J.lp3, lp4 = J.lp4;
    lp_ms[2] = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - lp2).count();
    lp_ms[5] = std::chrono::duration<double, std::milli>(lp3 - lp2).count();
    lp_ms[6] = std::chrono::duration<double, std::milli>(lp4 - lp3).count();
    lp_ms[7] = lp_ms[2] - lp_ms[5] - lp_ms[6];
    if (split) lp_step_name_ = "CPU copies freed";
    return 1;
    }
    }
    (void)st; (void)sm;
    return -1;
}

void View::car_frame(b3gfx::FrameParams& fp) const {
    std::memcpy(fp.sun_colour, car_globals.sun_colour, sizeof fp.sun_colour);
    fp.car_look = carlook::current();   // the enhanced look, live-tunable (carlookpanel.h)
}

// surface (docs/remaster-features.md; off by default): GRAPHICS > SURFACE DETAIL (relief 3, sheen 0.35) and AMBIENT
// OCCLUSION (0.8 at 1.2 m), or by environment, which then wins over both rows
static bool surface_env_set() {
    for (const char* n : {"B3_SURFACE", "B3_SURFACE_RELIEF", "B3_SURFACE_SHEEN", "B3_SURFACE_AO", "B3_SURFACE_DEBUG"})
        if (const char* e = std::getenv(n); e && *e) return true;
    return false;
}
static b3gfx::FrameParams::Surface surface_from_env() {
    b3gfx::FrameParams::Surface s;
    auto num = [](const char* n, float& v) { if (const char* e = std::getenv(n); e && *e) v = float(std::atof(e)); };
    if (const char* e = std::getenv("B3_SURFACE"); e && *e && *e != '0') { s.relief = 3.0f; s.sheen = 0.35f; s.ao = 0.8f; }
    num("B3_SURFACE_RELIEF", s.relief);
    num("B3_SURFACE_SHEEN", s.sheen);
    num("B3_SURFACE_AO", s.ao);
    num("B3_SURFACE_AO_RADIUS", s.ao_radius);
    num("B3_SURFACE_FADE", s.fade);
    num("B3_SURFACE_SKY", s.sky);
    num("B3_SURFACE_GRAZING", s.grazing);
    if (const char* e = std::getenv("B3_SURFACE_DEBUG"); e && *e && *e != '0') s.debug = true;
    return s;
}

void moon_direction(const float to_sun[3], float out[3]) {
    const float h = std::sqrt(to_sun[0] * to_sun[0] + to_sun[2] * to_sun[2]);
    const float ax = h > 1e-4f ? to_sun[0] / h : 0.0f, az = h > 1e-4f ? to_sun[2] / h : 1.0f;
    const float lo = 10.0f * 3.14159265f / 180.0f, hi = 20.0f * 3.14159265f / 180.0f;
    const float el = std::clamp(std::atan2(to_sun[1], h), lo, hi);
    out[0] = std::cos(el) * ax;
    out[1] = std::sin(el);
    out[2] = std::cos(el) * az;
}

// a lamp per car at its nose (the shadow box's front, `spot[7]` m above the ground the car stands on, along the car's
// own axes, so a car in the air keeps its beam), the beam along the car's forward axis dipped `spot[6]` degrees
void View::night_lamps(const Frame& f, b3gfx::FrameParams& fp) const {
    b3gfx::FrameParams::Night& n = fp.night;
    n.lamps = 0;
    n.spot = night.lights > 0;
    for (int k = 0; k < 3; ++k) n.lamp_colour[k] = night.lamp[k];
    const float d2r = 3.14159265f / 180.0f;
    n.spot_shape[0] = std::cos(std::clamp(night.spot[0], 1.0f, 80.0f) * d2r);
    n.spot_shape[1] = std::cos(std::clamp(night.spot[1], night.spot[0] + 0.5f, 85.0f) * d2r);
    n.spot_shape[2] = std::max(night.spot[2], 1.0f);
    n.spot_shape[3] = std::max(night.spot[3], 0.0f);
    n.spot_range[0] = std::max(night.spot[4], 1.0f);
    n.spot_range[1] = std::max(night.spot[5], n.spot_range[0] + 1.0f);
    n.spot_core[0] = std::cos(std::clamp(night.spot[8], 0.5f, 60.0f) * d2r);
    n.spot_core[1] = std::cos(std::clamp(night.spot[9], night.spot[8] + 0.5f, 70.0f) * d2r);
    n.spot_core[2] = std::max(night.spot[10], 0.0f);
    if (!n.spot) return;
    struct Cand { float pos[3], dir[3], gain, key; };
    std::vector<Cand> cand;
    const float* eye = f.cam.m.r[3];
    const float dip = night.spot[6] * d2r, height = night.spot[7];
    const float reach = n.spot_range[1], wide = reach * std::tan(std::clamp(night.spot[1], 1.0f, 85.0f) * d2r);
    const float* vp = fp.view_proj;
    auto clip = [&](const float p[3], float c[4]) {
        for (int r = 0; r < 4; ++r) c[r] = vp[r] * p[0] + vp[4 + r] * p[1] + vp[8 + r] * p[2] + vp[12 + r];
    };
    for (std::size_t i = 0; i < f.vehicles.size(); ++i) {
        const Vehicle& v = f.vehicles[i];
        if (v.kind == VehicleKind::kCrashed) continue;
        if (v.kind == VehicleKind::kTraffic && !(v.shadow.cast || v.corona.submit)) continue;
        const float gain = v.kind == VehicleKind::kTraffic ? traffic_fade(v, f.fx.now, eye) : 1.0f;
        if (!(gain > 0.01f)) continue;
        const Vehicle::Shadow& s = v.shadow;
        const float* rt = s.ess.r[0];
        const float* up = s.ess.r[1];
        const float* at = s.ess.r[2];
        const float front = s.sup[2] > 0.5f ? s.sup[2] : 2.0f;
        const float lift = height - (s.radius > 0.05f ? s.radius : 0.33f);   // the origin sits about a wheel radius up
        Cand c{};
        float dl = 0;
        for (int k = 0; k < 3; ++k) {
            c.pos[k] = s.ess.r[3][k] + at[k] * front + up[k] * lift;
            c.dir[k] = at[k] * std::cos(dip) - up[k] * std::sin(dip);
            dl += c.dir[k] * c.dir[k];
        }
        if (!(dl > 1e-6f)) continue;
        dl = std::sqrt(dl);
        for (float& x : c.dir) x /= dl;
        const float de = std::sqrt((c.pos[0] - eye[0]) * (c.pos[0] - eye[0]) + (c.pos[1] - eye[1]) * (c.pos[1] - eye[1]) +
                                   (c.pos[2] - eye[2]) * (c.pos[2] - eye[2]));
        if (!(de < 150.0f)) continue;
        // the hull: the lamp and the four corners of the square around the cone's far end
        float pts[5][3];
        for (int k = 0; k < 3; ++k) pts[0][k] = c.pos[k];
        for (int q = 0; q < 4; ++q) {
            const float sx = (q & 1) ? 1.0f : -1.0f, sy = (q & 2) ? 1.0f : -1.0f;
            for (int k = 0; k < 3; ++k) pts[1 + q][k] = c.pos[k] + c.dir[k] * reach + (rt[k] * sx + up[k] * sy) * wide;
        }
        int out_mask = 0x3F;
        for (const auto& p : pts) {
            float cl[4];
            clip(p, cl);
            int m = 0;
            if (cl[0] < -cl[3]) m |= 1;
            if (cl[0] > cl[3]) m |= 2;
            if (cl[1] < -cl[3]) m |= 4;
            if (cl[1] > cl[3]) m |= 8;
            if (cl[2] > cl[3]) m |= 16;   // reverse-Z: nearer than the near plane
            if (cl[3] <= 0) m |= 32;      // behind the eye
            out_mask &= m;
        }
        if (out_mask) continue;
        c.gain = gain * (v.player >= 0 ? kPlayerBeamGain : 1.0f);   // the players' own cars a little brighter
        c.key = (v.player >= 0 ? 0.0f : 1000.0f) + de;
        cand.push_back(c);
    }
    std::sort(cand.begin(), cand.end(), [](const Cand& a, const Cand& b) { return a.key < b.key; });
    const int cap = std::min({night.lights, int(b3gfx::FrameParams::Night::kMaxLamps), int(cand.size())});
    for (int k = 0; k < cap; ++k) {
        b3gfx::FrameParams::Night::Lamp& l = n.lamp[k];
        std::memcpy(l.pos, cand[std::size_t(k)].pos, sizeof l.pos);
        std::memcpy(l.dir, cand[std::size_t(k)].dir, sizeof l.dir);
        l.gain = cand[std::size_t(k)].gain;
    }
    n.lamps = cap;
}

static std::string route_region(const std::string& route) {
    std::string r = route;
    while (!r.empty() && (r.back() == '/' || r.back() == '\\')) r.pop_back();
    const std::size_t a = r.find_last_of("/\\");
    if (a == std::string::npos) return {};
    const std::string parent = r.substr(0, a);
    const std::size_t b = parent.find_last_of("/\\");
    return b == std::string::npos ? parent : parent.substr(b + 1);
}

// street lights: the lamp textures per region, from $B3_NIGHT_LAMPSCAN's list, a census of every route's textures (the
// tall, thin x / z groups of each texture) and checked by eye in day views of each
//   kPost  the whole lamp post (pole, arm and head) in one texture, or a head with its own texture
//   kHead  a shared post atlas
struct NightLampName {
    const char* name;
    int tint;
    enum Kind { kPost, kHead } kind = kPost;
    float uv[4] = {0, 0, 1, 1};
};
static const std::vector<NightLampName>& night_lamp_names(const std::string& region) {
    using K = NightLampName;
    static const float kCobra[4] = {0.0f, 0.72f, 0.4f, 1.0f};   // the post atlas' cobra head
    static const float kHkLens[4] = {0.0f, 0.45f, 0.13f, 0.9f};  // HK_post: the lens strip
    auto head = [](const char* n, int tint, const float* r) { K k{n, tint, K::kHead}; std::memcpy(k.uv, r, sizeof k.uv); return k; };
    static const float kWhole[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    static const float kHkPanel[4] = {0.25f, 0.68f, 0.75f, 0.93f};   // HK_Tunnel01: the lit panel under the grille
    static const float kTopStrip[4] = {0.0f, 0.0f, 1.0f, 0.12f};     // WF_illumnated1: the strip light (the rest a sign)
    static const float kDStrip[4] = {0.0f, 0.0f, 1.0f, 0.2f};        // ATB_Tunnel_DLight: the strip light
    static const std::map<std::string, std::vector<NightLampName>> names = {
        {"AS", {{"HK_Spotlight", 1}, {"HK_DockLite", 1}, head("HK_post", 0, kHkLens), head("bk_post", 0, kCobra),
                {"bk_riverlamps", 1}, {"KS_lamppost", 0, K::kPost, {0.25f, 0.0f, 0.5f, 1.0f}},
                head("HK_INS_LightRig", 2, kWhole), head("HK_Tunnel01", 2, kHkPanel)}},
        {"EU", {{"light", 1}, {"walllamp", 1}, {"lamppost", 1}, {"riverside_lamppost", 1}, {"ATB_Lamp", 0}, {"ATB_LampostG", 0},
                {"ATB_Lamp_Toll", 0}, {"R_Triplelampost", 0}, {"pole", 0}, {"VYD_FancyLampost", 1}, head("VYD_Post", 0, kCobra),
                head("ATB_Tunnel_Light", 2, kWhole), head("ATB_Tunnel_DLight", 2, kDStrip)}},
        {"US", {{"Chgo_GrnLpst_03", 0}, {"Chgo_GrnLpst_New", 0}, {"Chgo_OrnateLamp", 1}, {"GL_streetlight2", 0},
                {"WF_OrnateLamp1", 1}, {"WF_LAMP_Post", 0},
                // (not WF_gaslamp1-5 / 2b / OLD1, WF_Glamp1 / 1b: despite the names, building facades of the Gaslamp
                // quarter -- their windows are '%' fixtures)
                {"WF_Cparklight2", 0}, {"WF_trampost", 1}, head("CTY_Post", 0, kCobra),
                head("CST_trafPost", 0, kCobra), head("Chgo_TunLght", 2, kWhole), head("WF_illumnated1", 2, kTopStrip)}},
    };
    static const std::vector<NightLampName> none;
    const auto it = names.find(region);
    return it == names.end() ? none : it->second;
}

// The lamps: the triangles of a listed texture (instanced ones through their placement; kHead: those in its UV rect),
// grouped by 1.5 m cells over x / z (neighbouring cells joined)
void View::night_street_load() const {
    night_streets_loaded = true;
    night_board_load();
    night_glow_load();
    night_lamps_build(false, night_streets);
}

// The lamps of the region's table into `night_streets_out` (fittings_only: the tunnel and underpass fittings, tint 2:
// TUNNEL LIGHTS by day)
void View::night_lamps_build(bool fittings_only, std::vector<NightStreet>& night_streets_out) const {
    std::vector<NightStreet>& night_streets = night_streets_out;
    night_streets.clear();
    std::vector<NightLampName> list = night_lamp_names(route_region(route));
    if (fittings_only) list.erase(std::remove_if(list.begin(), list.end(), [](const NightLampName& l) { return l.tint != 2; }), list.end());
    if (list.empty()) return;
    const auto t0 = b3live::FastClock::now();
    const b3asset::Model& m = hi.model;
    constexpr float kCell = 1.5f;
    struct Cell { float lo[3], hi[3], top[3]; int tint; int kind; bool used; };
    using Key = std::pair<int, int>;
    std::map<Key, Cell> cells;
    std::map<Key, float> ground;   // the lowest listed point per cell (lamp and post triangles alike)
    std::vector<std::array<float, 3>> pts;   // (for the arm's tip: every lamp vertex, by cell)
    std::map<Key, std::vector<std::uint32_t>> cell_pts;
    for (const b3asset::DrawRange& d : m.draws) {
        if (d.texture < 0 || std::size_t(d.texture) >= m.textures.size()) continue;
        const std::string& name = m.textures[std::size_t(d.texture)].name;
        const NightLampName* l = nullptr;
        for (const NightLampName& e : list) if (name == e.name) l = &e;
        if (!l) continue;
        const float* T = d.transform >= 0 && std::size_t(d.transform) < m.transforms.size() ? m.transforms[std::size_t(d.transform)].data() : nullptr;
        for (std::uint32_t i = d.first_index; i + 2 < d.first_index + d.index_count && i + 2 < m.indices.size(); i += 3) {
            float w[3][3], u = 0, v = 0;
            for (int c = 0; c < 3; ++c) {
                const b3asset::Vertex& vx = m.vertices[m.indices[i + std::uint32_t(c)]];
                const float* p = vx.pos;
                for (int k = 0; k < 3; ++k) w[c][k] = T ? T[k] * p[0] + T[4 + k] * p[1] + T[8 + k] * p[2] + T[12 + k] : p[k];
                u += vx.uv[0] / 3.0f;
                v += vx.uv[1] / 3.0f;
            }
            u -= std::floor(u);
            v -= std::floor(v);
            const bool lamp = u >= l->uv[0] && u <= l->uv[2] && v >= l->uv[1] && v <= l->uv[3];
            for (int c = 0; c < 3; ++c) {
                const Key key{int(std::floor(w[c][0] / kCell)), int(std::floor(w[c][2] / kCell))};
                auto g = ground.find(key);
                if (g == ground.end()) ground[key] = w[c][1];
                else g->second = std::min(g->second, w[c][1]);
                if (!lamp) continue;
                auto it = cells.find(key);
                if (it == cells.end()) {
                    Cell nc{};
                    for (int k = 0; k < 3; ++k) nc.lo[k] = nc.hi[k] = nc.top[k] = w[c][k];
                    nc.tint = l->tint;
                    nc.kind = l->kind;
                    it = cells.emplace(key, nc).first;
                } else {
                    Cell& cc = it->second;
                    for (int k = 0; k < 3; ++k) { cc.lo[k] = std::min(cc.lo[k], w[c][k]); cc.hi[k] = std::max(cc.hi[k], w[c][k]); }
                    if (w[c][1] > cc.top[1]) { std::memcpy(cc.top, w[c], sizeof cc.top); cc.tint = l->tint; cc.kind = l->kind; }
                }
                cell_pts[key].push_back(std::uint32_t(pts.size()));
                pts.push_back({w[c][0], w[c][1], w[c][2]});
            }
        }
    }
    static const float kTint[3][3] = {{1.0f, 0.62f, 0.30f}, {1.0f, 0.86f, 0.66f}, {0.85f, 0.93f, 1.0f}};
    for (auto& [key, c] : cells) {
        if (c.used) continue;
        // join neighbouring cells (flood fill): the group's bounds, its highest point, its cells
        std::vector<Key> stack{key}, group;
        c.used = true;
        Cell g = c;
        while (!stack.empty()) {
            const Key k = stack.back();
            stack.pop_back();
            group.push_back(k);
            const Cell& q = cells[k];
            for (int j = 0; j < 3; ++j) { g.lo[j] = std::min(g.lo[j], q.lo[j]); g.hi[j] = std::max(g.hi[j], q.hi[j]); }
            if (q.top[1] > g.top[1]) { std::memcpy(g.top, q.top, sizeof g.top); g.tint = q.tint; g.kind = q.kind; }
            for (int dx = -1; dx <= 1; ++dx)
                for (int dz = -1; dz <= 1; ++dz) {
                    auto it = cells.find({k.first + dx, k.second + dz});
                    if (it == cells.end() || it->second.used) continue;
                    it->second.used = true;
                    stack.push_back(it->first);
                }
        }
        float pos[3];
        float base[2] = {0, 0};
        bool arm = false;
        if (g.kind == NightLampName::kHead) {   // the head: its centre over x / z
            pos[0] = 0.5f * (g.lo[0] + g.hi[0]);
            pos[1] = g.lo[1] - 0.1f;
            pos[2] = 0.5f * (g.lo[2] + g.hi[2]);
            base[0] = pos[0];
            base[1] = pos[2];
        } else {
            // the post: its base is the x / z of its lowest point (the pole's foot; for an arm in a group of its own,
            // where it leaves the pole); its tip the point of its upper half furthest out from the base.
            float low = 1e30f;
            for (const Key& k : group)
                for (std::uint32_t pi : cell_pts[k])
                    if (pts[pi][1] < low) { low = pts[pi][1]; base[0] = pts[pi][0]; base[1] = pts[pi][2]; }
            const float mid = 0.5f * (g.lo[1] + g.hi[1]);
            float best = -1.0f, tip[3] = {g.top[0], g.top[1], g.top[2]};
            for (const Key& k : group)
                for (std::uint32_t pi : cell_pts[k]) {
                    const auto& p = pts[pi];
                    if (p[1] < mid) continue;
                    const float h = (p[0] - base[0]) * (p[0] - base[0]) + (p[2] - base[1]) * (p[2] - base[1]);
                    if (h > best + 0.01f) { best = h; tip[0] = p[0]; tip[1] = p[1]; tip[2] = p[2]; }
                }
            if (best >= 1.0f) {
                arm = true;
                // the lens's bottom: the lowest point within 1.2 m of the tip; its centre: the mean x / z of the head's
                // underside (the points within 2 m of the tip and 0.4 m of that bottom)
                float lens = 1e30f, sx = 0, sz = 0;
                int nn = 0;
                for (const Key& k : group)
                    for (std::uint32_t pi : cell_pts[k]) {
                        const auto& p = pts[pi];
                        if ((p[0] - tip[0]) * (p[0] - tip[0]) + (p[2] - tip[2]) * (p[2] - tip[2]) <= 1.44f && p[1] >= mid) lens = std::min(lens, p[1]);
                    }
                for (const Key& k : group)
                    for (std::uint32_t pi : cell_pts[k]) {
                        const auto& p = pts[pi];
                        if ((p[0] - tip[0]) * (p[0] - tip[0]) + (p[2] - tip[2]) * (p[2] - tip[2]) > 4.0f || p[1] > lens + 0.4f || p[1] < lens - 0.01f) continue;
                        sx += p[0]; sz += p[2]; ++nn;
                    }
                pos[0] = nn ? sx / float(nn) : tip[0];
                pos[1] = (nn ? lens : tip[1]) - 0.1f;
                pos[2] = nn ? sz / float(nn) : tip[2];
            } else {
                std::memcpy(pos, g.top, sizeof pos);
                pos[1] -= 0.3f;
            }
        }
        // the foot: the lowest listed point within 9 m (a cobra head hangs 4-7 m out from its pole)
        float foot = pos[1] - 6.0f, lowest = 1e30f;
        const int cx = int(std::floor(pos[0] / kCell)), cz = int(std::floor(pos[2] / kCell));
        for (int dx = -6; dx <= 6; ++dx)
            for (int dz = -6; dz <= 6; ++dz) {
                auto it = ground.find({cx + dx, cz + dz});
                if (it != ground.end()) lowest = std::min(lowest, it->second);
            }
        if (lowest < pos[1] - 2.0f) foot = lowest;
        NightStreet l{};
        std::memcpy(l.pos, pos, sizeof l.pos);
        std::memcpy(l.colour, kTint[std::clamp(g.tint, 0, 2)], sizeof l.colour);
        l.height = pos[1] - foot;
        l.extent = g.hi[1] - g.lo[1];
        l.base[0] = base[0];
        l.base[1] = base[1];
        l.arm = arm;
        l.kind = std::uint8_t(g.kind);
        bool merged = false;
        for (NightStreet& o : night_streets) {
            const float dx = o.pos[0] - l.pos[0], dy = o.pos[1] - l.pos[1], dz = o.pos[2] - l.pos[2];
            if (dx * dx + dy * dy + dz * dz < 1.5f * 1.5f) {   // (3.5 m merged facing posts' arm tips)
                if (l.pos[1] > o.pos[1]) o = l;
                merged = true;
                break;
            }
        }
        if (!merged) night_streets.push_back(l);
    }
    // an arm lamp whose pole and arm fall in two groups (the arm's cells not next to the pole's) gave two lamps: the
    // pole's at its top (the bend) and the arm's at the head.
    {
        std::vector<bool> drop(night_streets.size(), false);
        // a straight-post lamp (a pole top, a bend) where an arm lamp's group starts (its base within 2.5 m across, 4 m
        // in height) is that arm's pole: one light per fitting, at the arm's lens
        for (std::size_t i = 0; i < night_streets.size(); ++i) {
            const NightStreet& a = night_streets[i];
            if (a.arm) continue;
            for (const NightStreet& b : night_streets) {
                if (!b.arm) continue;
                const float dx = a.pos[0] - b.base[0], dz = a.pos[2] - b.base[1];
                if (dx * dx + dz * dz < 6.25f && std::fabs(a.pos[1] - b.pos[1]) < 4.0f) { drop[i] = true; break; }
            }
        }
        // a sodium street post's top (a pole top or the bend of an L-post) with an arm's lens 2-12 m out at its height
        // (3 m)
        for (std::size_t i = 0; i < night_streets.size(); ++i) {
            const NightStreet& a = night_streets[i];
            if (a.arm || a.kind != NightLampName::kPost || a.colour[1] >= 0.7f) continue;
            for (const NightStreet& b : night_streets) {
                if (!b.arm) continue;
                const float dx = a.pos[0] - b.pos[0], dz = a.pos[2] - b.pos[2], d2 = dx * dx + dz * dz;
                if (d2 >= 4.0f && d2 <= 144.0f && std::fabs(a.pos[1] - b.pos[1]) < 3.0f) { drop[i] = true; break; }
            }
        }
        for (std::size_t i = 0; i < night_streets.size(); ++i) {
            const NightStreet& a = night_streets[i];
            if (a.extent < 3.0f) continue;
            for (std::size_t j = 0; j < night_streets.size(); ++j) {
                const NightStreet& b = night_streets[j];
                if (j == i || b.extent >= 3.0f) continue;
                const float dx = a.pos[0] - b.pos[0], dz = a.pos[2] - b.pos[2];
                if (dx * dx + dz * dz < 144.0f && std::fabs(a.pos[1] - b.pos[1]) < 2.5f) { drop[i] = true; break; }
            }
        }
        std::size_t k = 0;
        for (std::size_t i = 0; i < night_streets.size(); ++i)
            if (!drop[i]) night_streets[k++] = night_streets[i];
        night_streets.resize(k);
    }
    const double ms = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count();
    std::fprintf(stderr, "[b3night] %s %s: %zu lamps (%zu cells), %.1f ms\n", fittings_only ? "tunnel lights" : "street lights", route.c_str(),
                 night_streets.size(), cells.size(), ms);
    if (const char* e = std::getenv("B3_NIGHT_LAMPLIST"); e && *e && *e != '0')   // (every lamp)
        for (const NightStreet& l : night_streets)
            std::fprintf(stderr, "[b3night] lamp %.1f %.1f %.1f height %.1f extent %.1f tint %s base %.1f %.1f %s\n", double(l.pos[0]),
                         double(l.pos[1]), double(l.pos[2]), double(l.height), double(l.extent),
                         l.colour[1] < 0.7f ? "sodium" : l.colour[2] > 0.9f ? "cool" : "white", double(l.base[0]), double(l.base[1]), l.kind == NightLampName::kHead ? "head" : l.arm ? "arm" : "post");
}

// Per frame: the nearest lamps within 120 m whose pool (a sphere of the fade's reach under the lamp) is not wholly
// outside the view, at most `cap`.
void View::night_street_frame(const Frame& f, b3gfx::FrameParams& fp) const {
    b3gfx::FrameParams::Night& n = fp.night;
    n.streets = 0;
    const float d2r = 3.14159265f / 180.0f;
    const float* sh = night.street_shape;
    n.street_shape[0] = std::cos(std::clamp(sh[0], 1.0f, 89.0f) * d2r);
    n.street_shape[1] = std::cos(std::clamp(sh[1], sh[0] + 0.5f, 89.5f) * d2r);
    n.street_shape[2] = std::max(sh[2], 0.5f);
    n.street_shape[3] = std::max(sh[3], 0.0f);
    n.street_range[0] = std::max(sh[4], 1.0f);
    n.street_range[1] = std::max(sh[5], n.street_range[0] + 1.0f);
    const int full_cap = night.street >= 0 ? night.street : (night.lights >= 8 ? 32 : night.lights >= 4 ? 8 : 0);
    const int cap = std::min(f.split && night.street < 0 ? full_cap / 2 : full_cap, int(b3gfx::FrameParams::Night::kMaxStreet));
    if (cap <= 0 || !n.spot) return;
    if (!night_streets_loaded) night_street_load();
    if (night_streets.empty()) return;
    const float* eye = f.cam.m.r[3];
    const float* vp = fp.view_proj;
    constexpr float kFar = 120.0f;
    constexpr int kRankFade = 8;   // the last 8 of 32 slots fade out by rank (MEDIUM's 8: the last 2)
    std::vector<std::pair<float, int>> cand;
    for (std::size_t i = 0; i < night_streets.size(); ++i) {
        const float* p = night_streets[i].pos;
        const float d2 = (p[0] - eye[0]) * (p[0] - eye[0]) + (p[1] - eye[1]) * (p[1] - eye[1]) + (p[2] - eye[2]) * (p[2] - eye[2]);
        if (d2 > kFar * kFar) continue;
        // the pool's sphere (centre half its reach below the lamp) against the frustum's side planes (clip space)
        const float r = n.street_range[1] * night_street_scale(night_streets[i].height);
        const float c[3] = {p[0], p[1] - 0.5f * r, p[2]};
        float cl[4];
        for (int k = 0; k < 4; ++k) cl[k] = vp[k] * c[0] + vp[4 + k] * c[1] + vp[8 + k] * c[2] + vp[12 + k];
        const float rr = r * 1.2f;
        if (cl[3] < -rr || cl[0] < -cl[3] - rr * 2.0f || cl[0] > cl[3] + rr * 2.0f || cl[1] < -cl[3] - rr * 2.0f || cl[1] > cl[3] + rr * 2.0f) continue;
        cand.emplace_back(d2, int(i));
    }
    std::sort(cand.begin(), cand.end());
    const int k = std::min(cap, int(cand.size()));
    const float cut = int(cand.size()) > cap ? std::sqrt(cand[std::size_t(cap)].first) : kFar;
    for (int i = 0; i < k; ++i) {
        const NightStreet& l = night_streets[std::size_t(cand[std::size_t(i)].second)];
        b3gfx::FrameParams::Night::Street& s = n.street[i];
        std::memcpy(s.pos, l.pos, sizeof l.pos);
        std::memcpy(s.colour, l.colour, sizeof l.colour);
        const float d = std::sqrt(cand[std::size_t(i)].first), u = std::clamp((d - 0.8f * cut) / (0.2f * cut), 0.0f, 1.0f);
        // and by rank over the last kRankFade slots: a lamp turning into the view nearer than the rest shifts every
        // rank by one, so the lamp leaving the cap was already at 0 and the ones before it step by 1 / kRankFade
        const int fade = std::min(kRankFade, cap / 4);
        const float rk = fade > 0 ? std::clamp(float(cap - 1 - i) / float(fade), 0.0f, 1.0f) : 1.0f;
        s.gain = (1.0f - u * u * (3.0f - 2.0f * u)) * rk * std::clamp(0.35f + l.height / 20.0f, 0.6f, 1.0f);
        s.scale = night_street_scale(l.height);
    }
    n.streets = k;
}

static bool night_led_family(const std::string& entry, const std::string& name) {
    return entry.size() > 2 && entry[entry.size() - 1] == '!' && entry[entry.size() - 2] == '*' &&
           name.compare(0, entry.size() - 2, entry, 0, entry.size() - 2) == 0;
}

// TUNNEL LIGHTS: the textures of tunnel and underpass light fittings per region (the lamp table's tint-2 entries and
// the fittings that only glow: wall and roof lamps without a pool of their own)
static bool night_tunnel_fitting(const std::string& region, const std::string& name) {
    static const std::map<std::string, std::vector<std::string>> extra = {
        {"AS", {"HK_INS_LightRigTop", "HK_Tunnel03"}},   // (HK_Tunnel03's roof strip, by its glow mask)
        {"EU", {"ATB_TunnelB", "ATB_TunnelRnd", "R_tunnel_A", "ATB_LightDecals"}},
        {"US", {"GL_tunnel_light"}},
    };
    for (const NightLampName& l : night_lamp_names(region))
        if (l.tint == 2 && name == l.name) return true;
    const auto it = extra.find(region);
    if (it != extra.end())
        for (const std::string& e : it->second)
            if (e == name) return true;
    return false;
}

static const std::vector<std::string>& night_fixture_names(const std::string& region);

// the billboards lit by floodlights (the region's '+' fixture names).
void View::night_board_load() const {
    night_boards.clear();
    std::vector<std::string> names;
    for (const std::string& l : night_fixture_names(route_region(route)))
        if (!l.empty() && l.back() == '+') names.push_back(l.substr(0, l.size() - 1));
    if (names.empty()) return;
    const b3asset::Model& m = hi.model;
    struct Tri { float v[3][3]; float n[3]; float area; float lo[3], hi[3]; };
    std::vector<Tri> all;
    for (const b3asset::DrawRange& d : m.draws) {
        if (d.texture < 0 || std::size_t(d.texture) >= m.textures.size()) continue;
        if (std::find(names.begin(), names.end(), m.textures[std::size_t(d.texture)].name) == names.end()) continue;
        const float* T = d.transform >= 0 && std::size_t(d.transform) < m.transforms.size() ? m.transforms[std::size_t(d.transform)].data() : nullptr;
        for (std::uint32_t i = d.first_index; i + 2 < d.first_index + d.index_count && i + 2 < m.indices.size(); i += 3) {
            Tri t{};
            for (int c = 0; c < 3; ++c) {
                const float* p = m.vertices[m.indices[i + std::uint32_t(c)]].pos;
                for (int k = 0; k < 3; ++k) t.v[c][k] = T ? T[k] * p[0] + T[4 + k] * p[1] + T[8 + k] * p[2] + T[12 + k] : p[k];
            }
            const float a[3] = {t.v[1][0] - t.v[0][0], t.v[1][1] - t.v[0][1], t.v[1][2] - t.v[0][2]};
            const float b[3] = {t.v[2][0] - t.v[0][0], t.v[2][1] - t.v[0][1], t.v[2][2] - t.v[0][2]};
            t.n[0] = a[1] * b[2] - a[2] * b[1]; t.n[1] = a[2] * b[0] - a[0] * b[2]; t.n[2] = a[0] * b[1] - a[1] * b[0];
            t.area = 0.5f * std::sqrt(t.n[0] * t.n[0] + t.n[1] * t.n[1] + t.n[2] * t.n[2]);
            const float hn = std::sqrt(t.n[0] * t.n[0] + t.n[2] * t.n[2]);
            if (!(t.area > 1e-2f) || !(hn > 0.9f * 2.0f * t.area)) continue;   // (vertical faces only: the board, not its walkway)
            for (int k = 0; k < 3; ++k) {
                t.lo[k] = std::min({t.v[0][k], t.v[1][k], t.v[2][k]}) - 0.3f;
                t.hi[k] = std::max({t.v[0][k], t.v[1][k], t.v[2][k]}) + 0.3f;
            }
            all.push_back(t);
        }
    }
    // boards: triangles whose boxes touch and whose planes are parallel, joined (union-find; a board is a few large
    // triangles with vertices only at its corners)
    std::vector<int> parent(all.size());
    for (std::size_t i = 0; i < all.size(); ++i) parent[i] = int(i);
    const std::function<int(int)> root = [&](int i) { while (parent[std::size_t(i)] != i) i = parent[std::size_t(i)] = parent[std::size_t(parent[std::size_t(i)])]; return i; };
    for (std::size_t i = 0; i < all.size(); ++i)
        for (std::size_t j = i + 1; j < all.size(); ++j) {
            const Tri& p = all[i];
            const Tri& q = all[j];
            bool touch = true;
            for (int k = 0; k < 3 && touch; ++k) touch = p.lo[k] <= q.hi[k] && q.lo[k] <= p.hi[k];
            if (!touch) continue;
            const float dn = (p.n[0] * q.n[0] + p.n[2] * q.n[2]) / (2.0f * p.area * 2.0f * q.area);
            if (std::fabs(dn) < 0.9f) continue;
            parent[std::size_t(root(int(i)))] = root(int(j));
        }
    std::map<int, std::vector<const Tri*>> groups;
    for (std::size_t i = 0; i < all.size(); ++i) groups[root(int(i))].push_back(&all[i]);
    for (const auto& [gid, tris] : groups) {
        (void)gid;
        // the plane: horizontal normals aligned to the largest triangle's, area-weighted
        const Tri* big = tris[0];
        for (const Tri* t : tris) if (t->area > big->area) big = t;
        float n[3] = {0, 0, 0}, c[3] = {0, 0, 0}, wsum = 0;
        for (const Tri* t : tris) {
            const float sgn = t->n[0] * big->n[0] + t->n[2] * big->n[2] < 0 ? -1.0f : 1.0f;
            n[0] += sgn * t->n[0];
            n[2] += sgn * t->n[2];
            for (int v = 0; v < 3; ++v)
                for (int k = 0; k < 3; ++k) c[k] += t->area * t->v[v][k] / 3.0f;
            wsum += t->area;
        }
        const float nl = std::sqrt(n[0] * n[0] + n[2] * n[2]);
        if (!(nl > 1e-6f) || !(wsum > 0)) continue;
        n[0] /= nl; n[2] /= nl;
        for (float& v : c) v /= wsum;
        const float tg[2] = {-n[2], n[0]};   // along the board (x, z)
        float lo = 1e30f, hi2 = -1e30f, smin = 1e30f, smax = -1e30f;
        for (const Tri* t : tris)
            for (int v = 0; v < 3; ++v) {
                lo = std::min(lo, t->v[v][1]);
                hi2 = std::max(hi2, t->v[v][1]);
                const float sv = (t->v[v][0] - c[0]) * tg[0] + (t->v[v][2] - c[2]) * tg[1];
                smin = std::min(smin, sv);
                smax = std::max(smax, sv);
            }
        const float height = hi2 - lo, width = smax - smin;
        if (height < 1.0f || width < 1.0f || height > 40.0f || width > 60.0f) continue;
        const int count = std::clamp(int(std::lround(width / 6.0f)), 1, 6);   // (one per ~6 m: the fans with dark gaps)
        for (int i = 0; i < count; ++i) {
            const float sv = smin + width * (float(i) + 0.5f) / float(count);
            for (float side : {1.0f, -1.0f}) {
                NightBoard b{};
                b.pos[0] = c[0] + tg[0] * sv + side * n[0] * 2.0f;
                b.pos[1] = lo - 0.3f;
                b.pos[2] = c[2] + tg[1] * sv + side * n[2] * 2.0f;
                const float target[3] = {c[0] + tg[0] * sv, lo + 0.45f * height, c[2] + tg[1] * sv};
                float ax[3] = {target[0] - b.pos[0], target[1] - b.pos[1], target[2] - b.pos[2]};
                const float al = std::sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
                for (int k = 0; k < 3; ++k) b.axis[k] = ax[k] / al;
                b.normal[0] = side * n[0]; b.normal[1] = 0; b.normal[2] = side * n[2];
                b.size = height;
                night_boards.push_back(b);
            }
        }
    }
    std::fprintf(stderr, "[b3night] billboard floodlights %s: %zu fixtures\n", route.c_str(), night_boards.size());
    if (const char* e = std::getenv("B3_NIGHT_LAMPLIST"); e && *e && *e != '0')   // (every fixture)
        for (const NightBoard& b : night_boards)
            std::fprintf(stderr, "[b3night] fixture %.1f %.1f %.1f normal %.2f %.2f board %.1f m\n", double(b.pos[0]), double(b.pos[1]),
                         double(b.pos[2]), double(b.normal[0]), double(b.normal[2]), double(b.size));
}

// Each '!' texture's lit texels (the brightest channel above 0.5) averaged into its colour (the brightest channel
// scaled to 1)
void View::night_glow_load() const {
    night_glows.clear();
    std::vector<std::string> names;   // the '!' entries (exact names, or "prefix*!" families)
    for (const std::string& l : night_fixture_names(route_region(route)))
        if (!l.empty() && l.back() == '!') names.push_back(l);
    if (names.empty()) return;
    const auto listed = [&](const std::string& n) {
        for (const std::string& l : names)
            if (night_led_family(l, n) || (l.compare(0, l.size() - 1, n) == 0 && l.size() - 1 == n.size())) return true;
        return false;
    };
    const b3asset::Model& m = hi.model;
    std::map<int, std::array<float, 3>> colour;   // per texture index
    using Key = std::pair<int, int>;
    struct Cell { float lo[3], hi[3]; int tex; };
    std::map<Key, Cell> cells;
    for (const b3asset::DrawRange& d : m.draws) {
        if (d.texture < 0 || std::size_t(d.texture) >= m.textures.size()) continue;
        const b3asset::Texture& tx = m.textures[std::size_t(d.texture)];
        if (!listed(tx.name)) continue;
        if (!colour.count(d.texture)) {
            const std::vector<b3asset::Image>& lv = !tx.original.empty() ? tx.original : tx.levels;
            double acc[3] = {0, 0, 0};
            if (!lv.empty())
                for (std::size_t k = 0; k + 3 < lv[0].rgba.size(); k += 4) {
                    const std::uint8_t* p = &lv[0].rgba[k];
                    if (std::max({p[0], p[1], p[2]}) < 128) continue;
                    for (int c = 0; c < 3; ++c) acc[c] += p[c];
                }
            const double mx = std::max({acc[0], acc[1], acc[2], 1.0});
            colour[d.texture] = {float(acc[0] / mx), float(acc[1] / mx), float(acc[2] / mx)};
        }
        const float* T = d.transform >= 0 && std::size_t(d.transform) < m.transforms.size() ? m.transforms[std::size_t(d.transform)].data() : nullptr;
        for (std::uint32_t i = d.first_index; i + 2 < d.first_index + d.index_count && i + 2 < m.indices.size(); i += 3) {
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi2[3] = {-1e30f, -1e30f, -1e30f}, c[3] = {0, 0, 0};
            for (int v = 0; v < 3; ++v) {
                const float* p = m.vertices[m.indices[i + std::uint32_t(v)]].pos;
                for (int k = 0; k < 3; ++k) {
                    const float w = T ? T[k] * p[0] + T[4 + k] * p[1] + T[8 + k] * p[2] + T[12 + k] : p[k];
                    lo[k] = std::min(lo[k], w); hi2[k] = std::max(hi2[k], w); c[k] += w / 3.0f;
                }
            }
            const Key key{int(std::floor(c[0] / 3.0f)), int(std::floor(c[2] / 3.0f))};
            auto it = cells.find(key);
            if (it == cells.end()) cells[key] = Cell{{lo[0], lo[1], lo[2]}, {hi2[0], hi2[1], hi2[2]}, d.texture};
            else for (int k = 0; k < 3; ++k) { it->second.lo[k] = std::min(it->second.lo[k], lo[k]); it->second.hi[k] = std::max(it->second.hi[k], hi2[k]); }
        }
    }
    std::set<Key> used;
    for (const auto& [key, c0] : cells) {
        if (used.count(key)) continue;
        Cell g = c0;
        std::vector<Key> stack{key};
        used.insert(key);
        while (!stack.empty()) {
            const Key k = stack.back();
            stack.pop_back();
            const Cell& c = cells[k];
            for (int j = 0; j < 3; ++j) { g.lo[j] = std::min(g.lo[j], c.lo[j]); g.hi[j] = std::max(g.hi[j], c.hi[j]); }
            for (int dx = -1; dx <= 1; ++dx)
                for (int dz = -1; dz <= 1; ++dz) {
                    const Key q{k.first + dx, k.second + dz};
                    if (cells.count(q) && !used.count(q)) { used.insert(q); stack.push_back(q); }
                }
        }
        NightGlow n{};
        for (int k = 0; k < 3; ++k) n.pos[k] = 0.5f * (g.lo[k] + g.hi[k]);
        const auto& col = colour[g.tex];
        std::memcpy(n.colour, col.data(), sizeof n.colour);
        n.half = std::clamp(0.4f * std::max({g.hi[0] - g.lo[0], g.hi[1] - g.lo[1], g.hi[2] - g.lo[2]}), 0.5f, 2.5f);
        night_glows.push_back(n);
    }
    std::fprintf(stderr, "[b3night] neon / LED halos %s: %zu\n", route.c_str(), night_glows.size());
}

// Per frame: the nearest 16 fixtures within 300 m on the camera's side of their board whose reach (1.5 x the board's
// height) is not wholly outside the view; faded at the cap as the street lamps are (distance and the last 4 ranks)
void View::night_board_frame(const Frame& f, b3gfx::FrameParams& fp) const {
    b3gfx::FrameParams::Night& n = fp.night;
    n.boards = 0;
    if (!n.spot || night.lights < 4) return;
    static const bool off = [] { const char* e = std::getenv("B3_NIGHT_BOARDS"); return e && *e == '0'; }();   // (none)
    if (off) return;
    if (!night_streets_loaded) night_street_load();   // (the boards load with the lamps)
    if (night_boards.empty()) return;
    const float* eye = f.cam.m.r[3];
    const float* vp = fp.view_proj;
    constexpr float kFar = 300.0f;
    const int cap = f.split ? 8 : int(b3gfx::FrameParams::Night::kMaxBoard);   // (split screen: half per view)
    std::vector<std::pair<float, int>> cand;
    for (std::size_t i = 0; i < night_boards.size(); ++i) {
        const NightBoard& b = night_boards[i];
        const float e[3] = {eye[0] - b.pos[0], eye[1] - b.pos[1], eye[2] - b.pos[2]};
        if (e[0] * b.normal[0] + e[2] * b.normal[2] <= 0.0f) continue;
        const float d2 = e[0] * e[0] + e[1] * e[1] + e[2] * e[2];
        if (d2 > kFar * kFar) continue;
        const float r = 1.5f * b.size;
        const float c[3] = {b.pos[0], b.pos[1] + 0.5f * b.size, b.pos[2]};
        float cl[4];
        for (int k = 0; k < 4; ++k) cl[k] = vp[k] * c[0] + vp[4 + k] * c[1] + vp[8 + k] * c[2] + vp[12 + k];
        if (cl[3] < -r || cl[0] < -cl[3] - r * 2.0f || cl[0] > cl[3] + r * 2.0f || cl[1] < -cl[3] - r * 2.0f || cl[1] > cl[3] + r * 2.0f) continue;
        cand.emplace_back(d2, int(i));
    }
    std::sort(cand.begin(), cand.end());
    const int k = std::min(cap, int(cand.size()));
    const float cut = int(cand.size()) > cap ? std::sqrt(cand[std::size_t(cap)].first) : kFar;
    for (int i = 0; i < k; ++i) {
        const NightBoard& b = night_boards[std::size_t(cand[std::size_t(i)].second)];
        b3gfx::FrameParams::Night::Board& o = n.board_lamp[i];
        std::memcpy(o.pos, b.pos, sizeof o.pos);
        std::memcpy(o.axis, b.axis, sizeof o.axis);
        o.size = b.size;
        const float d = std::sqrt(cand[std::size_t(i)].first), u = std::clamp((d - 0.8f * cut) / (0.2f * cut), 0.0f, 1.0f);
        const float rk = std::clamp(float(cap - 1 - i) / 4.0f, 0.0f, 1.0f);
        o.gain = (1.0f - u * u * (3.0f - 2.0f * u)) * rk;
    }
    n.boards = k;
}

// a corona at every lamp found (not only the pools' 32) in front of the camera within 300 m: a square of
// `night.lamp_corona[1]` m half-size around the head (a head is ~1.5 m)
void View::night_lamp_coronas(const Camera& cam, std::vector<CoronaQuad>& quads, bool day) const {
    // $B3_NIGHT_LAMPMARK=1 (diagnostics): the lamps as small magenta markers, nothing else of the coronas
    static const bool mark = [] { const char* e = std::getenv("B3_NIGHT_LAMPMARK"); return e && *e && *e != '0'; }();
    if (!day && !night_streets_loaded) night_street_load();
    if (!(cam.half_w > 0) || !(cam.half_h > 0)) return;
    const float* P = cam.m.r[3];
    const float rl = std::sqrt(cam.m.r[0][0] * cam.m.r[0][0] + cam.m.r[0][1] * cam.m.r[0][1] + cam.m.r[0][2] * cam.m.r[0][2]);
    const float ul = std::sqrt(cam.m.r[1][0] * cam.m.r[1][0] + cam.m.r[1][1] * cam.m.r[1][1] + cam.m.r[1][2] * cam.m.r[1][2]);
    if (!(rl > 0) || !(ul > 0)) return;
    const float gain = night.lamp_corona[0], base = night.lamp_corona[1], minfrac = night.lamp_corona[2];
    if (!(gain > 0)) return;
    const auto add = [&](const float pos[3], const float col[3], float half, float g) {
        const float d[3] = {pos[0] - P[0], pos[1] - P[1], pos[2] - P[2]};
        const float w = d[0] * cam.m.r[2][0] + d[1] * cam.m.r[2][1] + d[2] * cam.m.r[2][2];
        if (!(w > cam.znear + 1.0f) || w > 300.0f) return;
        const float xs = -(d[0] * cam.m.r[0][0] + d[1] * cam.m.r[0][1] + d[2] * cam.m.r[0][2]) / rl / w / cam.half_w;
        const float ys = (d[0] * cam.m.r[1][0] + d[1] * cam.m.r[1][1] + d[2] * cam.m.r[1][2]) / ul / w / cam.half_h;
        if (std::fabs(xs) > 1.15f || std::fabs(ys) > 1.15f) return;
        const float h = std::max(half, w * cam.half_w * (mark ? 0.0035f : minfrac));
        const float fade = w < 80.0f ? 1.0f : 1.0f - 0.65f * std::min((w - 80.0f) / 220.0f, 1.0f);
        CoronaQuad q;
        for (int l = 0; l < 3; ++l) q.rgb[l] = std::uint8_t(std::clamp(col[l] * gain * g * fade, 0.0f, 255.0f));
        const float pulled = std::max(w - 1.0f, cam.znear * 1.01f), k = pulled / w;
        float ctr[3], R[3], U[3];
        for (int l = 0; l < 3; ++l) {
            ctr[l] = P[l] + d[l] * k;
            R[l] = -cam.m.r[0][l] / rl * h * k;
            U[l] = cam.m.r[1][l] / ul * h * k;
        }
        for (int l = 0; l < 3; ++l) {
            q.corner[0][l] = ctr[l] - R[l] + U[l];
            q.corner[1][l] = ctr[l] + R[l] + U[l];
            q.corner[2][l] = ctr[l] + R[l] - U[l];
            q.corner[3][l] = ctr[l] - R[l] - U[l];
        }
        q.depth = w;
        quads.push_back(q);
    };
    if (day) {   // TUNNEL LIGHTS by day: the fittings' halos only, small and at 22 % (the tunnel is lit)
        if (day_fittings_job.valid()) day_fittings = day_fittings_job.get();   // (built at the load: waits only if not done)
        for (const NightStreet& l : day_fittings) add(l.pos, l.colour, 0.3f * base, 0.22f);
        return;
    }
    if (mark) {   // (a small magenta marker at each lamp instead of its corona, to check the place) magenta an arm's
        // lens, cyan a straight post's top, yellow an atlas head
        static const float kMark[3][3] = {{1.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 0.0f}};
        for (const NightStreet& l : night_streets) add(l.pos, kMark[l.kind == NightLampName::kHead ? 2 : l.arm ? 0 : 1], 0.25f, 1.6f);
        return;
    }
    // (a low town or gas lamp: a smaller, dimmer corona than a 17 m motorway head)
    for (const NightStreet& l : night_streets) add(l.pos, l.colour, base * std::clamp(l.height / 14.0f, 0.3f, 1.0f), std::clamp(0.45f + l.height / 20.0f, 0.6f, 1.0f));
    for (const NightGlow& g : night_glows) add(g.pos, g.colour, g.half, 0.22f);
    static const float kFlood[3] = {1.0f, 0.93f, 0.8f};
    for (const NightBoard& b : night_boards) {   // the fixtures on the camera's side of their board
        const float e[3] = {P[0] - b.pos[0], P[1] - b.pos[1], P[2] - b.pos[2]};
        if (e[0] * b.normal[0] + e[2] * b.normal[2] > 0.0f) add(b.pos, kFlood, 0.55f * base, 0.8f);
    }
}

// what gives light at night, by texture name, one table per region (the TRACKS/<region> folder of the route)
static const std::vector<std::string>& night_fixture_names(const std::string& region) {
    static const std::map<std::string, std::vector<std::string>> names = {
        // Asia (HK)
        {"AS", {
            "HK_INS_LightRig", "HK_INS_LightRigTop",          // the tunnel's ceiling light rigs (AS/C2_V1)
            "HK_Spotlight", "HK_ResLite",                     // lamps under the terminal roof, lit residential windows
            "HK_Neon!", "HK_Shop01^", "HK_DepStore",          // neon (with the tunnel's lane X / arrow), shop fronts
            "bk_Lit_inter1", "bk_Lit_inter2",                 // lit interiors
            "HK_BigBilly01*", "HK_BigBilly02*", "HK_BigBilly03*", "HK_BigBilly04*",   // billboards (backlit)
            "HK_OfficalADV01*", "HK_OfficalADV02*",           // advertising panels (backlit)
            "KS_lantern",                                     // the lanterns of the island route (AS/C3_V2)
            "bk_billboards2+", "bk_skytrainads+", "KS_adverts+",   // billboards and posters lit by floodlights (nightfix)
            "bk_neonsigns!", "bk_marketneonsigns!", "bk_marketneonsigns2!", "bk_warnsign*!", "Arrows!", "Barrier!", "HK_Tunnel01",
            "bk_diagonalwarningsign~", "bk_lollypoparrow~", "HK_Yellowarrow~", "KS_sign_arrow~", "HK_Armco_warn~",
            "HK_DockLite", "KS_lamppost",                     // lamp heads (street lights, night_lamp_names)
            "bk_shopbot2^", "bk_shopbot3^", "bk_shopbot3_New^", "bk_shopbot4^", "bk_shopbot5^", "bk_shopbot6_New^",
            "bk_charkrungshops^", "bk_marketshops2^", "bk_shopcentre1^", "KS_shop01^", "KS_shop02^", "KS_shop03^",
            "HK_BrownWindow%", "HK_CityBuilding%", "HK_OfficeBase%", "HK_BD_Buildings01%", "HK_BD_buildings002%", "HK_TerBuild%",
            "KS_apartments01%", "KS_apartments02%", "KS_apartments03%", "KS_apartments04%", "KS_apartments05%",
            "KS_apartments06%", "KS_apartmentside01%", "KS_apartmentside02%", "KS_buildingside%", "KS_buildingside02%",
            "bk_building1%", "bk_building2%", "bk_building3%", "bk_building4%", "bk_building5%", "bk_building6%",
            "bk_building8%", "bk_building12%", "bk_buildings1%", "bk_charkrungflats1%", "bk_charkrungflats2%",
            "bk_citybuildings1%", "bk_dttowers%", "bk_freewayoffice1%", "bk_freewayoffice2%", "bk_freewayoffice5%",
            "bk_freewayoffice6%", "bk_freewayoffice7%", "bk_hotel3page1%", "bk_marketbuilding1%", "bk_marketbuilding1b%",
            "bk_riverhotel1b%", "bk_riverhotel2bot%", "bk_rivertowers%", "bk_ShopTop4Glass%", "bk_shoptop1%",
            "bk_shoptop2%", "bk_shoptop3%", "bk_shoptop5%", "bk_shoptop6%", "bk_downtown_bd%",
        }},
        // Europe
        {"EU", {
            "light", "walllamp",                              // the street lamps' heads, wall lamps (EU/P1_V2's town)
            "lamppost", "riverside_lamppost", "ATB_Lamp", "ATB_LampostG", "R_Triplelampost",   // lamp posts: their lit heads
            "shop1^", "nushop1^", "nushop2^", "nushop3^", "nushop4^",
            "nushop5^", "nushop6^", "nushop7^", "nushop8^",   // the lit shop fronts (EU/P1_V2)
            "ShopFront_1^", "ShopFront_2^", "ShopFront_4^", "ShopFront_5a^", "ShopFront_5b^", "ShopFront_6^", "ShopFront_7a^",
            "ShopFront_7b^", "ShopFront_8^", "ShopFront_9^", "ShopFront_10^", "ShopFront_11^", "ShopFront_12^",
            "ShopFront_14^", "R_Shop_01^", "R_Shop_02^", "R_Shop_03^", "R_Shop_04^", "R_Shop_05^", "R_Shop_06^",
            "R_Shop_07^", "R_cafeteria^",
            "Win_1%", "Win_2%", "Win_3%", "Win_4%", "Win_5%", "Win_6%", "Win_7%", "Win_8%", "Win_9%", "Win_10%", "Win_11%",
            "Win_12%", "Win_14%", "Win_15%", "Win_16%", "Win_17%", "Win_18%", "R_Flats01%", "R_Flats02%", "R_Flats03%",
            "R_flat_04%", "R_Hotel01%", "R_Hotel02%", "R_Hotel03%", "R_Hotelblocks%", "R_Hotelblocks2%", "R_Hotelblocks3%",
            "R_Building_01%", "R_Building_02%", "R_Building_03%", "R_Building_04%", "R_Building_05%", "R_Tower01%",
            "R_H1_build01%", "R_House01%", "R_House04%", "ATB_Apartements%", "ATB_ApartementsA%", "ATB_BuildsA%",
            "ATB_BuildsB%", "ATB_BuildsC%", "ATB_BuildsD%", "ATB_Tower%", "HouseFront_1%",
            "HouseFront_2%", "HouseFront_3%", "HouseFront_4%", "HouseFront_5%", "HouseFront_6%", "newbuilding1%", "newalleyGRNDlit^",   // (left out: newalleyUP, pale
            // panes on a darker wall; shinybuilding, large panels; newbuilding and ATB_Vien_Builds, collages, not a
            // grid of windows)
            "ATB_SunHouses%", "R_Blocks_03%",
            "R_Blocks_04%", "R_Blocks_05%",
            "trafficbox",                                     // the traffic lights
            "ATB_Sign_Info_Flash*!",                          // the motorway's lit information boards (EU/C1_V1)
            "Freeway_info*!", "ATB_Sign_Info_Text*!", "ATB_Signs_Elec!", "ATB_Grn_Arrow!", "Arrows!", "Barrier!",
            "ATB_Tunnel_Light", "ATB_Tunnel_DLight",         // LED signs, lane signals, tunnel fittings
            "Arrow_1~", "Arrow_1a~", "R_Arrow_1~", "R_Warning_Marker~", "armco_Stripey~",
            "adboard*", "ATB_Billbds1*", "VIEN_Billbds3*",    // billboards (backlit)
            "ATB_Billbds2+", "R_Adv+", "R_Advs02+",           // billboards lit by floodlights (nightfix)
        }},
        // USA
        {"US", {
            "WF_illumnated1",                                 // the strip lights of US/C1_V1's covered road
            "Chgo_TunLght",                                   // the city's tunnel lamps
            "Chgo_ShopSigns!", "Chgo_UpT_Shop^", "Chgo_UpT_Shop_03^",  // shop signs, neon and shop fronts (US/C2_V2)
            "Chgo_AccidentSign*!", "ATB_Signs_Elec!", "Arrows!", "Barrier!", "GL_tunnel_light",   // LED, fittings
            "Chgo_RdClosed~", "GL_RdClosed~", "CP_Yell_Chev~", "P2P_freeway_laneblocker~",
            "Chgo_UpT_Shop_02^", "GL_SHOP1^", "GL_SHOP1b^", "GL_SHOP2^", "GL_SHOP2b^", "GL_SHOP3^", "GL_SHOP3b^", "GL_SHOP4^",
            "GL_SHOP4b^", "WF_hoteldoor^",
            "Chgo_UpTWin_04%", "Chgo_UpTWin_05%", "Chgo_UpTWin_06%", "Chgo_UpTWin_07%", "Chgo_UpTWin_08%", "Chgo_UpTWin_09%",
            "Chgo_UpTWin_10%", "Chgo_UpTWin_11%", "Chgo_UpTWin_01_Frame%", "Chgo_Hotel_02Win_Frame%", "CST_hotelnaut%",
            "HotelM1%", "WF_ApartM1%", "WF_apartment1%", "WF_build1%", "WF_build3%", "WF_hotel1%", "WF_hotel1b%",
            "WF_hotel4a%", "WF_hotel4b%", "WF_office1%", "SD_Build1%", "GL_SHOPTOP1%", "GL_SHOPTOP1b%", "GL_SHOPTOP2%",
            "GL_SHOPTOP2b%", "GL_SHOPTOP4%", "GL_SHOPTOP4b%", "GL_housewalton%", "GL_cabinwind%",
            "Chgo_Dwn_Bck%", "Chgo_DwnT_01%", "Chgo_City_Bck%", "Chgo_City_Bck_02%", "Chgo_City_Bck_03%", "Chgo_UpT_04_Frame%",
            "Chgo_DwnTN_01%", "Chgo_DwnTN_02%", "Chgo_DwnTN_03%", "Chgo_DwnTN_04%", "Chgo_DwnTN_05%", "Chgo_UpT_01N_Frame%",
            "Chgo_BldSide_01%", "Chgo_UpT_Feature_02%",
            "Chgo_words*!",                                   // lit lettering
            "Chgo_TrafficBox", "WF_tlightPost",               // the traffic lights
            "WF_gaslampSHOP1^",                               // the waterfront's gas-lamp shop front (US/C1_V2)
            "Chgo_GrnLpst_03", "Chgo_GrnLpst_New", "Chgo_OrnateLamp", "GL_streetlight2", "WF_OrnateLamp1",
            "WF_LAMP_Post",                                   // lamp posts: their lit heads
            "WF_gaslamp1%", "WF_gaslamp2%", "WF_gaslamp2b%", "WF_gaslamp3%", "WF_gaslamp4%", "WF_gaslamp5%", "WF_gaslampOLD1%",
            "WF_Glamp1%", "WF_Glamp1b%",                      // the Gaslamp quarter's facades (not lamps): lit windows
            "Chgo_BigAdverts_03*", "AXE_AD_TSUNAMI*", "AXE_AD_VOODOO*", "AXE_AD_PHOENIX*",   // billboards (backlit)
            "Chgo_BigAdverts+", "Chgo_BigAdverts_02+", "GL_marina_billboard+", "GL_resort_advert+",   // lit by floodlights (nightfix)
        }},
    };
    static const std::vector<std::string> none;
    const auto it = names.find(region);
    return it == names.end() ? none : it->second;
}


static std::uint64_t night_cell_key(int x, int z) { return std::uint64_t(std::uint32_t(x)) << 32 | std::uint32_t(z); }

// a point under a roof (the cover grid's triangles above it, within 40 m), cached per 2 m column and 2 m of height (the
// rain's streaks ask thousands of times a frame; the cache is the route's)
bool View::rain_sheltered(const float p[3]) const {
    NightCover& g = night_cover_grid;
    if (!g.built) night_cover_build();
    if (g.tri.empty()) return false;
    const int cx = int(std::floor(p[0] * 0.5f)), cz = int(std::floor(p[2] * 0.5f)), cy = int(std::floor(p[1] * 0.5f));
    const std::uint64_t key = (std::uint64_t(std::uint32_t(cx) & 0x1FFFFFu) << 43) | (std::uint64_t(std::uint32_t(cz) & 0x1FFFFFu) << 22) |
                              std::uint64_t(std::uint32_t(cy) & 0x3FFFFFu);
    if (const auto it = rain_roof.find(key); it != rain_roof.end()) return it->second;
    const float o[3] = {2.0f * float(cx) + 1.0f, 2.0f * float(cy) + 1.0f, 2.0f * float(cz) + 1.0f};
    constexpr float kCell = 8.0f;
    bool hit = false;
    const std::uint64_t ck = night_cell_key(int(std::floor(o[0] / kCell)), int(std::floor(o[2] / kCell)));
    const auto it = std::lower_bound(g.keys.begin(), g.keys.end(), ck);
    if (it != g.keys.end() && *it == ck) {
        const std::size_t c = std::size_t(it - g.keys.begin());
        for (std::uint32_t qi = g.first[c]; qi < g.first[c + 1] && !hit; ++qi) {   // a vertical ray up: the triangle over (x, z)
            const float* v = &g.tri[std::size_t(g.ids[qi]) * 9];
            const float d1x = v[3] - v[0], d1z = v[5] - v[2], d2x = v[6] - v[0], d2z = v[8] - v[2];
            const float det = d1x * d2z - d2x * d1z;
            if (std::fabs(det) < 1e-6f) continue;   // (a wall: seen edge-on from above)
            const float px = o[0] - v[0], pz = o[2] - v[2];
            const float a = (px * d2z - d2x * pz) / det, b = (d1x * pz - px * d1z) / det;
            if (a < 0.0f || b < 0.0f || a + b > 1.0f) continue;
            const float y = v[1] + a * (v[4] - v[1]) + b * (v[7] - v[1]);
            hit = y > o[1] + 0.5f && y < o[1] + 40.0f;
        }
    }
    if (rain_roof.size() > 400000) rain_roof.clear();   // (a long drive: start again)
    rain_roof.emplace(key, hit);
    return hit;
}

// the ground below `p` (the highest upward-facing triangle of the cover grid within 30 m under it), cached per 2 m
// column and 2 m of height; false: none
bool View::rain_ground(const float p[3], float& y) const {
    NightCover& g = night_cover_grid;
    if (!g.built) night_cover_build();
    if (g.tri.empty()) return false;
    const int cx = int(std::floor(p[0] * 0.5f)), cz = int(std::floor(p[2] * 0.5f)), cy = int(std::floor(p[1] * 0.5f));
    const std::uint64_t key = (std::uint64_t(std::uint32_t(cx) & 0x1FFFFFu) << 43) | (std::uint64_t(std::uint32_t(cz) & 0x1FFFFFu) << 22) |
                              std::uint64_t(std::uint32_t(cy) & 0x3FFFFFu);
    if (const auto it = rain_floor.find(key); it != rain_floor.end()) {
        y = it->second;
        return y > -1e29f;
    }
    const float o[3] = {p[0], 2.0f * float(cy) + 2.0f, p[2]};   // (the cell's top: the same answer for the whole cell)
    constexpr float kCell = 8.0f;
    float best = -1e30f;
    const std::uint64_t ck = night_cell_key(int(std::floor(o[0] / kCell)), int(std::floor(o[2] / kCell)));
    const auto it = std::lower_bound(g.keys.begin(), g.keys.end(), ck);
    if (it != g.keys.end() && *it == ck) {
        const std::size_t c = std::size_t(it - g.keys.begin());
        for (std::uint32_t qi = g.first[c]; qi < g.first[c + 1]; ++qi) {
            const float* v = &g.tri[std::size_t(g.ids[qi]) * 9];
            const float d1x = v[3] - v[0], d1z = v[5] - v[2], d2x = v[6] - v[0], d2z = v[8] - v[2];
            const float det = d1x * d2z - d2x * d1z;
            if (std::fabs(det) < 1e-6f) continue;
            const float px = o[0] - v[0], pz = o[2] - v[2];
            const float a = (px * d2z - d2x * pz) / det, b = (d1x * pz - px * d1z) / det;
            if (a < 0.0f || b < 0.0f || a + b > 1.0f) continue;
            const float ty = v[1] + a * (v[4] - v[1]) + b * (v[7] - v[1]);
            if (ty < o[1] - 0.05f && ty > o[1] - 32.0f) best = std::max(best, ty);
        }
    }
    if (rain_floor.size() > 200000) rain_floor.clear();
    rain_floor.emplace(key, best);
    y = best;
    return best > -1e29f;
}

void View::night_cover_build() const {
    NightCover& g = night_cover_grid;
    g = NightCover{};
    g.built = true;
    constexpr float kCell = 8.0f;
    const auto t0 = b3live::FastClock::now();
    const b3asset::Model& m = hi.model;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> pairs;
    for (const b3asset::DrawRange& d : m.draws) {
        int u = 0;
        if (d.transform >= 0 || d.blend == b3asset::DrawRange::kBlend || std::sscanf(d.part.c_str(), "unit %d", &u) != 1 ||
            d.part.find("instance") != std::string::npos)
            continue;
        for (std::uint32_t i = d.first_index; i + 2 < d.first_index + d.index_count && i + 2 < m.indices.size(); i += 3) {
            float lo[2] = {1e30f, 1e30f}, hi2[2] = {-1e30f, -1e30f};
            for (int c = 0; c < 3; ++c) {
                const float* p = m.vertices[m.indices[i + std::uint32_t(c)]].pos;
                lo[0] = std::min(lo[0], p[0]); hi2[0] = std::max(hi2[0], p[0]);
                lo[1] = std::min(lo[1], p[2]); hi2[1] = std::max(hi2[1], p[2]);
            }
            const int x0 = int(std::floor(lo[0] / kCell)), x1 = int(std::floor(hi2[0] / kCell));
            const int z0 = int(std::floor(lo[1] / kCell)), z1 = int(std::floor(hi2[1] / kCell));
            if ((x1 - x0) > 64 || (z1 - z0) > 64) continue;   // (a degenerate or huge triangle: not a ceiling)
            const std::uint32_t t = std::uint32_t(g.tri.size() / 9);
            for (int c = 0; c < 3; ++c)
                for (int k = 0; k < 3; ++k) g.tri.push_back(m.vertices[m.indices[i + std::uint32_t(c)]].pos[k]);
            for (int x = x0; x <= x1; ++x)
                for (int z = z0; z <= z1; ++z) pairs.emplace_back(night_cell_key(x, z), t);
        }
    }
    std::sort(pairs.begin(), pairs.end());
    g.ids.reserve(pairs.size());
    for (std::size_t k = 0; k < pairs.size(); ++k) {
        if (k == 0 || pairs[k].first != pairs[k - 1].first) {
            g.keys.push_back(pairs[k].first);
            g.first.push_back(std::uint32_t(g.ids.size()));
        }
        g.ids.push_back(pairs[k].second);
    }
    g.first.push_back(std::uint32_t(g.ids.size()));
    const double ms = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count();
    const double mb = double(g.tri.size() * 4 + g.keys.size() * 8 + g.first.size() * 4 + g.ids.size() * 4) / 1048576.0;
    std::fprintf(stderr, "[b3night] cover grid %s: %zu triangles, %zu cells, %.1f ms, %.1f MB\n", route.c_str(), g.tri.size() / 9,
                 g.keys.size(), ms, mb);
}

float View::night_cover(const float pos[3], float* wide) const {
    NightCover& g = night_cover_grid;
    constexpr float kCell = 8.0f, kRange = 40.0f;
    static const float kWide = [] { const char* e = std::getenv("B3_NIGHT_WIDE"); return e && *e ? float(std::atof(e)) : 14.0f; }();
    if (wide) *wide = 0.0f;
    if (!g.built) night_cover_build();
    if (g.tri.empty()) return 0.0f;
    const float o[3] = {pos[0], pos[1] + 1.5f, pos[2]};   // above the car's roof
    const float s35 = 0.5736f, c35 = 0.8192f;
    const float s60 = 0.8660f, c60 = 0.5f;
    int hits = 0, rays = 0, whits = 0;
    // rays 0-8: up and eight at 35 degrees off the vertical (the roof); 9-16 (nightfix, with `wide`)
    for (int r = 0; r < (wide ? 17 : 9); ++r) {
        // (the ring only matters where the roof rays say covered: enclosed needs a cover above 0.6, so below it skip
        // it)
        if (r == 9 && float(hits) / 9.0f <= 0.6f) break;
        float d[3] = {0, 1, 0};
        if (r > 8) {
            const float a = float(r - 9) * 0.7853982f + 0.3926991f;
            d[0] = s60 * std::cos(a); d[1] = c60; d[2] = s60 * std::sin(a);
        } else if (r > 0) {
            const float a = float(r - 1) * 0.7853982f;
            d[0] = s35 * std::cos(a); d[1] = c35; d[2] = s35 * std::sin(a);
        }
        bool hit = false;
        float tmin = 1e30f;   // the 60-degree rays: the nearest hit (a hit counts within kWide m)
        std::pair<int, int> last{1 << 30, 0};
        for (float t = 0; t <= (r > 8 ? kWide + kCell : kRange) && !hit; t += kCell * 0.5f) {
            const std::pair<int, int> key{int(std::floor((o[0] + d[0] * t) / kCell)), int(std::floor((o[2] + d[2] * t) / kCell))};
            if (key == last) continue;
            last = key;
            const std::uint64_t ck = night_cell_key(key.first, key.second);
            const auto it = std::lower_bound(g.keys.begin(), g.keys.end(), ck);
            if (it == g.keys.end() || *it != ck) continue;
            const std::size_t c = std::size_t(it - g.keys.begin());
            for (std::uint32_t qi = g.first[c]; qi < g.first[c + 1]; ++qi) {   // Moller-Trumbore, both faces
                const std::uint32_t ti = g.ids[qi];
                const float* v = &g.tri[std::size_t(ti) * 9];
                const float e1[3] = {v[3] - v[0], v[4] - v[1], v[5] - v[2]}, e2[3] = {v[6] - v[0], v[7] - v[1], v[8] - v[2]};
                const float p[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
                const float det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2];
                if (std::fabs(det) < 1e-8f) continue;
                const float inv = 1.0f / det;
                const float tv[3] = {o[0] - v[0], o[1] - v[1], o[2] - v[2]};
                const float uu = (tv[0] * p[0] + tv[1] * p[1] + tv[2] * p[2]) * inv;
                if (uu < 0.0f || uu > 1.0f) continue;
                const float q[3] = {tv[1] * e1[2] - tv[2] * e1[1], tv[2] * e1[0] - tv[0] * e1[2], tv[0] * e1[1] - tv[1] * e1[0]};
                const float vv = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) * inv;
                if (vv < 0.0f || uu + vv > 1.0f) continue;
                const float th = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * inv;
                if (r > 8) { if (th > 0.05f) tmin = std::min(tmin, th); }
                else if (th > 0.05f && th < kRange) { hit = true; break; }
            }
            if (r > 8 && tmin < kWide) hit = true;
        }
        if (r > 8) whits += hit ? 1 : 0;
        else {
            hits += hit ? 1 : 0;
            ++rays;
        }
    }
    if (wide) *wide = float(whits) / 8.0f;
    return float(hits) / float(rays);
}

std::array<std::uint8_t, 3> View::night_window_grid(const b3asset::Texture& tx) {
    const std::vector<b3asset::Image>& lv = !tx.original.empty() ? tx.original : tx.levels;
    if (lv.empty() || lv[0].rgba.empty() || lv[0].w < 4 || lv[0].h < 4) return {96, 4, 4};
    const b3asset::Image& im = lv[0];
    std::vector<double> col(std::size_t(im.w), 0.0), row(std::size_t(im.h), 0.0);
    double sum = 0;
    for (int y = 0; y < im.h; ++y)
        for (int x = 0; x < im.w; ++x) {
            const std::uint8_t* p = &im.rgba[(std::size_t(y) * std::size_t(im.w) + std::size_t(x)) * 4];
            const double l = (0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2]) / 255.0;
            col[std::size_t(x)] += l;
            row[std::size_t(y)] += l;
            sum += l;
        }
    const auto runs = [](const std::vector<double>& v) {
        double m = 0;
        for (double x : v) m += x;
        m /= double(v.size());
        int n = 0;
        bool below = v.back() < m * 0.97;
        for (double x : v) {
            const bool b = x < m * 0.97;
            if (b && !below) ++n;
            below = b;
        }
        return std::uint8_t(std::clamp(n, 1, 8));
    };
    const double mean = sum / (double(im.w) * double(im.h));
    return {std::uint8_t(std::clamp(mean * 255.0, 8.0, 255.0)), runs(col), runs(row)};
}

void View::day_fittings_reset() {
    if (day_fittings_job.valid()) day_fittings_job.wait();
    day_fittings_job = {};
    day_fittings.clear();
    day_route = false;
}

void View::night_fixtures_load() {
    night_cover_grid = NightCover{};
    // at the load, not on the first night frame (else built when night is turned on); todrace: the race's own choice
    // too
    rain_roof.clear();
    rain_floor.clear();
    rain_dry_built = false;
    if (night_at_load() || rain_at_load()) night_cover_build();   // (the rain's roofs too)
    if (rain_at_load()) rain_dry_build();
    // street lights: the lamps (3-17 ms) when the race is at night or $B3_NIGHT is set; else on the first night frame
    // (night turned on mid-race), so a day race's load pays nothing
    night_streets.clear();
    night_boards.clear();
    night_glows.clear();
    night_streets_loaded = false;
    day_fittings_reset();   // TUNNEL LIGHTS: built on a worker below, when the route has fittings
    glow_masks.clear();     // xboxglow
    if (night_at_load() || night_env_set()) night_street_load();
    night_texinfo.clear();
    night_texlogged.clear();
#if !defined(__vita__)   // the fixtures' marks are b3gfx_sdl.cpp's alone (DrawItem's unkept fields on the Vita:
                         // B3GFX_UNKEPT)
    std::vector<std::string> list = night_fixture_names(route_region(route));
    if (const char* e = std::getenv("B3_NIGHT_FIXTURES"); e && *e) {   // (finding the names: this list instead, any region)
        list.clear();
        for (const char* p = e; *p;) {
            const char* c = std::strchr(p, ',');
            list.emplace_back(p, c ? std::size_t(c - p) : std::strlen(p));
            if (!c) break;
            p = c + 1;
        }
    }
    for (b3view::Scene* sc : {&hi, &lo}) {
        const std::size_t base = sc->item_base;
        for (std::size_t i = 0; i < sc->model.draws.size() && i + base < sc->items.size(); ++i) {
            const int t = sc->model.draws[i].texture;
            if (t < 0 || std::size_t(t) >= sc->model.textures.size()) continue;
            const std::string& name = sc->model.textures[std::size_t(t)].name;
            // a name ending in '*': the whole texture glows (a backlit panel); in '+': a billboard lit by its
            // floodlights (the whole board, warm); else its bright texels only
            std::uint8_t mode = 0;
            for (const std::string& l : list)
                if (l == name) mode = 1;
                else if (night_led_family(l, name)) mode = 6;
                else if (!l.empty() && std::strchr("*+^%!~", l.back()) && l.compare(0, l.size() - 1, name) == 0 && l.size() - 1 == name.size())
                    mode = l.back() == '*' ? 2 : l.back() == '+' ? 3 : l.back() == '^' ? 5 : l.back() == '%' ? 4 : l.back() == '!' ? 6 : 7;
            b3gfx::DrawItem& it = sc->items[i + base];
            it.night_emissive = mode;
            // TUNNEL LIGHTS (drawn only when on): 1 a tunnel's fitting, 2 another lamp (its glow mask only; no day glow
            // since Xbox all lamps was withdrawn)
            it.day_glow = night_tunnel_fitting(route_region(route), name) ? 1 : xbox_lamp(name) ? 2 : 0;
            if (it.day_glow || mode == 1) {   // the glow mask, once per texture
                const b3gfx::TextureId tid = std::size_t(t) < sc->textures.size() ? sc->textures[std::size_t(t)] : b3gfx::kNone;
                auto gm = glow_masks.find(tid);
                if (gm == glow_masks.end() || tid == b3gfx::kNone)
                    gm = glow_masks.insert_or_assign(tid, glow_mask_of(sc->model.textures[std::size_t(t)])).first;
                it.glow_mask = gm->second;
            }
            if (it.day_glow == 1) day_route = true;
            if (mode == 4 || mode == 5) {   // windows / shop fronts: the texture's mean light and its grid of windows
                const auto g = night_window_grid(sc->model.textures[std::size_t(t)]);
                it.night_mean = g[0];
                it.night_cols = g[1];
                it.night_rows = g[2];
                // (a facade whose texture shows no grid of windows, fewer than 2 x 2, would light whole panels: left
                // dark)
                if (mode == 4 && (g[1] < 2 || g[2] < 2)) it.night_emissive = 0;
                static const bool flog = [] { const char* e = std::getenv("B3_NIGHT_FIXLOG"); return e && *e && *e != '0'; }();
                if (flog && night_texlogged.insert(name).second)   // (each window / shop-front texture once)
                    std::fprintf(stderr, "[b3night] fixlog %s mode %d mean %d grid %d x %d%s\n", name.c_str(), int(mode), int(g[0]), int(g[1]),
                                 int(g[2]), it.night_emissive ? "" : " (left dark)");
            }
        }
    }
#endif
    if (day_route)   // TUNNEL LIGHTS: the fittings' places for the day halos, on a worker (reads hi.model only)
        day_fittings_job = std::async(std::launch::async, [this] {
            std::vector<NightStreet> v;
            night_lamps_build(true, v);
            return v;
        });
    // ($B3_NIGHT_LAMPSCAN=1 counts the lamps a street-light pass would find: the triangles of every lamp-like texture
    // name, their centres clustered within 2 m, per texture)
    if (const char* ls = std::getenv("B3_NIGHT_LAMPSCAN"); ls && *ls && *ls != '0') {
        const b3asset::Model& m = hi.model;
        std::map<std::string, std::vector<std::array<float, 3>>> pts;
        for (const b3asset::DrawRange& d : m.draws) {
            if (d.texture < 0 || std::size_t(d.texture) >= m.textures.size()) continue;
            std::string name = m.textures[std::size_t(d.texture)].name, low = name;
            for (char& c : low) c = char(std::tolower(static_cast<unsigned char>(c)));
            if (low.find("lamp") == std::string::npos && low.find("light") == std::string::npos && low.find("lght") == std::string::npos &&
                low.find("lpst") == std::string::npos && low.find("lite") == std::string::npos && low.find("lantern") == std::string::npos)
                continue;
            const float* T = d.transform >= 0 && std::size_t(d.transform) < m.transforms.size() ? m.transforms[std::size_t(d.transform)].data() : nullptr;
            for (std::uint32_t i = d.first_index; i + 2 < d.first_index + d.index_count && i + 2 < m.indices.size(); i += 3) {
                float c[3] = {0, 0, 0};
                for (int v = 0; v < 3; ++v)
                    for (int k = 0; k < 3; ++k) c[k] += m.vertices[m.indices[i + std::uint32_t(v)]].pos[k] / 3.0f;
                std::array<float, 3> w{c[0], c[1], c[2]};
                if (T) for (int k = 0; k < 3; ++k) w[std::size_t(k)] = T[k] * c[0] + T[4 + k] * c[1] + T[8 + k] * c[2] + T[12 + k];
                pts[name].push_back(w);
            }
        }
        for (const auto& [name, v] : pts) {
            std::vector<std::array<float, 3>> cl;
            for (const auto& p : v) {
                bool found = false;
                for (const auto& c : cl)
                    if ((p[0] - c[0]) * (p[0] - c[0]) + (p[1] - c[1]) * (p[1] - c[1]) + (p[2] - c[2]) * (p[2] - c[2]) < 4.0f) { found = true; break; }
                if (!found) cl.push_back(p);
            }
            std::fprintf(stderr, "[b3night] lampscan %s tex %s triangles %zu lamps %zu\n", route_region(route).c_str(), name.c_str(), v.size(), cl.size());
        }
    }
    const char* e = std::getenv("B3_NIGHT_TEXLOG");
    if (!(e && *e && *e != '0')) return;
    for (const b3view::Scene* sc : {&hi, &lo})
        for (std::size_t t = 0; t < sc->model.textures.size() && t < sc->textures.size(); ++t) {
            const b3asset::Texture& tx = sc->model.textures[t];
            const std::vector<b3asset::Image>& lv = !tx.original.empty() ? tx.original : tx.levels;
            NightTex ni;
            ni.name = tx.name;
            if (!lv.empty() && !lv[0].rgba.empty()) {
                const std::vector<std::uint8_t>& px = lv[0].rgba;
                double lum = 0, sat = 0, bright = 0;
                const std::size_t n = px.size() / 4;
                for (std::size_t k = 0; k < n; ++k) {
                    const float r = px[4 * k] / 255.0f, g = px[4 * k + 1] / 255.0f, b = px[4 * k + 2] / 255.0f;
                    const float l = 0.299f * r + 0.587f * g + 0.114f * b;
                    const float mx = std::max({r, g, b}), mn = std::min({r, g, b});
                    const float st = mx > 1e-3f ? (mx - mn) / mx : 0.0f;
                    lum += l;
                    sat += st;
                    if (l > 0.6f && st < 0.3f) bright += 1;
                }
                if (n) { ni.lum = float(lum / double(n)); ni.sat = float(sat / double(n)); ni.bright = float(bright / double(n)); }
            }
            night_texinfo[sc->textures[t]] = ni;
        }
}

void View::night_texlog(const std::vector<b3gfx::DrawItem>& out, std::size_t first) const {
    static const bool all = [] { const char* e = std::getenv("B3_NIGHT_TEXLOG"); return e && *e == '2'; }();   // 2: every texture drawn
    if (!all && night_tunnel.enclosed <= 0.5f) return;
    for (std::size_t i = first; i < out.size(); ++i) {
        const auto it = night_texinfo.find(out[i].texture);
        if (it == night_texinfo.end() || !night_texlogged.insert(it->second.name).second) continue;
        std::fprintf(stderr, "[b3night] texlog %s tex %s lum %.3f sat %.3f bright %.3f enclosed %.2f\n", route_region(route).c_str(),
                     it->second.name.c_str(), double(it->second.lum), double(it->second.sat), double(it->second.bright), double(night_tunnel.enclosed));
    }
}

// the tunnel signal. The view's car (the players' car nearest the camera, within 80 m, with its 9 SH coefficients) and
// its sky_open (carscene.cpp: the upward share of its irradiance, ~1 open, ~0.2 in a tunnel)
void View::night_tunnel_frame(const Frame& f, b3gfx::FrameParams& fp) const {
    b3gfx::FrameParams::Night& n = fp.night;
    n.tunnel[0] = std::clamp(night.tunnel[3], 0.0f, 1.0f);
    n.tunnel[1] = std::max(night.tunnel[4], 0.0f);
    n.tunnel[2] = std::max(night.tunnel[5], n.tunnel[1] + 1.0f);
    const float* eye = f.cam.m.r[3];
    const Vehicle* car = nullptr;
    float best = 80.0f * 80.0f;
    for (const Vehicle& v : f.vehicles) {
        if (v.player < 0 || v.sh_count < 9 || v.kind != VehicleKind::kRaceCar) continue;
        float d = 0;
        for (int k = 0; k < 3; ++k) d += (v.main.r[3][k] - eye[k]) * (v.main.r[3][k] - eye[k]);
        if (d < best) { best = d; car = &v; }
    }
    const float sky_open = car && car->sh[0] > 1e-3f ? std::clamp((car->sh[1] / car->sh[0] - 0.15f) / 0.35f, 0.0f, 1.0f) : 1.0f;
    const float lo = night.tunnel[0], hi = std::max(night.tunnel[1], night.tunnel[0] + 1e-3f);
    const float u = std::clamp((sky_open - lo) / (hi - lo), 0.0f, 1.0f);
    // the second signal (the logs: the car's sky_open alone also drops to 0.05 under a shop's arcade on an open street,
    // EU/P1_V2): the share of the rays from the car that hit the track's geometry, at least 7 of 9 for a tunnel.
    float wide = 0.0f;
    const auto rt0 = b3live::FastClock::now();
    const float cover = car && sky_open < 0.6f ? night_cover(car->main.r[3], &wide) : 0.0f;
    const double rays_us = std::chrono::duration<double, std::micro>(b3live::FastClock::now() - rt0).count();
    const float cu = std::clamp((cover - 0.6f) / 0.3f, 0.0f, 1.0f);
    const float wu = std::clamp((wide - 0.75f) / 0.2f, 0.0f, 1.0f);
    const float target = cu * cu * (3.0f - 2.0f * cu) * wu * wu * (3.0f - 2.0f * wu);
    (void)u;
    NightTunnel& t = night_tunnel;
    const float dt = f.fx.now - t.now;
    if (!t.valid || dt < 0.0f || dt > 1.0f) t.enclosed = target;
    else if (dt > 0.0f) t.enclosed += (target - t.enclosed) * (1.0f - std::exp(-dt / std::max(night.tunnel[2], 0.01f)));
    t.now = f.fx.now;
    t.valid = true;
    n.enclosed = n.tunnel[0] > 0 ? t.enclosed : 0.0f;
    static const bool log = [] { const char* e = std::getenv("B3_NIGHT_SKYLOG"); return e && *e && *e != '0'; }();
    if (log)
        std::fprintf(stderr, "[b3night] skylog tick %u now %.3f car %s pos %.1f %.1f %.1f sky_open %.3f enclosed %.3f lamps %d cover %.2f wide %.2f rays_us %.1f\n",
                     unsigned(f.tick), double(f.fx.now), car ? (car->player == 0 ? "p1" : "p2") : "-", car ? double(car->main.r[3][0]) : 0.0,
                     car ? double(car->main.r[3][1]) : 0.0, car ? double(car->main.r[3][2]) : 0.0, double(sky_open), double(n.enclosed), n.lamps, double(cover), double(wide), rays_us);
}

// SUN SHADOWS (remaster-features): the box's half side and depth (m), how far ahead of the car its centre sits (m)
constexpr float kSunBoxHalf = 30.0f, kSunBoxDepth = 80.0f, kSunBoxAhead = 10.0f, kSunMinElev = 5.0f, kSunLowElev = 12.0f;
constexpr float kSunShadowDark = 0.62f;   // the colour x 0.38 at full shadow

// the share of sky a vehicle sees (b3view's car scene: CarParams::sky_open), from its SH or, for traffic and wrecks,
// the nearest race car's
static float vehicle_sky_open(const Vehicle& v, const std::vector<Vehicle>& all) {
    const Vehicle* s = &v;
    if (v.sh_count < 9) {
        float best = 1e30f;
        s = nullptr;
        for (const auto& u : all) {
            if (u.sh_count < 9 || !(u.sh[0] > 0)) continue;
            float d2 = 0;
            for (int k = 0; k < 3; ++k) d2 += (u.main.r[3][k] - v.main.r[3][k]) * (u.main.r[3][k] - v.main.r[3][k]);
            if (d2 < best) { best = d2; s = &u; }
        }
        if (!s) return 1.0f;
    }
    return s->sh[0] > 1e-3f ? std::clamp((s->sh[1] / s->sh[0] - 0.15f) / 0.35f, 0.0f, 1.0f) : 1.0f;
}

bool View::sun_shadow_box(const Frame& f, const float to_light[3], b3gfx::FrameParams::SunShadow& out) const {
    if (!sun_shadows || !f.cam.valid) return false;
    float L[3] = {to_light[0], to_light[1], to_light[2]};
    const float ll = std::sqrt(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
    if (!(ll > 1e-6f)) return false;
    for (float& c : L) c /= ll;
    const float deg = 3.14159265f / 180.0f;
    if (std::asin(std::clamp(L[1], -1.0f, 1.0f)) < kSunMinElev * deg) return false;
    if (std::asin(std::clamp(L[1], -1.0f, 1.0f)) < kSunLowElev * deg) {   // the bearing kept, raised to 12 degrees
        const float h = std::sqrt(L[0] * L[0] + L[2] * L[2]);
        L[0] = std::cos(kSunLowElev * deg) * L[0] / h;
        L[2] = std::cos(kSunLowElev * deg) * L[2] / h;
        L[1] = std::sin(kSunLowElev * deg);
    }
    // the view's car: the env map's (the game follows it), else the race car nearest to a point just ahead of the
    // camera
    const Vehicle* car = nullptr;
    if (f.env_car != 0)
        for (const Vehicle& v : f.vehicles) if (v.kind == VehicleKind::kRaceCar && v.id == f.env_car) car = &v;
    if (!car) {
        float best = 1e30f;
        const float* e = f.cam.m.r[3];
        const float* a = f.cam.m.r[2];
        for (const Vehicle& v : f.vehicles) {
            if (v.kind != VehicleKind::kRaceCar) continue;
            float d2 = 0;
            for (int k = 0; k < 3; ++k) d2 += (v.main.r[3][k] - e[k] - 6.0f * a[k]) * (v.main.r[3][k] - e[k] - 6.0f * a[k]);
            if (d2 < best) { best = d2; car = &v; }
        }
        if (!car || best > 40.0f * 40.0f) return false;
    }
    // the centre a little ahead: along the camera's view (a free camera, photo mode: the car's own heading, so turning
    // the camera does not move the shadows)
    const float* fw = free_view ? car->main.r[2] : f.cam.m.r[2];
    const float fl = std::sqrt(fw[0] * fw[0] + fw[2] * fw[2]);
    float c[3] = {car->main.r[3][0], car->main.r[3][1], car->main.r[3][2]};
    if (fl > 1e-4f) { c[0] += kSunBoxAhead * fw[0] / fl; c[2] += kSunBoxAhead * fw[2] / fl; }
    // the light's frame: R, U across the map, L towards the light
    const bool high = std::fabs(L[1]) > 0.99f;   // (the sun overhead: +Z as the reference instead of +Y)
    const float ref[3] = {0.0f, high ? 0.0f : 1.0f, high ? 1.0f : 0.0f};
    float R[3] = {ref[1] * L[2] - ref[2] * L[1], ref[2] * L[0] - ref[0] * L[2], ref[0] * L[1] - ref[1] * L[0]};
    const float rl = std::sqrt(R[0] * R[0] + R[1] * R[1] + R[2] * R[2]);
    for (float& x : R) x /= rl;
    const float U[3] = {L[1] * R[2] - L[2] * R[1], L[2] * R[0] - L[0] * R[2], L[0] * R[1] - L[1] * R[0]};
    // the centre snapped to whole texels across the map, so the shadows' edges do not crawl as the box moves
    const int side = std::clamp(sun_shadow_size, 256, 4096);
    const float texel = 2.0f * kSunBoxHalf / float(side);
    const float cx = std::floor((R[0] * c[0] + R[1] * c[1] + R[2] * c[2]) / texel + 0.5f) * texel;
    const float cy = std::floor((U[0] * c[0] + U[1] * c[1] + U[2] * c[2]) / texel + 0.5f) * texel;
    const float cz = L[0] * c[0] + L[1] * c[1] + L[2] * c[2];
    const float h = kSunBoxHalf, zr = 0.5f * kSunBoxDepth;
    float* m = out.view_proj;   // column-major: x = (p.R - cx) / h, y = (p.U - cy) / h, z = (cz + zr - p.L) / (2 zr)
    for (int k = 0; k < 16; ++k) m[k] = 0.0f;
    for (int k = 0; k < 3; ++k) {
        m[4 * k + 0] = R[k] / h;
        m[4 * k + 1] = U[k] / h;
        m[4 * k + 2] = -L[k] / (2.0f * zr);
    }
    m[12] = -cx / h;
    m[13] = -cy / h;
    m[14] = (cz + zr) / (2.0f * zr);
    m[15] = 1.0f;
    static const bool trace = std::getenv("B3_SUN_SHADOW_TRACE") != nullptr;   // the view car's sky share by tick
    static std::size_t trace_tick = ~std::size_t(0);
    if (trace && f.tick != trace_tick) {
        trace_tick = f.tick;
        std::printf("[b3sun] tick %zu car %08x at (%.1f %.1f %.1f) sky_open %.2f light (%.2f %.2f %.2f)\n", f.tick, unsigned(car->id),
                    car->main.r[3][0], car->main.r[3][1], car->main.r[3][2], vehicle_sky_open(*car, f.vehicles), L[0], L[1], L[2]);
    }
    out.on = true;
    out.props = prop_shadows;
    out.depth = kSunBoxDepth;
    out.rise = L[1];
    out.size = side;
    out.filter = sun_shadow_filter;
    return true;
}

// by day in the rain the sky dome and the backdrops (whose pictures carry the painted sky and its clouds) pulled
// towards the overcast's grey before the grade desaturates them (they write depth, so the grade takes them as world)
void View::rain_sky_tint(const Frame& f, b3gfx::DrawItem& it) const {
    if (!rain_on(f) || night_on(f)) return;
    it.overcast = weather_look.sky_grey;
}

// each opaque track draw's share under a roof (DrawItem::dry), from up to 24 of its triangles' centres (rain_sheltered:
// the cover grid, cached), once per route: its road stays that much dry in the rain
void View::rain_dry_build() {
    rain_dry_built = true;
    const auto t0 = b3live::FastClock::now();
    std::size_t n = 0;
    for (b3view::Scene* sc : {&hi, &lo}) {
        const b3asset::Model& m = sc->model;
        for (std::size_t i = 0; i < m.draws.size() && i + sc->item_base < sc->items.size(); ++i) {
            const b3asset::DrawRange& d = m.draws[i];
            if (d.blend == b3asset::DrawRange::kBlend || d.index_count < 3) continue;
            const float* T = d.transform >= 0 && std::size_t(d.transform) < m.transforms.size() ? m.transforms[std::size_t(d.transform)].data() : nullptr;
            const std::uint32_t tris = d.index_count / 3, step = std::max<std::uint32_t>(1, tris / 24);
            int under = 0, seen = 0;
            for (std::uint32_t k = 0; k < tris && seen < 24; k += step) {
                const std::uint32_t i0 = d.first_index + 3 * k;
                if (i0 + 2 >= m.indices.size()) break;
                if (m.indices[i0] >= m.vertices.size() || m.indices[i0 + 1] >= m.vertices.size() || m.indices[i0 + 2] >= m.vertices.size())
                    continue;   // (as the other track readers: an index past the vertices)
                float c[3] = {0, 0, 0};
                for (int v = 0; v < 3; ++v) {
                    const float* p = m.vertices[m.indices[i0 + std::uint32_t(v)]].pos;
                    for (int a = 0; a < 3; ++a) c[a] += (T ? T[a] * p[0] + T[4 + a] * p[1] + T[8 + a] * p[2] + T[12 + a] : p[a]) / 3.0f;
                }
                c[1] += 0.6f;   // (above the surface itself)
                under += rain_sheltered(c) ? 1 : 0;
                ++seen;
            }
            sc->items[i + sc->item_base].dry = seen ? float(under) / float(seen) : 0.0f;
            if (under) ++n;
        }
    }
    std::fprintf(stderr, "[b3rain] dry draws %s: %zu under a roof, %.1f ms\n", route.c_str(), n,
                 std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count());
}

// the followed race car's speed along its heading (m/s; its wheels, VehicleParams +0x4E8 x ~0.33 m) and that heading:
// the nearest race car with its parts captured within 15 m of the camera; 0 none
float View::follow_speed(const Frame& f, float dir[3]) const {
    const float* eye = f.cam.m.r[3];
    float best = 15.0f * 15.0f, speed = 0.0f;
    for (int k = 0; k < 3; ++k) dir[k] = 0.0f;
    for (const Vehicle& v : f.vehicles) {
        if (!v.parts || v.kind != VehicleKind::kRaceCar) continue;
        float d2 = 0, ws = 0;
        for (int k = 0; k < 3; ++k) d2 += (v.main.r[3][k] - eye[k]) * (v.main.r[3][k] - eye[k]);
        if (d2 >= best) continue;
        best = d2;
        for (int j = 0; j < std::min(v.nwheel, 6); ++j) ws = std::max(ws, std::fabs(v.wheel_speed[j]) * 0.33f);
        speed = ws;
        for (int k = 0; k < 3; ++k) dir[k] = v.main.r[2][k];
    }
    return speed;
}

// the lens drops (rain.h lens_drops) on the race's own views, not a free camera (photo mode); fewer and none inside a
// tunnel (`enclosed`)
void View::lens_drops_frame(const Frame& f, b3gfx::FrameParams& fp, float enclosed, float aspect_in) const {
    fp.drops = b3gfx::FrameParams::Drops{};
    if (free_view || !lens_drops_on) return;
    float dir[3];
    const float speed = follow_speed(f, dir);
    const float aspect = aspect_in > 0.1f ? aspect_in : 4.0f / 3.0f;
    fp.drops.aspect = aspect;
    fp.drops.count = lens_drops((double(f.tick) + double(f.alpha)) / 29.97, 1.0f - std::clamp(enclosed, 0.0f, 1.0f), speed, aspect,
                                fp.drops.drop, b3gfx::FrameParams::Drops::kMax);
}

// rain_audio.h: the rain's sound follows the race on screen: on while it rains and the race's clock runs (the in-game
// pause stops it: VBlanks and pushes go on), the followed car's speed, the tunnel's share (rain_frame's signal)
float View::rain_audio_volume() const {   // RAIN VOLUME as the sound takes it ($B3_RAIN_VOLUME 0-200 wins)
    static const float env = [] { const char* e = std::getenv("B3_RAIN_VOLUME"); return e && *e ? std::clamp(float(std::atof(e)) / 100.0f, 0.0f, 2.0f) : -1.0f; }();
    return env >= 0.0f ? env : std::clamp(rain_volume, 0.0f, 2.0f);
}

void View::rain_audio_frame(const Frame& f, const b3gfx::FrameParams& fp) const {
    const float volume = rain_audio_volume();
    const auto wall = b3live::FastClock::now();
    if (f.fx.now != rain_clock_now) {
        rain_clock_now = f.fx.now;
        rain_clock_wall = wall;
    }
    const bool running = std::chrono::duration<double>(wall - rain_clock_wall).count() < 0.3;
    float dir[3];
    const float speed = rain_on(f) ? follow_speed(f, dir) : 0.0f;
    // the tunnel's share, or under a bridge / overpass (the camera's cover) most of it: the bed muffled, no drips
    const float enclosed = std::clamp(std::max(fp.night.enclosed, 0.7f * (rain_on(f) ? rain_cover.v : 0.0f)), 0.0f, 1.0f);
    const PhotoMode& pm = PhotoMode::instance();   // the pause menu (native_play's, b3r_set_paused), photo mode
    const bool on = RainAudio::sounding(rain_on(f), running, pm.game_paused(), pm.active());
    NativeAudio::instance().set_rain(on, speed, enclosed, volume);
    static const bool log = [] { const char* e = std::getenv("B3_RAIN_AUDIO_LOG"); return e && *e && *e != '0'; }();
    const float state[3] = {on ? 1.0f : 0.0f, rain_cover.v, enclosed};
    if (log && (state[0] != rain_log_last[0] || std::fabs(state[1] - rain_log_last[1]) > 0.1f || std::fabs(state[2] - rain_log_last[2]) > 0.1f ||
                (state[1] == 0.0f) != (rain_log_last[1] == 0.0f))) {
        std::memcpy(rain_log_last, state, sizeof state);
        std::fprintf(stderr, "[b3rain] audio tick %zu: %s, cover %.2f, tunnel %.2f, enclosed %.2f (bed %.0f %%, drips %.0f %%), speed %.0f m/s\n", f.tick,
                     on ? "on" : "off", double(rain_cover.v), double(fp.night.enclosed), double(enclosed), on ? 100.0 * (1.0 - 0.45 * double(enclosed)) : 0.0,
                     on ? 100.0 * (1.0 - double(enclosed)) : 0.0, double(speed));
    }
}

// the camera's cover: five vertical rays (the camera and 3 m round it, 0.5 m above) against the cover grid
// (rain_sheltered, cached per 2 m cell), smoothed: ~0.3 s to cover, ~0.5 s back out
float View::rain_cover_frame(const Frame& f) const {
    const float* eye = f.cam.m.r[3];
    static const float off[5][2] = {{0, 0}, {3, 0}, {-3, 0}, {0, 3}, {0, -3}};
    int hits = 0;
    for (const auto& o : off) {
        const float p[3] = {eye[0] + o[0], eye[1] + 0.5f, eye[2] + o[1]};
        hits += rain_sheltered(p) ? 1 : 0;
    }
    const float target = std::clamp((float(hits) / 5.0f - 0.3f) / 0.5f, 0.0f, 1.0f);
    RainCover& c = rain_cover;
    const float dt = f.fx.now - c.now;
    if (!c.valid || dt < 0.0f || dt > 1.0f) c.v = target;
    else if (dt > 0.0f) c.v += (target - c.v) * (1.0f - std::exp(-dt / (target > c.v ? 0.3f : 0.5f)));
    c.now = f.fx.now;
    c.valid = true;
    return c.v;
}

void View::rain_frame(const Frame& f, float aspect, b3gfx::FrameParams& fp) const {
    if (!rain_on(f)) return;
    const WeatherLook& w = weather_look;
    b3gfx::FrameParams::Night& n = fp.night;
    if (!night_on(f)) {   // by day: the tunnel signal (night_tunnel_frame: the night has it already)
        b3gfx::FrameParams::Night day{};
        std::swap(day, n);
        night_tunnel_frame(f, fp);
        day.enclosed = n.enclosed;
        std::memcpy(day.tunnel, n.tunnel, sizeof day.tunnel);
        std::swap(day, n);
    }
    // inside a tunnel the rain's fog and (by day) its grade fade out: the tunnel is lit, its air dry
    const float enc = std::clamp(n.enclosed, 0.0f, 1.0f);
    const float cover = rain_cover_frame(f);   // (the lens drops and the sound: any roof, a bridge's too)
    const float fog_orig[3] = {fp.fog_colour[0], fp.fog_colour[1], fp.fog_colour[2]};
    if (fp.fog_colour[3] > 0) {   // the fog nearer and thicker (the game's curve: z = shift + scale / w, so scale / k)
        fp.fog[0] /= 1.0f + (std::max(w.fog_near, 1.0f) - 1.0f) * (1.0f - enc);
        fp.fog[2] = fp.fog[2] + (std::max(fp.fog[2], w.fog_max) - fp.fog[2]) * (1.0f - enc);
    }
    // the wet road: the full-screen specular mirrors the sky's colour (ROAD SHINE off: none), no sun sheen
    fp.surface.wet = w.wet;
    const bool shine = fp.specular[0] > 0 || fp.specular[1] > 0 || fp.specular[2] > 0;
    for (int k = 0; k < 3; ++k) fp.specular[k] = shine ? (night_on(f) ? w.night_reflect[k] : w.reflect[k]) : 0.0f;
    if (night_on(f)) {   // night rain: the night's grade, the moon and the stars behind the clouds
        n.stars = 0;
        n.cloud = 0;
        n.halo = 0;
        for (int k = 0; k < 3; ++k) {
            n.moon_colour[k] = 0;
            n.moon_light[k] *= w.night_moonlight;
            fp.key_light.colour[k] *= w.night_moonlight;
            n.zenith[k] = w.night_sky[k];
            n.horizon[k] = w.night_horizon[k];
            n.sky[k] *= 0.5f;
        }
        fp.sun_colour[3] = 0;
        if (fp.fog_colour[3] > 0)
            for (int k = 0; k < 3; ++k)
                fp.fog_colour[k] = std::pow(n.horizon[k] / n.pivot, 1.0f / std::max(n.gamma, 0.1f)) * n.pivot / std::max(n.world[k], 1e-3f);
        lens_drops_frame(f, fp, std::max(enc, cover), aspect);
        return;
    }
    const b3gfx::FrameParams::Night tun = n;   // (the tunnel signal, kept)
    n = b3gfx::FrameParams::Night{};   // by day: the night grade's pass with the overcast's values, none of its lights
    n.enclosed = tun.enclosed;   // (the grade fades out over the whole world inside a tunnel: no spot pass by day)
    std::memcpy(n.tunnel, tun.tunnel, sizeof n.tunnel);
    n.on = true;
    n.lit = false;
    std::memcpy(n.world, w.world, sizeof n.world);
    n.sat = w.sat;
    std::memcpy(n.sky, w.sky, sizeof n.sky);
    std::memcpy(n.zenith, w.zenith, sizeof n.zenith);
    std::memcpy(n.horizon, w.horizon, sizeof n.horizon);
    std::memcpy(n.car, w.car, sizeof n.car);
    n.flat = w.flat;
    n.lamps = 0;
    n.streets = 0;
    fp.surface.sheen = 0;   // (SURFACE DETAIL's sun sheen: no sun)
    lens_drops_frame(f, fp, std::max(enc, cover), aspect);
    for (int k = 0; k < 3; ++k) {
        fp.key_light.colour[k] = 0;   // no sun: no shadows from it, no glint
        if (fp.fog_colour[3] > 0) fp.fog_colour[k] = w.horizon[k] / std::max(w.world[k], 1e-3f) * (1.0f - enc) + fog_orig[k] * enc;
    }
    fp.sun_colour[3] = 0;   // the cars' env map: no sun blob
}

void View::post_frame(const Frame& f, float display_aspect, b3gfx::FrameParams& fp) const {
    // TUNNEL LIGHTS: the fittings glow by day (xboxglow: Xbox, its own gain)
    fp.day_glow = tunnel_lights && day_route && !night_on(f) ? (tunnel_lights >= 2 ? xbox_glow_gain() : 1.0f) : 0.0f;
    fp.day_glow_mode = std::clamp(tunnel_lights, 1, 2);           // Glow, Xbox
    fp.mirror_x = f.mirror;   // b3gfx shows the view's 3D picture reversed
    static const bool surface_env = surface_env_set();
    static const b3gfx::FrameParams::Surface surface = surface_from_env();
    fp.surface = surface;
    if (!surface_env) {   // the settings rows (the environment's prototype values win when set)
        fp.surface = b3gfx::FrameParams::Surface{};
        if (surface_detail) { fp.surface.relief = 3.0f; fp.surface.sheen = 0.35f; }
        if (ambient_occlusion) fp.surface.ao = 0.8f;
    }
    blur_frame(f, fp);
    bloom_frame(f, fp);
    // the key light (FrameParams::KeyLight): the ENVIRO sun by day
    std::memcpy(fp.key_light.dir, fp.to_sun, sizeof fp.key_light.dir);
    for (int k = 0; k < 3; ++k) fp.key_light.colour[k] = fp.sun_colour[3] > 0 ? std::min(fp.sun_colour[k], 1.0f) : 0.5f;
    fp.key_light.night = false;
    fp.night = b3gfx::FrameParams::Night{};   // night mode (remaster-features)
    if (night_on(f)) {
        b3gfx::FrameParams::Night& n = fp.night;
        n.on = true;
        std::memcpy(n.world, night.world, sizeof n.world);
        n.sat = night.sat;
        n.gamma = night.gamma;
        n.pivot = night.pivot;
        std::memcpy(n.sky, night.sky, sizeof n.sky);
        std::memcpy(n.zenith, night.zenith, sizeof n.zenith);
        std::memcpy(n.horizon, night.horizon, sizeof n.horizon);
        n.stars = night.stars;
        n.cloud = night.cloud;
        // the moon at the sun's bearing: every light from the route's sun comes from it (the cars' glint, the track's
        // specular, the relief), so to_sun is the moon's direction from here on
        moon_direction(fp.to_sun, n.moon_dir);
        std::memcpy(fp.to_sun, n.moon_dir, sizeof fp.to_sun);
        std::memcpy(n.car, night.car, sizeof n.car);
        n.flat = std::clamp(night.flat, 0.0f, 0.9f);
        if (night.moon) {
            std::memcpy(n.moon_colour, night.moon_disc, sizeof n.moon_colour);
            n.moon_size = night.moon_size;
            n.halo = night.halo;
            std::memcpy(n.moon_light, night.moonlight, sizeof n.moon_light);
            n.facing = night.facing;
            if (fp.surface.relief <= 0) fp.surface.relief = night.relief;   // the moon lights the track's relief
            if (fp.surface.sheen <= 0) fp.surface.sheen = 0.12f;              // and a glare on the asphalt towards it
        } else {
            n.cloud = 0;
            n.car[2] = 0;
        }
        // the track's full-screen specular (ROAD SHINE): the moon's colour instead of the sun's
        for (int k = 0; k < 3; ++k)
            if (fp.specular[0] > 0 || fp.specular[1] > 0 || fp.specular[2] > 0) fp.specular[k] = night.moon ? 0.3f * night.moonlight[k] : 0.0f;
        // the cars' env map: the moon where the sun's blob was (car.frag's glint follows it); none with the moon off
        for (int k = 0; k < 3; ++k) fp.sun_colour[k] = std::min(1.0f, 0.8f * night.moon_disc[k]);
        fp.sun_colour[3] = night.moon && fp.sun_colour[3] > 0 ? 1.0f : 0.0f;
        // the fog: a colour that the grade turns into the night sky's horizon (distant scenery fades into the sky)
        if (fp.fog_colour[3] > 0)
            for (int k = 0; k < 3; ++k)
                fp.fog_colour[k] = std::pow(night.horizon[k] / night.pivot, 1.0f / std::max(night.gamma, 0.1f)) * night.pivot / std::max(night.world[k], 1e-3f);
        std::memcpy(fp.key_light.dir, n.moon_dir, sizeof fp.key_light.dir);
        std::memcpy(fp.key_light.colour, n.moon_light, sizeof fp.key_light.colour);
        fp.key_light.night = true;
        std::memcpy(n.fixture, night.fixture, sizeof n.fixture);
        night_lamps(f, fp);
        night_street_frame(f, fp);
        night_board_frame(f, fp);   // the billboards' floodlights
        night_tunnel_frame(f, fp);
    }
    rain_frame(f, display_aspect, fp);   // the rain's grade, by day and at night
    // B3NATIVE_ROAD_SHINE_OFF=1, default 0: the ROAD SHINE row off for test items (page.cpp kRowSpecular)
    static const bool road_shine_off = [] {
        const char* e = std::getenv("B3NATIVE_ROAD_SHINE_OFF");
        const bool v = e && *e == '1';
        if (v) {
            std::printf("[b3live] DT-RG O1 road shine off (B3NATIVE_ROAD_SHINE_OFF 1): the full-screen specular forced to 0 every frame\n");
            std::fflush(stdout);
        }
        return v;
    }();
    if (road_shine_off) fp.specular[0] = fp.specular[1] = fp.specular[2] = 0.0f;
    rain_audio_frame(f, fp);             // and its sound's state (NativeAudio)
    // SUN SHADOWS: the box around the view's car towards the key light, darker under a brighter light (an overcast
    // route a faint shadow); none without the light (night with the moon off)
    fp.sun_shadow = b3gfx::FrameParams::SunShadow{};
    if (sun_shadows && sky.has_enviro && !rain_on(f)) {   // (no sun in the rain)
        const float* kc = fp.key_light.colour;
        const float k = std::max(kc[0], std::max(kc[1], kc[2]));
        static const float dark = [] { const char* e = std::getenv("B3_SUN_SHADOW_STRENGTH"); return e && *e ? float(std::atof(e)) : kSunShadowDark; }();
        b3gfx::FrameParams::SunShadow s;
        if (k > 0.0f && dark > 0.0f && sun_shadow_box(f, fp.key_light.dir, s)) {
            s.strength = std::clamp(dark * std::clamp(k * 1.25f, 0.35f, 1.0f), 0.0f, 1.0f);
            static const float lit = [] { const char* e = std::getenv("B3_SUN_SHADOW_LIT"); return e && *e ? float(std::atof(e)) : 0.0f; }();
            s.lit = lit > 0.0f ? lit : road_light;   // the route's open road (B3_SUN_SHADOW_LIT: a fixed level instead)
            fp.sun_shadow = s;
        }
    }
    // the diagnostics switches read once (the only setenv, vita_main / native_play, runs before the renderer)
    static const bool frame_units = std::getenv("B3_FRAME_UNITS") != nullptr;
    if (frame_units) fp.present_scale = 1.0f;   // the output shows the GS frame's bytes, not the display
    fp.sun_sprites.clear();
    if (!show_sun || !sky.has_enviro || night_on(f) || rain_on(f)) return;   // night mode, rain: no sun corona or lens flare
    // SetupCamera's mrAspectRatio = record +0x200 x +0x20C x sizeY / sizeX; graphics manager +0 scales the radius
    const SunCam& c = f.sun;
    const float aspect = c.valid && c.size[0] > 0 ? c.f200 * c.f20C * c.size[1] / c.size[0] : 0.0f;
    sun.frame(fp, display_aspect, c.valid ? c.gm0 : 0, aspect, f.sun_now);
    fp.sun_occlusion = sun_occlusion;
    static const bool sun_trace = std::getenv("B3_SUN_TRACE") != nullptr;   // read once (as above)
    if (sun_trace && c.valid) {   // SetupCamera's own projection through the captured record vs ours
        const float* d = sky.enviro.to_sun;
        const float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        float p[3], q[3];
        for (int k = 0; k < 3; ++k) p[k] = c.pos[k] + 50.0f * d[k] / l;
        for (int k = 0; k < 3; ++k) q[k] = c.m[0][k] * p[0] + c.m[1][k] * p[1] + c.m[2][k] * p[2] + c.m[3][k];
        const auto& s0 = fp.sun_sprites.empty() ? b3gfx::FrameParams::SunSprite{} : fp.sun_sprites[0];
        std::fprintf(stderr, "sun trace: game px (%.1f, %.1f) z %.2f; ours NDC centre (%.3f, %.3f) -> px (%.1f, %.1f); record pos (%.1f %.1f %.1f) eye (%.1f %.1f %.1f)\n",
                     q[0] / q[2] * c.size[0], q[1] / q[2] * c.size[1], q[2], 0.5f * (s0.rect[0] + s0.rect[2]), 0.5f * (s0.rect[1] + s0.rect[3]),
                     (0.25f * (s0.rect[0] + s0.rect[2]) + 0.5f) * 640.0f, (0.5f - 0.25f * (s0.rect[1] + s0.rect[3])) * 448.0f,
                     c.pos[0], c.pos[1], c.pos[2], fp.eye[0], fp.eye[1], fp.eye[2]);
    }
}

void View::blur_frame(const Frame& f, b3gfx::FrameParams& fp) const {
    fp.blur = b3gfx::FrameParams::RadialBlur{};
    fp.dblur = b3gfx::FrameParams::DirectionalBlur{};
    fp.post_game = post_game;
    const RadialBlurIn& b = f.blur;
    const PostIn& p = f.post;
    if (!show_blur) return;
    // CB3World::Render: CB3DirectionalBlur::Render when UpdateCamera 0x4256C0 returns 1 (and not split-screen Crash),
    // which draws while D_00665F2A is set and its amount >= 1/255 (gp D_004E1010) [C Render's test, L draft]
    const bool dir = p.valid && p.dir_on && p.dir_amount >= 0.003921568859f && (p.choice < 0 || p.choice == 1);
    if (dir) {
        // B3_BLUR_AMOUNT_SCALE scales the amount, B3_BLUR_ZOOM_SCALE the streak length (1 - zoom)
        static const float as = std::getenv("B3_BLUR_AMOUNT_SCALE") ? float(std::atof(std::getenv("B3_BLUR_AMOUNT_SCALE"))) : 1.0f;
        static const float zs = std::getenv("B3_BLUR_ZOOM_SCALE") ? float(std::atof(std::getenv("B3_BLUR_ZOOM_SCALE"))) : 1.0f;
        for (int k = 0; k < 2; ++k) {
            fp.dblur.centre[k] = p.dir_centre[k];
            fp.dblur.zoom[k] = zs == 1.0f ? p.dir_zoom[k] : 1.0f - (1.0f - p.dir_zoom[k]) * zs;
        }
        fp.dblur.amount = std::min(p.dir_amount * as, 1.0f);   // GS FIX = int(128 x amount + 0.5)
        return;
    }
    const bool radial = p.choice == 2 || (p.choice < 0 && radial_undecided);
    if (radial && b.valid && b.on && !b.crashed && b.amount > 0) fp.blur.game_amount = b.amount;
    if (!radial || !b.valid || !b.on || b.crashed || !(b.amount > 0) || blur_mask == b3gfx::kNone) return;
    // B3_RADIAL_AMOUNT_SCALE / B3_RADIAL_ZOOM_SCALE scale the amount and the zoom's (1 - uv_scale)
    static const float ras = std::getenv("B3_RADIAL_AMOUNT_SCALE") ? float(std::atof(std::getenv("B3_RADIAL_AMOUNT_SCALE"))) : 1.0f;
    static const float rzs = std::getenv("B3_RADIAL_ZOOM_SCALE") ? float(std::atof(std::getenv("B3_RADIAL_ZOOM_SCALE"))) : 1.0f;
    for (int k = 0; k < 2; ++k) {
        fp.blur.centre[k] = b.centre[k];
        fp.blur.radius[k] = b.radius[k];
        fp.blur.uv_scale[k] = rzs == 1.0f ? b.uv_scale[k] : 1.0f - (1.0f - b.uv_scale[k]) * rzs;
    }
    fp.blur.colour = b.colour;
    // B3NATIVE_RADIAL_BLUR=<percent> replaces radial_scale (BOOST BLUR, default 50 % since gsoff1) for every path; 100
    // = the decomp's model (CopyToScreen alpha = the game's amount); unset or empty: the setting.
    static const float rov = [] {
        const char* e = std::getenv("B3NATIVE_RADIAL_BLUR");
        return e && *e ? std::clamp(float(std::atof(e)) / 100.0f, 0.0f, 1.0f) : -1.0f;
    }();
    const float rs = rov >= 0.0f ? rov : radial_scale;
    fp.blur.amount = std::min(b.amount * rs * ras, 1.0f);   // GS alpha = int(0.5 + 128 x amount); radial_scale:
    fp.blur.flip = b.flip;
    fp.blur.mask = blur_mask;
}

void View::bloom_frame(const Frame& f, b3gfx::FrameParams& fp) const {
    fp.bloom = b3gfx::FrameParams::Bloom{};
    const PostIn& p = f.post;
    // CB3Bloom::Render 0x2659C0 returns while D_00665F28 is clear [C matched]
    if (!show_bloom || !p.valid || !p.bloom_on) { bloom_last = -1; return; }
    const b3asset::BloomGains g = b3asset::bloom_gains(p.bloom_threshold);
    fp.bloom.on = true;
    fp.bloom.soft = bloom_level == 1;
    fp.bloom.c = float(g.c) / 255.0f;
    // read once (the environment is set before the renderer starts); the same float atof gave per frame
    static const char* const bloom_c_env = std::getenv("B3_BLOOM_C");
    static const float bloom_c = bloom_c_env ? float(std::atof(bloom_c_env)) : 0.0f;
    if (bloom_c_env) fp.bloom.c = bloom_c;   // another threshold
    fp.bloom.k1 = float(g.k1) / 128.0f;
    fp.bloom.k2 = float(g.k2) / 128.0f;
    fp.bloom.k3 = float(g.k3) / 128.0f;
    fp.bloom.intensity = float(b3asset::bloom_intensity_rgb(p.bloom_intensity)) / 128.0f;
    fp.bloom.keep = float(b3asset::bloom_feedback_fix(p.bloom_feedback)) / 128.0f;
    fp.bloom.mode = p.bloom_reset ? 1 : p.bloom_freeze ? 2 : 0;   // Blend: p7 (reset) before p6 (freeze) [C matched]
    // renders since the last drawn frame: one per tick reached (game quality), the displayed time in ticks (PC); a jump
    // backwards or of more than 8 ticks starts the kept picture again
    const double now = double(f.tick) + (post_game ? 0.0 : double(f.alpha));
    if (free_view) {   // a free camera's bloom is its own frame's steady state, not a picture kept from the
        fp.bloom.mode = 0;   // game camera's frames (frozen while paused: ghost glows in the free view)
        fp.bloom.renders = 60.0f;   // frame's bright part, the old picture x keep^60
        fp.bloom.restart = false;
        bloom_last = -1;     // back on the game camera: started again
        return;
    }
    const double d = now - bloom_last;
    fp.bloom.restart = bloom_last < 0 || d < 0 || d > 8;
    fp.bloom.renders = fp.bloom.restart ? 1.0f : float(d);
    bloom_last = now;
    static const bool post_trace = std::getenv("B3_POST_TRACE") != nullptr;   // read once
    if (post_trace)
        std::fprintf(stderr, "post trace: tick %zu bloom c %.4f k %.3f %.3f %.3f intensity %.3f keep %.3f mode %d renders %.2f restart %d;"
                     " directional %.3f centre (%.3f, %.3f) zoom %.5f; radial %.3f; choice %d\n", f.tick, double(fp.bloom.c), double(fp.bloom.k1),
                     double(fp.bloom.k2), double(fp.bloom.k3), double(fp.bloom.intensity), double(fp.bloom.keep), fp.bloom.mode,
                     double(fp.bloom.renders), int(fp.bloom.restart), double(fp.dblur.amount), double(fp.dblur.centre[0]),
                     double(fp.dblur.centre[1]), double(fp.dblur.zoom[0]), double(fp.blur.amount), p.choice);
    if (post_trace)
        std::fprintf(stderr, "post trace: captured directional on %d amount %.4f centre (%.3f, %.3f) zoom %.5f time %.3f; radial amount %.3f crashed %d\n",
                     int(p.dir_on), double(p.dir_amount), double(p.dir_centre[0]), double(p.dir_centre[1]), double(p.dir_zoom[0]),
                     double(p.dir_time), double(f.blur.amount), int(f.blur.crashed));
}

// view.h cars_job: the worker's scan moved into `cars` (waited for when not done); once
void View::cars_join() {
    if (!cars_job) return;
    const std::shared_ptr<std::future<std::vector<CarFile>>> job = std::move(cars_job);
    cars_job.reset();
    const auto t0 = std::chrono::steady_clock::now();
    const bool ready = job->wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    try {
        cars = job->get();
    } catch (const std::exception& e) {
        std::printf("[b3live] BOOT-3 car scan: the worker failed (%s): no car files\n", e.what());
    } catch (...) {
        std::printf("[b3live] BOOT-3 car scan: the worker failed: no car files\n");
    }
    std::printf("[b3live] BOOT-3 car scan joined: %zu car files (%s, waited %.0f ms)\n", cars.size(), ready ? "done before" : "still running",
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    std::fflush(stdout);
}

int View::car_file(const ModelHead& head) {
    if (cars_job) cars_join();   // never matched against the list before the scan's result
    const auto it = head_file.find(head);
    if (it != head_file.end()) return it->second;
    return head_file[head] = match_car(cars, head, nullptr);
}

// view.h car_paint_share: the paint whose atlas `paint` gives.
int View::paint_variant(int file, int paint) {
    if (!car_paint_share || paint == 0) return paint;
    const auto& f = car_bytes(cars[std::size_t(file)]);
    if (f.size() < 0x64) return paint;
    std::uint32_t at = 0;
    std::memcpy(&at, f.data() + 0x60, 4);
    if (!at) return 0;
    return b3asset::palette_cbp_add(b3asset::Bytes{f.data(), f.size()}, at, paint) == 0 ? 0 : paint;
}

b3view::CarModel* View::car_model(b3gfx::Device& dev, int file, int paint, int lod) {
    if (!car_models_has(file, paint, lod)) {   // a load (the file's read included) timed for the pass lines
        const auto tl = std::chrono::steady_clock::now();
        b3view::CarModel* m = car_model_load(dev, file, paint, lod);
        pass_car_ns += std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tl).count());
        ++pass_car_n;
        return m;
    }
    return car_model_load(dev, file, paint, lod);
}

bool View::car_models_has(int file, int paint, int lod) {
    auto& cf = cars[std::size_t(file)];
    if (cf.bytes.empty() && !cf.partial) return false;   // (its file not read yet: a load)
    const auto& b = car_bytes(cf);
    if (b.empty()) return false;
    const int block = b3view::car_lod_block(b, lod);
    const auto it = car_models.find({file, paint_variant(file, paint), block});
    return it != car_models.end() && it->second;
}

b3view::CarModel* View::car_model_load(b3gfx::Device& dev, int file, int paint, int lod) {
    auto& cf = cars[std::size_t(file)];
    if (car_bytes(cf).empty()) return nullptr;
    const int block = b3view::car_lod_block(car_bytes(cf), lod);
    paint = paint_variant(file, paint);
    auto& slot = car_models[{file, paint, block}];
    if (!thumb_model_) thumb_only_models.erase({file, paint, block});   // the scene's (kept)
    else if (!slot) thumb_only_models.insert({file, paint, block});     // a thumbnail's only (thumb_models_release)
    if (slot) return slot->scene.items.empty() ? nullptr : slot.get();
    if (car_async_ && car_paint_share && !car_ready_.empty()) {   // a ready atlas half with no base loaded: its block's
        // ready whole half (another paint) made first
        const auto r = car_ready_.find({file, paint, block});
        bool have_base = false;
        for (auto it = car_models.lower_bound({file, INT_MIN, INT_MIN}); it != car_models.end() && std::get<0>(it->first) == file; ++it)
            have_base = have_base || (std::get<2>(it->first) == block && it->second && !it->second->scene.items.empty() &&
                                      it->second->scene.textures.size() == 1);
        if (r != car_ready_.end() && r->second.how == 1 && !have_base) {
            int q = INT_MIN;
            for (const auto& [k, v] : car_ready_)
                if (std::get<0>(k) == file && std::get<2>(k) == block && v.how == 2 && v.block == block) { q = std::get<1>(k); break; }
            if (q != INT_MIN) {
                ++car_async_st_.bases;
                car_model_load(dev, file, q, lod);   // (its own slot: `slot` above stays valid, std::map nodes do not move)
            }
        }
    }
    slot = std::make_unique<b3view::CarModel>();
    std::string why;
    const auto t0 = b3live::FastClock::now();
    // another paint of the same (file, block) loaded: its geometry and draws shared, only this paint's atlas decoded
    // and uploaded (read_car's palette changes nothing else)
    const b3view::CarModel* base = nullptr;
    if (car_paint_share)
        for (auto it = car_models.lower_bound({file, INT_MIN, INT_MIN}); it != car_models.end() && std::get<0>(it->first) == file; ++it)
            if (std::get<2>(it->first) == block && it->second && it->second.get() != slot.get() && !it->second->scene.items.empty() &&
                it->second->scene.textures.size() == 1) { base = it->second.get(); break; }
    bool ok = false;
    // this model's CPU half from the route load's workers (fastroute.h), used when it is the way taken here
    const fastroute::CarKey key{file, paint, block};
    const auto ready_it = car_ready_.empty() ? car_ready_.end() : car_ready_.find(key);
    fastroute::CarReady* ready = ready_it == car_ready_.end() ? nullptr : &ready_it->second;
    if (base && ready && ready->how == 1) {
        const b3gfx::TextureId old = base->scene.textures[0], tex = dev.create_prepared(ready->atlas.tex);
        *slot = *base;
        slot->scene.textures[0] = tex;
        for (auto& it : slot->scene.items)
            if (it.texture == old) it.texture = tex;
        ++car_paint_variants;
        ++car_ready_used_;
        if (car_async_ && !car_loading_ahead) ++car_async_st_.drawn_ready;   // a draw's load took a worker's atlas half
        ok = true;
    } else if (base) {
        const auto& f = car_bytes(cf);
        std::uint32_t at = 0;
        std::memcpy(&at, f.data() + 0x60, 4);
        b3asset::GsMemory gs;
        b3asset::DecodedRaster r;
        if (at && b3asset::decode_raster(b3asset::Bytes{f.data(), f.size()}, at, gs, r, paint, &why) && !r.levels.empty()) {
            std::vector<b3gfx::TextureLevel> lv;
            for (const auto& l : r.levels) lv.push_back({l.w, l.h, l.rgba.data()});
            b3gfx::CarAtlasScope car_atlas;   // (PAINT-TEX)
            const b3gfx::TextureId old = base->scene.textures[0], tex = dev.create_texture(lv);
            *slot = *base;
            slot->scene.textures[0] = tex;
            for (auto& it : slot->scene.items)
                if (it.texture == old) it.texture = tex;
            ++car_paint_variants;
            ok = true;
        }
    }
    if (!ok && ready && ready->how == 2 && ready->block == block) {
        ok = b3view::build_car_model(dev, car_bytes(cf), block, std::move(ready->model), *slot, &why, &ready->tex);
        ++car_ready_used_;
        if (car_async_ && !car_loading_ahead) ++car_async_st_.drawn_ready;   // a draw's load took a worker's whole half
    } else if (!ok) {
        ok = b3view::load_car_model(dev, car_bytes(cf), paint, block, *slot, &why);
    }
    if (ready) car_ready_.erase(ready_it);
    if (!car_loading_ahead && car_prefetch > 0) {   // dlworld fix 1: a load the prefetch did not cover
        ++car_loads_demand;
        std::fprintf(stderr, "[b3live] car model on demand: %s paint %d block %d%s, %.1f ms\n", cf.path.c_str(), paint, block,
                     base ? " (its atlas only)" : "", std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count());
    }
    if (car_loading_ahead) ++car_loads_ahead;
    if (!ok) {
        std::fprintf(stderr, "car %s: %s\n", cf.path.c_str(), why.c_str());
        return nullptr;
    }
    release_model_cpu(slot->scene.model);
    car_set_note(file, paint, block);
    if (thumb_model_ && std::getenv("B3_THUMB_LOG"))
        std::fprintf(stderr, "car thumbnails: model %s palette %d loaded (%.1f ms)\n", cf.path.c_str(), paint,
                     std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count());
    return slot.get();
}

// dlworld fix 1 (view.h car_prefetch): the car files of a new head list read, every listed vehicle's LOD blocks queued
void View::prefetch_cars(const std::vector<ModelHead>& heads, const std::vector<Vehicle>& vehicles) {
    if (cars_job) cars_join();
    if (car_prefetch <= 0) return;
    const b3live::LoopStallScope stall("prefetch_cars", "car files read, LOD blocks queued");
    if (heads.size() < car_heads_seen) car_heads_seen = 0;
    if (heads.size() > car_heads_seen) {
        for (std::size_t h = car_heads_seen; h < heads.size(); ++h)
            if (const int file = car_file(heads[h]); file >= 0) {
                // the feed's head list is the session's (every vehicle seen so far) and View::clear starts it again at
                // each route
                const CarFile& cf = cars[std::size_t(file)];
                if (cf.dropped || (!cf.bytes.empty() && !cf.partial)) continue;
                car_bytes(cf);
            }
        car_heads_seen = heads.size();
        car_prefetch_all = true;
    }
    for (const auto& v : vehicles) {
        if (v.model < 0 || std::size_t(v.model) >= heads.size()) continue;
        const int file = car_file(heads[std::size_t(v.model)]);
        if (file < 0) continue;
        const int paint = paint_variant(file, v.paint);
        if (!car_pairs_seen.insert({file, paint}).second) continue;
        const auto& bytes = car_bytes(cars[std::size_t(file)]);
        int last = -2;
        for (int lod = 0; lod <= 4; ++lod) {
            const int block = b3view::car_lod_block(bytes, lod);
            if (block < 0 || block == last) continue;
            last = block;
            if (!car_models.count({file, paint, block})) car_queue.emplace_back(file, paint, lod);
        }
    }
}

void View::prefetch_load(b3gfx::Device& dev) {
    if (car_prefetch <= 0) return;
    if (car_async_step(dev)) return;   // B3NATIVE_CAR_ASYNC: the race's models from a worker's CPU halves
    std::size_t n =car_prefetch_all ? car_queue.size() : std::min(car_queue.size(), std::size_t(car_prefetch));
    car_prefetch_all = false;
    car_loading_ahead = true;
    std::size_t k = 0;
    for (; k < car_queue.size() && n > 0; ++k) {
        const auto [file, paint, lod] = car_queue[k];
        const int block = b3view::car_lod_block(car_bytes(cars[std::size_t(file)]), lod);
        if (car_models.count({file, paint, block})) continue;   // drawn (and loaded) meanwhile: no budget used
        const auto tl = std::chrono::steady_clock::now();
        car_model(dev, file, paint, lod);
        --n;
        if (car_set_open && !car_set_stepping && ++race_model_loads <= 40)   // a model made in the race
            std::printf("[b3live] CARSET-GAME race model load %llu: %s paint %d lod %d (block %d), %.1f ms\n",
                        static_cast<unsigned long long>(race_model_loads), cars[std::size_t(file)].path.c_str(), paint, lod,
                        block, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tl).count());
    }
    car_loading_ahead = false;
    car_queue.erase(car_queue.begin(), car_queue.begin() + std::ptrdiff_t(k));
}

// view.h car_set: a path's last `n` components joined with '/' ("PVEH/COMP/CAR15.BTV", "US_C2_V1" with '_')
static std::string path_tail(const std::string& p, int n, char join) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : p) {
        if (c == '/' || c == '\\') { if (!cur.empty()) parts.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) parts.push_back(cur);
    std::string out;
    for (std::size_t i = parts.size() > std::size_t(n) ? parts.size() - std::size_t(n) : 0; i < parts.size(); ++i) {
        if (!out.empty()) out += join;
        out += parts[i];
    }
    return out;
}

bool View::fast_ok() { return fastroute::on() && !b3asset::hd_textures() && !keep_model_cpu(); }

std::string View::car_set_file(const std::string& route) {
    const char* e = std::getenv("B3_CAR_SET");
    std::string dir;
#if defined(__vita__)
    if (!e || !*e) dir = "ux0:data/burnout3/carsets";   // our data folder
#endif
    if (e && *e && std::strcmp(e, "0") != 0) dir = e;
    if (dir.empty() || route.empty()) return {};
    // B3_CAR_SET_CLEAR=1, default 0: the folder's lists removed once a run (a route's first race on every run of an
    // item)
    static const bool clear = [] { const char* c = std::getenv("B3_CAR_SET_CLEAR"); return c && *c == '1'; }();
    static std::once_flag cleared;
    if (clear)
        std::call_once(cleared, [&dir] {
            std::error_code e3;
            std::size_t n = 0;
            for (fs::directory_iterator it(dir, e3), end; !e3 && it != end; it.increment(e3))
                if (it->path().extension() == ".txt") { std::error_code e4; if (fs::remove(it->path(), e4)) ++n; }
            std::printf("[b3live] CARSET-GAME B3_CAR_SET_CLEAR 1: %zu lists removed from %s\n", n, dir.c_str());
        });
    const std::string path = dir + "/" + path_tail(route, 2, '_') + ".txt";
    // B3_CAR_SET_SIBLING=1, default 0: a route raced for the first time (no set file yet) starts from the other
    // direction's set (<area>_<X>_V1 <-> _V2: the same road), copied to its own file
    static const bool sibling = [] { const char* s = std::getenv("B3_CAR_SET_SIBLING"); return s && *s == '1'; }();
    std::error_code ec;
    if (sibling && path.size() > 7 && !fs::exists(path, ec)) {
        const std::size_t v = path.size() - 5;   // "..._V1.txt": the direction digit
        if (path.compare(v - 2, 2, "_V") == 0 && (path[v] == '1' || path[v] == '2')) {
            std::string sib = path;
            sib[v] = path[v] == '1' ? '2' : '1';
            std::error_code e2;
            if (fs::exists(sib, e2) && fs::copy_file(sib, path, e2))
                std::printf("[b3live] MEM-M2 car set: %s started from %s (B3_CAR_SET_SIBLING 1)\n", path.c_str(), sib.c_str());
        }
    }
    return path;
}

// carpre1's car_paint on a file's bytes (the workers' copy of it)
static int car_paint_of(const std::vector<std::uint8_t>& f, int paint, bool share) {
    if (!share || paint == 0) return paint;
    if (f.size() < 0x64) return paint;
    std::uint32_t at = 0;
    std::memcpy(&at, f.data() + 0x60, 4);
    if (!at) return 0;
    return b3asset::palette_cbp_add(b3asset::Bytes{f.data(), f.size()}, at, paint) == 0 ? 0 : paint;
}

// one car file's queued models ((paint, lod) in the queue's order), as car_model will take them
static void fast_car_file(fastroute::Load& L, fastroute::Scratch& s, int file, const std::vector<std::uint8_t>& f,
                          const std::vector<std::pair<int, int>>& entries, std::map<int, bool> loaded, std::set<std::pair<int, int>> done,
                          bool share) {
    for (const auto& [paint0, lod] : entries) {
        const int block = b3view::car_lod_block(f, lod);
        if (block < 0) continue;
        const int paint = car_paint_of(f, paint0, share);
        if (!done.insert({paint, block}).second) continue;
        const fastroute::CarKey key{file, paint, block};
        if (!L.room()) { ++L.car_failed; continue; }   // the heap bound
        {
            std::lock_guard<std::mutex> l(L.mu);
            if (L.cars.count(key)) {   // (made before: the set's; a whole one-texture model is a base)
                const auto& c = L.cars[key];
                if (c.how == 2) loaded[block] = loaded[block] || c.model.textures.size() == 1;
                continue;
            }
        }
        fastroute::CarReady cr;
        const auto base = loaded.find(block);
        if (share && base != loaded.end() && base->second) {
            std::uint32_t at = 0;
            std::memcpy(&at, f.data() + 0x60, 4);
            b3asset::DecodedRaster r;
            if (at && b3asset::decode_raster(b3asset::Bytes{f.data(), f.size()}, at, s.gs(), r, paint) && !r.levels.empty()) {
                std::vector<b3gfx::TextureLevel> lv;
                for (const auto& l : r.levels) lv.push_back({l.w, l.h, l.rgba.data()});
                {
                    b3gfx::CarAtlasScope car_atlas;   // (PAINT-TEX)
                    cr.atlas.tex = L.dev->prepare_texture(lv);
                }
                if (!cr.atlas.tex || !L.take(cr.atlas.tex->bytes)) { ++L.car_failed; continue; }
                for (const auto& l : r.levels) cr.atlas.sizes.emplace_back(l.w, l.h);
                cr.how = 1;
                std::lock_guard<std::mutex> l(L.mu);
                L.cars.emplace(key, std::move(cr));
                ++L.car_ready;
                continue;
            }
        }
        std::string why;
        int blk = -1;
        if (!b3view::decode_car_model(f, paint, block, cr.model, blk, &why) || blk != block || cr.model.vertices.empty()) {
            ++L.car_failed;
            continue;
        }
        loaded[block] = loaded[block] || cr.model.textures.size() == 1;
        cr.tex.resize(cr.model.textures.size());
        std::size_t bytes = 0;
        for (std::size_t i = 0; i < cr.model.textures.size(); ++i) {
            auto& t = cr.model.textures[i];
            if (t.levels.empty() || t.levels[0].rgba.empty()) continue;
            std::vector<b3gfx::TextureLevel> lv;
            for (const auto& l : t.levels) lv.push_back({l.w, l.h, l.rgba.empty() ? nullptr : l.rgba.data()});
            b3gfx::CarAtlasScope car_atlas;   // (PAINT-TEX)
            b3gfx::Device::PreparedTex pt = L.dev->prepare_texture(lv);
            if (!pt) continue;
            bytes += pt->bytes;
            for (auto& l : t.levels) {
                cr.tex[i].sizes.emplace_back(l.w, l.h);
                std::vector<std::uint8_t>().swap(l.rgba);
            }
            cr.tex[i].tex = std::move(pt);
        }
        if (!L.take(bytes)) { ++L.car_failed; continue; }
        cr.how = 2;
        cr.block = block;
        std::lock_guard<std::mutex> l(L.mu);
        L.cars.emplace(key, std::move(cr));
        ++L.car_ready;
    }
}

void View::fast_car_set(fastroute::Load& L, std::vector<std::string> paths, std::string set_file, bool paint_share) {
    if (set_file.empty() || !L.dev || !L.pool) return;
    L.pool->submit([&L, paths = std::move(paths), set_file = std::move(set_file), paint_share](fastroute::Scratch&) {
        // the set as car_set_load reads it, in its order (a std::set of (file, paint, block))
        std::set<std::tuple<int, int, int>> set;
        if (std::FILE* fh = std::fopen(set_file.c_str(), "r")) {
            std::map<std::string, int> by_tail;
            for (std::size_t i = 0; i < paths.size(); ++i) by_tail[path_tail(paths[i], 3, '/')] = int(i);
            char name[256];
            int paint = 0, block = 0;
            while (std::fscanf(fh, "%255s %d %d", name, &paint, &block) == 3) {
                const auto it = by_tail.find(name);
                if (it == by_tail.end() || paint < 0 || paint > 255 || block < 0 || block > 4) continue;
                set.insert({it->second, paint, block});
            }
            std::fclose(fh);
        }
        std::map<int, std::vector<std::pair<int, int>>> by_file;
        for (const auto& [file, paint, block] : set) by_file[file].emplace_back(paint, block);
        for (auto& [file, entries] : by_file) {
            const std::string path = paths[std::size_t(file)];
            L.pool->submit([&L, file, path, entries = std::move(entries), paint_share](fastroute::Scratch& s) {
                loadarena::Scope arena(loadarena::kRoute);   // the car models in the route arena
                L.note_car_time();
                if (!L.room()) return;   // the heap bound
                std::vector<std::uint8_t> f;
                {   // (the file's bytes join the car files kept across routes: the heap's)
                    loadarena::Scope heap(loadarena::kHeap);
                    if (!b3asset::read_file(path, f)) return;
                }
                fast_car_file(L, s, file, f, entries, {}, {}, paint_share);
                {
                    std::lock_guard<std::mutex> l(L.mu);
                    L.car_files.emplace(file, std::move(f));
                }
                L.note_car_time();
            });
        }
    });
}

void View::fast_car_queue(fastroute::Load& L) {
    if (!L.dev || !L.pool) return;
    // the queue in its order, per file; what car_models holds already (blocks with a base, keys loaded)
    std::map<int, std::vector<std::pair<int, int>>> by_file;
    for (const auto& [file, paint, lod] : car_queue) by_file[file].emplace_back(paint, lod);
    {   // (the workers' set models, already taken into car_ready_, go back to L.cars: fast_car_file sees them as made)
        std::lock_guard<std::mutex> l(L.mu);
        for (auto& [k, v] : car_ready_) L.cars.emplace(k, std::move(v));
        car_ready_.clear();
    }
    for (auto& [file, entries] : by_file) {
        const std::vector<std::uint8_t>& f = car_bytes(cars[std::size_t(file)]);   // (read here; unchanged while the jobs run)
        std::map<int, bool> loaded;
        std::set<std::pair<int, int>> done;
        for (auto it = car_models.lower_bound({file, INT_MIN, INT_MIN}); it != car_models.end() && std::get<0>(it->first) == file; ++it) {
            const bool base = it->second && !it->second->scene.items.empty() && it->second->scene.textures.size() == 1;
            loaded[std::get<2>(it->first)] = loaded[std::get<2>(it->first)] || base;
            done.insert({std::get<1>(it->first), std::get<2>(it->first)});
        }
        const bool share = car_paint_share;
        L.pool->submit([&L, file, &f, entries = std::move(entries), loaded, done, share](fastroute::Scratch& s) {
            loadarena::Scope arena(loadarena::kRoute);   // the car models in the route arena
            fast_car_file(L, s, file, f, entries, loaded, done, share);
        });
    }
    fastroute::Scratch s;
    L.pool->help_until_idle(s);
    std::lock_guard<std::mutex> l(L.mu);
    for (auto& [k, v] : L.cars) car_ready_.emplace(k, std::move(v));
    L.cars.clear();
}

// view.h car_set_fast: fast_car_queue without the wait: one job per file of the queue on L's workers (with a copy of
// the file's bytes), each marking its file done (L.car_queue_done)
void View::fast_car_queue_async(fastroute::Load& L) {
    car_set_files_wait.clear();
    if (!L.dev || !L.pool) return;
    std::map<int, std::vector<std::pair<int, int>>> by_file;
    for (const auto& [file, paint, lod] : car_queue) by_file[file].emplace_back(paint, lod);
    {
        std::lock_guard<std::mutex> l(L.mu);
        for (auto& [k, v] : car_ready_) L.cars.emplace(k, std::move(v));
        car_ready_.clear();
        L.car_queue_done.clear();
    }
    for (auto& [file, entries] : by_file) fast_car_file_async(L, file, std::move(entries));
}

void View::fast_car_file_async(fastroute::Load& L, int file, std::vector<std::pair<int, int>> entries) {
    std::shared_ptr<const std::vector<std::uint8_t>> f;
    {   // the job's copy is transient (freed after its job): the load arena, not among the route arena's models
        const std::vector<std::uint8_t>& bytes = car_bytes(cars[std::size_t(file)]);
        loadarena::Scope copy(loadarena::kLoad);
        f = std::make_shared<const std::vector<std::uint8_t>>(bytes);
    }
    std::map<int, bool> loaded;
    std::set<std::pair<int, int>> done;
    for (auto it = car_models.lower_bound({file, INT_MIN, INT_MIN}); it != car_models.end() && std::get<0>(it->first) == file; ++it) {
        const bool base = it->second && !it->second->scene.items.empty() && it->second->scene.textures.size() == 1;
        loaded[std::get<2>(it->first)] = loaded[std::get<2>(it->first)] || base;
        done.insert({std::get<1>(it->first), std::get<2>(it->first)});
    }
    const bool share = car_paint_share;
    car_set_files_wait.insert(file);
    L.pool->submit([&L, file, f, entries = std::move(entries), loaded, done, share](fastroute::Scratch& s) {
        struct Mark { fastroute::Load& L; int file; ~Mark() { std::lock_guard<std::mutex> l(L.mu); L.car_queue_done.insert(file); } } mark{L, file};
        loadarena::Scope arena(loadarena::kRoute);   // the car models in the route arena
        fast_car_file(L, s, file, *f, entries, loaded, done, share);
    });
}

// view.h car_async_: the converted bytes a half holds (fastroute's L.take counted them)
static std::size_t car_ready_bytes(const fastroute::CarReady& r) {
    std::size_t b = r.atlas.tex ? r.atlas.tex->bytes : 0;
    for (const auto& t : r.tex) b += t.tex ? t.tex->bytes : 0;
    return b;
}

void View::car_async_line(const char* why) {
    const CarAsyncStats& s = car_async_st_;
    std::printf("[b3live] RC-1 car async (B3NATIVE_CAR_ASYNC 1, %s): %llu file jobs, %llu halves made (%d refused / failed), %llu dropped "
                "(made meanwhile); %llu models from halves here (GPU half %.1f ms avg, %.1f max), %llu made whole here (%.1f ms avg, %.1f "
                "max), %llu queue entries held back for a running job; %llu passes; CARSET-GAME's dropped models: %llu files sent, %llu "
                "draws' loads took a half, %llu ready bases made first\n",
                why, (unsigned long long)s.jobs, (unsigned long long)s.halves, car_async_ ? car_async_->car_failed.load() : 0,
                (unsigned long long)s.dropped, (unsigned long long)s.made_ready, s.made_ready ? s.gpu_ms / double(s.made_ready) : 0.0,
                s.gpu_max_ms, (unsigned long long)s.made_full, s.made_full ? s.full_ms / double(s.made_full) : 0.0, s.full_max_ms,
                (unsigned long long)s.held_back, (unsigned long long)s.passes, (unsigned long long)s.dropped_sent,
                (unsigned long long)s.drawn_ready, (unsigned long long)s.bases);
    std::fflush(stdout);
}

// one file's entries to the worker (fast_car_file_async's inputs: what car_models holds now)
void View::car_async_submit(int file, std::vector<std::pair<int, int>> entries) {
    fastroute::Load& L = *car_async_;
    std::shared_ptr<const std::vector<std::uint8_t>> f = std::make_shared<const std::vector<std::uint8_t>>(car_bytes(cars[std::size_t(file)]));
    std::map<int, bool> loaded;
    std::set<std::pair<int, int>> done;
    for (auto it = car_models.lower_bound({file, INT_MIN, INT_MIN}); it != car_models.end() && std::get<0>(it->first) == file; ++it) {
        const bool base = it->second && !it->second->scene.items.empty() && it->second->scene.textures.size() == 1;
        loaded[std::get<2>(it->first)] = loaded[std::get<2>(it->first)] || base;
        done.insert({std::get<1>(it->first), std::get<2>(it->first)});
    }
    const bool share = car_paint_share;
    car_async_wait_.insert(file);
    ++car_async_st_.jobs;
    L.pool->submit([&L, file, f, entries = std::move(entries), loaded, done, share](fastroute::Scratch& s) {
        struct Mark { fastroute::Load& L; int file; ~Mark() { std::lock_guard<std::mutex> l(L.mu); L.car_queue_done.insert(file); } } mark{L, file};
        loadarena::Scope heap(loadarena::kHeap);   // (the render thread's in-race loads use the heap: the same here)
        fast_car_file(L, s, file, *f, entries, loaded, done, share);
    });
}

bool View::car_async_step(b3gfx::Device& dev) {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_CAR_ASYNC"); return e && *e && *e != '0'; }();
    if (!on || car_async_off_ || !car_set_open || car_set_stepping || !fast_ok()) return false;   // (the race, after the car set; fastroute's halves)
    static const int per_pass = [] { const char* e = std::getenv("B3NATIVE_CAR_ASYNC_PER_PASS"); return e && *e ? std::max(1, std::atoi(e)) : 1; }();
    if (!car_async_) {   // one worker, made at the race's first pass that has a queue
        if (car_queue.empty() && csg_dropped_keys_.empty()) return true;
        auto L = std::make_shared<fastroute::Load>();
        L->dev = &dev;
        L->base_prio = fastroute::current_prio();
        L->budget = std::size_t(std::max(1, [] { const char* e = std::getenv("B3NATIVE_CAR_ASYNC_MB"); return e && *e ? std::atoi(e) : 24; }())) << 20;
        L->ceiling = fastroute::heap_ceiling_default();
        L->job_reserve = std::size_t(4) << 20;
        L->decode_reserve = 0;
        unsigned mask = 0;
        int prio = 0;
#if defined(__vita__)
        mask = b3live::core_spec(std::getenv("B3NATIVE_CAR_ASYNC_CORE"), "13").mask;
        const int steps = [] { const char* e = std::getenv("B3NATIVE_CAR_ASYNC_PRIO"); return e && *e ? std::atoi(e) : 2; }();
        prio = L->base_prio > 0 ? std::clamp(L->base_prio + steps, 64, 191) : 0;
#endif
        L->pool = std::make_unique<fastroute::Pool>(1, mask, prio);
        car_async_ = std::move(L);
        std::printf("[b3live] RC-1 car async (B3NATIVE_CAR_ASYNC 1): one worker, mask 0x%X, priority %d (the render thread's %d), %d model(s) a "
                    "pass from halves, %zu MB held at most\n", mask, prio, car_async_->base_prio, per_pass, car_async_->budget >> 20);
        std::fflush(stdout);
    }
    fastroute::Load& L = *car_async_;
    ++car_async_st_.passes;
    // queues them again, so each is made on demand at its first draw, 50-180 ms): their CPU halves made now
    // 0. CARSET-GAME's models dropped at the load under its memory floor (their pairs marked seen: prefetch_cars never
    if (!csg_dropped_keys_.empty()) {
        std::map<int, std::vector<std::pair<int, int>>> by_file;
        for (const auto& [file, paint, lod] : csg_dropped_keys_) {
            if (car_async_wait_.count(file) || !car_async_sent_.insert({file, paint, lod}).second) continue;
            const int block = b3view::car_lod_block(car_bytes(cars[std::size_t(file)]), lod);
            if (car_models.count({file, paint, block})) continue;
            by_file[file].emplace_back(paint, lod);
        }
        csg_dropped_keys_.clear();
        for (auto& [file, entries] : by_file) {
            car_async_submit(file, std::move(entries));
            car_async_st_.dropped_sent += 1;
        }
    }
    // 1. the finished files' halves into car_ready_ (a half whose model was made meanwhile: dropped)
    {
        std::lock_guard<std::mutex> l(L.mu);
        for (const int file : L.car_queue_done) {
            for (auto it = L.cars.begin(); it != L.cars.end();) {
                if (std::get<0>(it->first) != file) { ++it; continue; }
                const std::size_t b = car_ready_bytes(it->second);
                L.held -= std::min<std::size_t>(b, L.held.load());
                const auto m = car_models.find(it->first);
                if ((m != car_models.end() && m->second) || car_ready_.count(it->first)) ++car_async_st_.dropped;
                else {
                    car_ready_.emplace(it->first, std::move(it->second));
                    ++car_async_st_.halves;
                }
                it = L.cars.erase(it);
            }
            car_async_wait_.erase(file);
        }
        L.car_queue_done.clear();
    }
    // 2. the queue's entries not handed yet, one job per file (fast_car_file_async's inputs: what car_models holds now)
    {
        std::map<int, std::vector<std::pair<int, int>>> by_file;
        for (const auto& [file, paint, lod] : car_queue) {
            if (car_async_wait_.count(file) || !car_async_sent_.insert({file, paint, lod}).second) continue;
            const int block = b3view::car_lod_block(car_bytes(cars[std::size_t(file)]), lod);
            if (car_models.count({file, paint, block})) continue;
            by_file[file].emplace_back(paint, lod);
        }
        for (auto& [file, entries] : by_file) car_async_submit(file, std::move(entries));
    }
    // 3. at most per_pass models made here, in the queue's order; entries whose file job still runs stay queued
    std::vector<std::tuple<int, int, int>> keep;
    int made = 0;
    car_loading_ahead = true;
    for (const auto& e : car_queue) {
        const auto [file, paint, lod] = e;
        const int block = b3view::car_lod_block(car_bytes(cars[std::size_t(file)]), lod);
        if (car_models.count({file, paint, block})) continue;   // drawn (and loaded) meanwhile
        if (car_async_wait_.count(file)) { keep.push_back(e); ++car_async_st_.held_back; continue; }
        if (made >= per_pass) { keep.push_back(e); continue; }
        const bool half = car_ready_.count(fastroute::CarKey{file, paint_variant(file, paint), block}) != 0;
        const auto tl = std::chrono::steady_clock::now();
        car_model(dev, file, paint, lod);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tl).count();
        ++made;
        if (half) { ++car_async_st_.made_ready; car_async_st_.gpu_ms += ms; car_async_st_.gpu_max_ms = std::max(car_async_st_.gpu_max_ms, ms); }
        else { ++car_async_st_.made_full; car_async_st_.full_ms += ms; car_async_st_.full_max_ms = std::max(car_async_st_.full_max_ms, ms); }
        if (++race_model_loads <= 40)   // (CARSET-GAME's line, with the way taken)
            std::printf("[b3live] CARSET-GAME race model load %llu: %s paint %d lod %d (block %d), %.1f ms (RC-1: %s)\n",
                        static_cast<unsigned long long>(race_model_loads), cars[std::size_t(file)].path.c_str(), paint, lod, block, ms,
                        half ? "from the worker's half" : "made whole here");
    }
    car_loading_ahead = false;
    car_queue.swap(keep);
    car_prefetch_all = false;
    if ((car_async_st_.made_ready + car_async_st_.made_full) && made && (car_async_st_.made_ready + car_async_st_.made_full) % 20 == 0)
        car_async_line("every 20 models");
    return true;
}

// view.h car_set_game: the user memory free now (MB; -1: not known on this platform)
static double csg_free_mb() {
#if defined(__vita__)
    SceKernelFreeMemorySizeInfo fm{};
    fm.size = sizeof fm;
    if (sceKernelGetFreeMemorySize(&fm) >= 0) return double(fm.size_user) / (1024.0 * 1024.0);
#endif
    return -1;
}
static double csg_floor_mb() {
    static const double v = [] { const char* e = std::getenv("B3NATIVE_CARSET_GAME_FLOOR_MB"); return e && *e ? std::atof(e) : 24.0; }();
    return v;
}
// view.h csg_base_kept: the floor for a model that brings its geometry (-1: off)
static double csg_base_floor_mb() {
    static const double v = [] { const char* e = std::getenv("B3NATIVE_CARSET_GAME_BASE_FLOOR_MB"); return e && *e ? std::atof(e) : -1.0; }();
    return v;
}

// true when no paint of (file, block) is loaded with the geometry car_model_load would share: this model's load makes
// its geometry, not a paint atlas only
bool View::csg_brings_geometry(int file, int block) const {
    if (!car_paint_share) return true;
    for (auto it = car_models.lower_bound({file, INT_MIN, INT_MIN}); it != car_models.end() && std::get<0>(it->first) == file; ++it)
        if (std::get<2>(it->first) == block && it->second && !it->second->scene.items.empty() && it->second->scene.textures.size() == 1)
            return false;
    return true;
}

void View::car_set_game(b3gfx::Device& dev, bool async) {
    (void)dev;
    if (!b3live::traffic_hint::on() || route.empty()) return;
    std::string key = path_tail(route, 2, '_');
    for (char& c : key) c = char(std::toupper(static_cast<unsigned char>(c)));
    std::vector<std::string> names;
    if (!b3live::traffic_hint::take(key, csg_gen, csg_seen, names) || names.empty()) return;
    std::map<std::string, int> by_tail;
    for (std::size_t i = 0; i < cars.size(); ++i) {
        std::string t = path_tail(cars[i].path, 3, '/');
        for (char& c : t) c = char(std::toupper(static_cast<unsigned char>(c)));
        by_tail[t] = int(i);
    }
    std::map<int, std::vector<std::pair<int, int>>> fresh;   // file -> its new (paint, lod) entries
    for (const std::string& n : names) {
        csg_names.push_back(n);
        const auto it = by_tail.find(n);
        if (it == by_tail.end()) { ++csg_unknown; continue; }
        const int file = it->second;
        const auto& bytes = car_bytes(cars[std::size_t(file)]);   // (read here: on the loading screen)
        if (bytes.empty()) { ++csg_unknown; continue; }
        int palettes = 1;   // the atlas raster's palette count (raster +0xA0; read_car's paints past it are paint 0's)
        if (bytes.size() >= 0x64) {
            std::uint32_t at = 0;
            std::memcpy(&at, bytes.data() + 0x60, 4);
            if (at && std::size_t(at) + 0xA1 <= bytes.size()) palettes = std::clamp(int(bytes[at + 0xA0]), 1, 8);
        }
        std::set<int> paints;
        for (int p = 0; p < palettes; ++p) paints.insert(paint_variant(file, p));
        for (const int paint : paints) {
            int last = -2;
            for (int lod = 0; lod <= 4; ++lod) {   // (prefetch_cars' blocks)
                const int block = b3view::car_lod_block(bytes, lod);
                if (block < 0 || block == last) continue;
                last = block;
                if (!csg_keys.insert({file, paint, lod}).second) continue;
                ++csg_queued;
                if (car_models.count({file, paint, block})) continue;
                bool queued = false;
                for (const auto& [qf, qp, ql] : car_queue)
                    if (qf == file && qp == paint && b3view::car_lod_block(bytes, ql) == block) { queued = true; break; }
                if (queued) continue;
                ++csg_new;
                car_queue.emplace_back(file, paint, lod);
                fresh[file].emplace_back(paint, lod);
            }
        }
    }
    // a file with no job in flight gets one now (one with a job: the rest made by car_set_step on this thread)
    if (async && car_set_fast && car_set_fast->pool)
        for (auto& [file, entries] : fresh) {
            if (car_set_files_wait.count(file)) continue;
            {
                std::lock_guard<std::mutex> l(car_set_fast->mu);
                car_set_fast->car_queue_done.erase(file);   // (an earlier job's mark: taken already)
            }
            fast_car_file_async(*car_set_fast, file, std::move(entries));
        }
}

void View::car_set_load(b3gfx::Device& dev, const std::vector<ModelHead>& heads, const std::vector<Vehicle>& vehicles, fastroute::Load* fast) {
    if (cars_job) cars_join();
    if (car_prefetch <= 0) return;
    loadarena::Scope arena(loadarena::kRoute);   // the car set's models (view.clear frees them) in the route arena
    const auto t0 = b3live::FastClock::now();
    const std::uint64_t ahead0 = car_loads_ahead, var0 = car_paint_variants, used0 = car_ready_used_;
    car_set.clear();
    car_set_path.clear();
    car_set_open = true;
    if (fast) {   // the workers' car set (its files read, its models' CPU halves)
        std::lock_guard<std::mutex> l(fast->mu);
        for (auto& [file, bytes] : fast->car_files)
            if (std::size_t(file) < cars.size() && cars[std::size_t(file)].bytes.empty()) {
                cars[std::size_t(file)].bytes = std::move(bytes);
                cars[std::size_t(file)].used = car_file_epoch().load(std::memory_order_relaxed);
            }
        fast->car_files.clear();
        for (auto& [k, v] : fast->cars) car_ready_.emplace(k, std::move(v));
        fast->cars.clear();
    }
    std::size_t listed = 0, unknown = 0;
    car_set_path = car_set_file(route);
    if (!car_set_path.empty()) {
        if (std::FILE* fh = std::fopen(car_set_path.c_str(), "r")) {
            std::map<std::string, int> by_tail;
            for (std::size_t i = 0; i < cars.size(); ++i) by_tail[path_tail(cars[i].path, 3, '/')] = int(i);
            char name[256];
            int paint = 0, block = 0;
            while (std::fscanf(fh, "%255s %d %d", name, &paint, &block) == 3) {
                const auto it = by_tail.find(name);
                if (it == by_tail.end() || paint < 0 || paint > 255 || block < 0 || block > 4) { ++unknown; continue; }
                if (car_set.insert({it->second, paint, block}).second) ++listed;
            }
            std::fclose(fh);
        }
    }
    // the feed's newest vehicles (the race cars on the grid) and the listed traffic, all loaded now
    prefetch_cars(heads, vehicles);
    for (const auto& [file, paint, block] : car_set) car_queue.emplace_back(file, paint, block);
    // B3NATIVE_CARSET_GAME: the traffic files the game opened in this load so far (car_set_step: the rest)
    csg_gen = 0; csg_seen = 0; csg_names.clear(); csg_keys.clear();
    csg_queued = csg_new = csg_dropped = csg_unknown = 0;
    csg_dropped_keys_.clear();
    csg_base_kept = 0;
    csg_free_low_mb = -1; csg_holding = false; csg_hold_ms = 0;
    race_model_loads = 0;
    car_set_game(dev, false);
    if (car_set_slice_ms > 0) {   // the loads left to car_set_step (a budget a pass)
        car_set_stepping = true;
        car_set_t0 = std::chrono::steady_clock::now();
        car_set_ahead0 = ahead0;
        car_set_var0 = var0;
        car_set_used0 = used0;
        car_set_steps = 0;
        car_set_listed = listed;
        car_set_unknown = unknown;
        lp_ms[3] = lp_ms[4] = 0;
        car_set_wait_ms = 0;
        car_set_wait_passes = 0;
        car_set_last = std::chrono::steady_clock::now();
        car_tail_jobs_.clear();
        car_tail_st_ = CarTailStats{};
        if (car_set_fast) fast_car_queue_async(*car_set_fast);   // B3NATIVE_LOAD_CARQ: the queue's halves on the workers
        return;
    }
    car_prefetch_all = true;
    const auto t1 = b3live::FastClock::now();
    if (fast) fast_car_queue(*fast);   // the rest of the queue's CPU halves, on the workers now
    const auto t2 = b3live::FastClock::now();
    car_async_off_ = true;
    prefetch_load(dev);
    car_async_off_ = false;
    const auto t3 = b3live::FastClock::now();
    lp_ms[3] = std::chrono::duration<double, std::milli>(t2 - t1).count();
    lp_ms[4] = std::chrono::duration<double, std::milli>(t3 - t2).count();
    const std::size_t unused = car_ready_.size();
    car_ready_.clear();   // (what the loads did not take: another way taken)
    std::printf("[b3live] car set: %zu listed in %s (%zu unknown), %llu models loaded (%llu paint atlases only) in %.0f ms\n", listed,
                car_set_path.empty() ? "(none)" : car_set_path.c_str(), unknown, static_cast<unsigned long long>(car_loads_ahead - ahead0),
                static_cast<unsigned long long>(car_paint_variants - var0),
                std::chrono::duration<double, std::milli>(t3 - t0).count());
    if (fast)
        std::printf("[b3live] fastroute car set: %llu models from the workers' halves, %zu not taken; the queue's rest on the workers %.0f ms, "
                    "the loads %.0f ms\n", static_cast<unsigned long long>(car_ready_used_ - used0), unused, lp_ms[3], lp_ms[4]);
    std::fflush(stdout);
}

// view.h car_set_slice_ms: the car set's queue loaded in order (prefetch_load's way), until the budget is spent (one
// model at least); true once it is empty (the car set's line then, as car_set_load's)
bool View::car_set_step(b3gfx::Device& dev, double budget_ms) {
    if (!car_set_stepping) return true;
    loadarena::Scope arena(loadarena::kRoute);
    const auto t0 = std::chrono::steady_clock::now();
    ++car_set_steps;
    car_set_game(dev, true);   // the files the game opened since
    car_loading_ahead = true;
    std::size_t k = 0;
    for (; k < car_queue.size(); ++k) {
        if (k > 0 && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() >= budget_ms) break;
        const auto [file, paint, lod] = car_queue[k];
        // PERF-LOAD B3NATIVE_CARSET_FLOOR_ALL=1 (default 0): the floor for every queued model, not only CARSET-GAME's (EU P2_V1:
        // the listed set's paints took user memory from 48 to 9 MB as GPU pool blocks); a model left out loads at its first draw
        static const bool floor_all = [] { const char* e = std::getenv("B3NATIVE_CARSET_FLOOR_ALL"); return e && *e == '1'; }();
        if (floor_all || (!csg_keys.empty() && csg_keys.count({file, paint, lod}))) {   // the memory floor
            const double free_mb = csg_free_mb();
            if (free_mb >= 0 && (csg_free_low_mb < 0 || free_mb < csg_free_low_mb)) csg_free_low_mb = free_mb;
            if (free_mb >= 0 && free_mb < csg_floor_mb()) {
                const int block = b3view::car_lod_block(car_bytes(cars[std::size_t(file)]), lod);
                if (!car_models.count({file, paint, block})) {
                    // a geometry load kept down to its own floor
                    const double base_floor = csg_base_floor_mb();
                    if (base_floor >= 0 && free_mb >= base_floor && csg_brings_geometry(file, block)) ++csg_base_kept;
                    else {
                        ++csg_dropped;
                        // a dropped model that brings its geometry (a 120-180 ms build at its first draw) kept for the
                        // race's worker
                        if (csg_brings_geometry(file, block)) csg_dropped_keys_.emplace_back(file, paint, lod);
                        continue;
                    }
                }
            }
        }
        if (car_set_fast && car_set_files_wait.count(file)) {   // this file's halves taken once its job is done
            fastroute::Load& L = *car_set_fast;
            if (car_set_hold_wait_ms > 0) {   // the game held: wait here (bounded) instead of a still pass more
                const auto w0 = std::chrono::steady_clock::now();
                for (;;) {
                    {
                        std::lock_guard<std::mutex> l(L.mu);
                        if (L.car_queue_done.count(file)) break;
                    }
                    if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() >= car_set_hold_wait_ms) break;
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                }
                car_set_hold_waited_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count();
            }
            std::lock_guard<std::mutex> l(L.mu);
            if (!L.car_queue_done.count(file)) {   // (not yet: the loading screen drawn, again next pass)
                if (k == 0) {
                    ++car_set_wait_passes;
                    car_set_wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - car_set_last).count();
                }
                break;
            }
            for (auto it = L.cars.begin(); it != L.cars.end();)
                if (std::get<0>(it->first) == file) { car_ready_.emplace(it->first, std::move(it->second)); it = L.cars.erase(it); }
                else ++it;
            car_set_files_wait.erase(file);
        }
        const int block = b3view::car_lod_block(car_bytes(cars[std::size_t(file)]), lod);
        if (car_models.count({file, paint, block})) continue;
        if (car_tail_on() && car_tail_wait(k)) break;   // its half on a worker first (this pass ends)
        car_model(dev, file, paint, lod);
    }
    car_loading_ahead = false;
    car_queue.erase(car_queue.begin(), car_queue.begin() + std::ptrdiff_t(k));
    car_set_last = std::chrono::steady_clock::now();
    if (!car_queue.empty()) return false;
    // the queue is empty but the game's load is still on (its traffic files may come yet): held (the loading screen
    // drawn) until the loading screen goes; the game's scene wait comes after that, so it never waits for this
    if (b3live::traffic_hint::on() && b3live::route_hint::state().loading.load(std::memory_order_relaxed)) {
        static const double cap = [] { const char* e = std::getenv("B3NATIVE_CARSET_GAME_HOLD_MS"); return e && *e ? std::atof(e) : 15000.0; }();
        const auto now = std::chrono::steady_clock::now();
        if (!csg_holding) { csg_holding = true; csg_hold_t0 = now; }
        csg_hold_ms = std::chrono::duration<double, std::milli>(now - csg_hold_t0).count();
        if (csg_hold_ms < cap) return false;
    }
    car_set_stepping = false;
    car_set_fast.reset();
    car_set_files_wait.clear();
    const std::size_t unused = car_ready_.size();
    car_ready_.clear();
    car_tail_st_.dropped += car_tail_jobs_.size();   // a job left (its model made otherwise) holds no model into the race
    car_tail_jobs_.clear();
    std::printf("[b3live] car set: %zu listed in %s (%zu unknown), %llu models loaded (%llu paint atlases only) in %.0f ms (PLAY-3: in %llu "
                "slices of %.0f ms, the loading screen drawn between; %llu from the workers' halves, %zu not taken)\n", car_set_listed,
                car_set_path.empty() ? "(none)" : car_set_path.c_str(), car_set_unknown, static_cast<unsigned long long>(car_loads_ahead - car_set_ahead0),
                static_cast<unsigned long long>(car_paint_variants - car_set_var0),
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - car_set_t0).count(),
                static_cast<unsigned long long>(car_set_steps), budget_ms, static_cast<unsigned long long>(car_ready_used_ - car_set_used0), unused);
    std::printf("[b3live] LOAD-1 car set: %llu passes waited for the workers' halves (%.0f ms between them)\n",
                static_cast<unsigned long long>(car_set_wait_passes), car_set_wait_ms);
    if (car_tail_on()) {
        const CarTailStats& s = car_tail_st_;
        std::printf("[b3live] CARSET-TAIL hold (B3NATIVE_CARSET_TAIL_HOLD 1): %llu jobs on the workers (%llu started one model ahead); "
                    "taken: %llu paint atlases, %llu whole models; %llu failed or no slot (made here as before), %llu dropped; %llu "
                    "passes drew the loading screen while one ran; the jobs %.0f ms in all (longest %.0f), the longest from start to "
                    "taken %.0f ms\n", (unsigned long long)s.jobs, (unsigned long long)s.ahead, (unsigned long long)s.atlases,
                    (unsigned long long)s.models, (unsigned long long)s.failed, (unsigned long long)s.dropped,
                    (unsigned long long)s.wait_passes, s.job_ms, s.job_max_ms, s.wall_max_ms);
    }
    if (b3live::traffic_hint::on()) {   // view.h car_set_game
        std::string list;
        for (const std::string& n : csg_names) list += (list.empty() ? "" : " ") + n;
        std::printf("[b3live] CARSET-GAME (B3NATIVE_CARSET_GAME 1) %s: %zu traffic files opened by the game (%s), %zu unknown; %zu models "
                    "of theirs (every paint and LOD block), %zu not in the list or queue already, %zu dropped (user free under %.0f MB; "
                    "lowest seen %.1f MB); held %.0f ms for the game's load to end\n", path_tail(route, 2, '_').c_str(), csg_names.size(),
                    list.empty() ? "none" : list.c_str(), csg_unknown, csg_queued, csg_new, csg_dropped, csg_floor_mb(), csg_free_low_mb,
                    csg_holding ? csg_hold_ms : 0.0);
        if (csg_base_floor_mb() >= 0)
            std::printf("[b3live] LOWS-1 CARSET-GAME geometry floor (B3NATIVE_CARSET_GAME_BASE_FLOOR_MB %.0f): %zu geometry models loaded "
                        "under the %.0f MB floor, %zu dropped\n", csg_base_floor_mb(), csg_base_kept, csg_floor_mb(), csg_dropped);
    }
    {   // the device's resources with the car set in (B3NATIVE_ROUTE_HASH=1: the switches' runs compared)
        std::uint64_t dg = 0;
        std::size_t nt = 0, nb = 0;
        if (dev.resource_digest(dg, nt, nb))
            std::printf("[b3live] LOAD-1 resources after the car set (B3NATIVE_ROUTE_HASH): %zu textures, %zu buffers, digest %016llx; %zu car models\n",
                        nt, nb, static_cast<unsigned long long>(dg), car_models.size());
    }
    std::fflush(stdout);
    return true;
}

// view.h car_tail_jobs_
bool View::car_tail_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_CARSET_TAIL_HOLD"); return e && *e && *e != '0'; }();
    return on;
}

// car_model_load's choice for (file, paint variant, block), read before it runs: 1 a paint's atlas over a loaded base
// (no atlas half ready: decode_raster here), 2 the whole model (no whole half ready: load_car_model here)
int View::car_tail_kind(int file, int pv, int block) {
    bool base = false;
    if (car_paint_share)
        for (auto it = car_models.lower_bound({file, INT_MIN, INT_MIN}); it != car_models.end() && std::get<0>(it->first) == file; ++it)
            if (std::get<2>(it->first) == block && it->second && !it->second->scene.items.empty() && it->second->scene.textures.size() == 1) {
                base = true;
                break;
            }
    const auto r = car_ready_.find(fastroute::CarKey{file, pv, block});
    if (base) return r != car_ready_.end() && r->second.how == 1 ? 0 : 1;
    return r != car_ready_.end() && r->second.how == 2 && r->second.block == block ? 0 : 2;
}

// one model's CPU half on car_set_fast's workers: fast_car_file's way for that model, without fastroute2's heap bound
// (this thread would make it now; at most 2 at a time)
void View::car_tail_launch(int file, int pv, int block, int kind) {
    auto J = std::make_shared<CarTailJob>();
    J->key = {file, pv, block};
    J->kind = kind;
    J->cr.how = kind;
    J->t0 = std::chrono::steady_clock::now();
    std::shared_ptr<const std::vector<std::uint8_t>> fb;
    {   // the job's copy is transient (as fast_car_file_async's)
        loadarena::Scope copy(loadarena::kLoad);
        fb = std::make_shared<const std::vector<std::uint8_t>>(car_bytes(cars[std::size_t(file)]));
    }
    const b3gfx::Device* dv = car_set_fast->dev;
    car_tail_jobs_.push_back(J);
    ++car_tail_st_.jobs;
    car_set_fast->pool->submit([J, fb, dv, pv, block, kind](fastroute::Scratch&) {
        struct Done {
            CarTailJob& j;
            std::chrono::steady_clock::time_point t0;
            ~Done() {
                j.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                j.done.store(true, std::memory_order_release);
            }
        } done{*J, std::chrono::steady_clock::now()};
        loadarena::Scope arena(loadarena::kRoute);   // as car_set_step's own loads (the route arena)
        const std::vector<std::uint8_t>& fv = *fb;
        fastroute::CarReady& cr = J->cr;
        if (kind == 1) {   // car_model_load's `else if (base)` way: the paint's atlas (a GsMemory of its own, as there)
            std::uint32_t at = 0;
            std::memcpy(&at, fv.data() + 0x60, 4);
            b3asset::GsMemory gs;
            b3asset::DecodedRaster r;
            if (!at || !b3asset::decode_raster(b3asset::Bytes{fv.data(), fv.size()}, at, gs, r, pv) || r.levels.empty()) return;
            std::vector<b3gfx::TextureLevel> lv;
            for (const auto& l : r.levels) lv.push_back({l.w, l.h, l.rgba.data()});
            {
                b3gfx::CarAtlasScope car_atlas;   // (PAINT-TEX)
                cr.atlas.tex = dv->prepare_texture(lv);
            }
            if (!cr.atlas.tex) return;
            for (const auto& l : r.levels) cr.atlas.sizes.emplace_back(l.w, l.h);
            J->ok = true;
            return;
        }
        // the whole model (fast_car_file's way: decode_car_model, its textures prepared)
        std::string why;
        int blk = -1;
        if (!b3view::decode_car_model(fv, pv, block, cr.model, blk, &why) || blk != block || cr.model.vertices.empty()) return;
        cr.tex.resize(cr.model.textures.size());
        for (std::size_t i = 0; i < cr.model.textures.size(); ++i) {
            auto& t = cr.model.textures[i];
            if (t.levels.empty() || t.levels[0].rgba.empty()) continue;   // (made on the render thread, as fast_car_file's)
            std::vector<b3gfx::TextureLevel> lv;
            for (const auto& l : t.levels) lv.push_back({l.w, l.h, l.rgba.empty() ? nullptr : l.rgba.data()});
            b3gfx::CarAtlasScope car_atlas;   // (PAINT-TEX)
            b3gfx::Device::PreparedTex pt = dv->prepare_texture(lv);
            if (!pt) continue;
            for (auto& l : t.levels) {
                cr.tex[i].sizes.emplace_back(l.w, l.h);
                std::vector<std::uint8_t>().swap(l.rgba);
            }
            cr.tex[i].tex = std::move(pt);
        }
        cr.block = block;
        J->ok = true;
    });
}

// the queue's next model (car_queue[k + 1]) started while the head's job runs: its way guessed as car_model_load will
// see it once the head is made (a whole model of the same file and block will be its base); a wrong guess is dropped
void View::car_tail_ahead(std::size_t k, int head_file, int head_block, int head_kind) {
    if (car_tail_jobs_.size() >= 2 || k + 1 >= car_queue.size()) return;
    const auto [file, paint, lod] = car_queue[k + 1];
    if (car_set_files_wait.count(file)) return;   // (its file's LOAD-1 job may bring its half)
    const std::vector<std::uint8_t>& f = car_bytes(cars[std::size_t(file)]);
    if (f.size() < 0x64 || car_models_has(file, paint, lod)) return;
    const int pv = paint_variant(file, paint);
    const int block = b3view::car_lod_block(f, lod);
    for (const auto& j : car_tail_jobs_)
        if (j->key == std::make_tuple(file, pv, block)) return;
    int kind = car_tail_kind(file, pv, block);
    if (car_paint_share && head_kind == 2 && file == head_file && block == head_block) {
        const auto r = car_ready_.find(fastroute::CarKey{file, pv, block});
        kind = r != car_ready_.end() && r->second.how == 1 ? 0 : 1;
    }
    if (kind == 0) return;
    car_tail_launch(file, pv, block, kind);
    ++car_tail_st_.ahead;
}

bool View::car_tail_wait(std::size_t k) {
    // (RC-1's branch in car_model_load may make a base first: not with it; an HD pack / kept CPU models: fastroute's
    // halves off)
    if (!car_set_fast || !car_set_fast->pool || !car_set_fast->dev || car_async_ || !fast_ok()) return false;
    const auto [file, paint, lod] = car_queue[k];
    const std::vector<std::uint8_t>& f = car_bytes(cars[std::size_t(file)]);
    if (f.size() < 0x64 || car_models_has(file, paint, lod)) return false;
    const int pv = paint_variant(file, paint);
    const int block = b3view::car_lod_block(f, lod);
    const std::tuple<int, int, int> key{file, pv, block};
    std::tuple<int, int, int> next{-2, -2, -2};
    if (k + 1 < car_queue.size()) {
        const auto [nf, np, nl] = car_queue[k + 1];
        next = {nf, paint_variant(nf, np), b3view::car_lod_block(car_bytes(cars[std::size_t(nf)]), nl)};
    }
    // a finished job for neither the head nor the next model (the queue went another way): dropped
    for (auto it = car_tail_jobs_.begin(); it != car_tail_jobs_.end();)
        if ((*it)->done.load(std::memory_order_acquire) && (*it)->key != key && (*it)->key != next) {
            ++car_tail_st_.dropped;
            it = car_tail_jobs_.erase(it);
        } else {
            ++it;
        }
    const auto mine = std::find_if(car_tail_jobs_.begin(), car_tail_jobs_.end(), [&key](const auto& j) { return j->key == key; });
    if (mine != car_tail_jobs_.end()) {
        const std::shared_ptr<CarTailJob> held = *mine;
        CarTailJob& J = *held;
        if (!J.done.load(std::memory_order_acquire) && car_set_hold_wait_ms > 0) {   // RACE-HITCH H1's held pass: wait here
            const auto w0 = std::chrono::steady_clock::now();
            while (!J.done.load(std::memory_order_acquire) &&
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count() < car_set_hold_wait_ms)
                std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        if (!J.done.load(std::memory_order_acquire)) {   // still running: the loading screen drawn, again next pass
            car_tail_ahead(k, file, block, J.kind);
            ++car_tail_st_.wait_passes;
            return true;
        }
        car_tail_jobs_.erase(mine);
        car_tail_st_.job_ms += J.ms;
        car_tail_st_.job_max_ms = std::max(car_tail_st_.job_max_ms, J.ms);
        car_tail_st_.wall_max_ms = std::max(car_tail_st_.wall_max_ms,
                                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - J.t0).count());
        if (J.kind != car_tail_kind(file, pv, block)) {   // car_model_load goes another way now: the half dropped
            ++car_tail_st_.dropped;
        } else if (!J.ok) {
            ++car_tail_st_.failed;
            return false;
        } else {
            ++(J.kind == 1 ? car_tail_st_.atlases : car_tail_st_.models);
            car_ready_.erase(key);
            car_ready_.emplace(key, std::move(J.cr));
            car_tail_ahead(k, file, block, J.kind);   // (the next one's job while this pass makes this model)
            return false;
        }
    }
    const int kind = car_tail_kind(file, pv, block);
    if (kind == 0) return false;
    if (car_tail_jobs_.size() >= 2) {
        ++car_tail_st_.failed;
        return false;
    }
    car_tail_launch(file, pv, block, kind);
    car_tail_ahead(k, file, block, kind);
    ++car_tail_st_.wait_passes;
    return true;
}

void View::car_set_note(int file, int paint, int block) {
    if (!car_set_open || car_set_path.empty()) return;
    const std::string& p = cars[std::size_t(file)].path;
    if (p.size() < 4) return;
    std::string ext = p.substr(p.size() - 4);
    for (char& c : ext) c = char(std::toupper(static_cast<unsigned char>(c)));
    if (ext != ".BTV" || !car_set.insert({file, paint, block}).second) return;   // traffic only (the race cars change per event)
    std::error_code ec;
    fs::create_directories(fs::path(car_set_path).parent_path(), ec);
    if (std::FILE* fh = std::fopen(car_set_path.c_str(), "a")) {
        std::fprintf(fh, "%s %d %d\n", path_tail(p, 3, '/').c_str(), paint, block);
        std::fclose(fh);
    }
}

View::DrawPaint View::draw_paint(b3gfx::Device& dev, int file, const Vehicle& v) {
    DrawPaint d;
    // a local player's own paint. A custom colour is drawn over the reference paint's texture (the brightest: the most
    // shading levels; an HD pack's replacement of it too)
    const int who = v.kind != VehicleKind::kRaceCar ? -1 : v.player >= 0 ? v.player
                  : paint_frontend && v.id == paint_fe_car ? paint_fe_player : -1;   // each car its own player's
    d.own = who >= 0 && who < 2 && car_paint[who].on() ? &car_paint[who] : nullptr;
    d.pm = d.own ? paint_map(dev, file) : nullptr;
    d.paint = d.pm && d.own->custom ? d.pm->map.ref : v.paint;
    return d;
}

int View::preload_vehicles(b3gfx::Device& dev, const std::vector<Vehicle>& vehicles, const std::vector<ModelHead>& heads,
                           double budget_ms, const std::function<bool()>& go, std::string& stop) {
    const auto t0 = b3live::FastClock::now();
    const auto spent = [&] { return std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count(); };
    const std::size_t before = car_models.size();
    stop.clear();
    // with an HD pack, every vehicle file the race loaded (the race cars and the route's whole traffic set) has its
    // replacements converted first, all its paints
    hd_prefetched = 0;
    hd_prefetch_cut = false;
    static const bool prepare_off = [] { const char* e = std::getenv("B3_HD_PREPARE"); return e && e[0] == '0' && !e[1]; }();
    if (b3asset::hd_textures() && !prepare_off) {
        std::vector<int> files;
        for (const ModelHead& h : heads) {
            const int f = car_file(h);
            if (f >= 0 && std::find(files.begin(), files.end(), f) == files.end()) files.push_back(f);
        }
        std::vector<std::pair<std::string, b3asset::Bytes>> data;
        for (const int f : files) {
            auto& bytes = cars[std::size_t(f)].full();
            if (!bytes.empty()) data.emplace_back(cars[std::size_t(f)].path, b3asset::Bytes{bytes.data(), bytes.size()});
        }
        if (go()) {   // (Fable) within the wait and its budget
            const auto th = b3live::FastClock::now();
            hd_prefetch_mem[0] = b3port::process_memory();
            bool cut = false;
            b3asset::hd_prefetch_data(data, go, std::max(1.0, budget_ms - spent()), &cut);
            hd_prefetch_mem[1] = b3port::process_memory();
            hd_prefetched = int(data.size());
            hd_prefetch_cut = cut;
            hd_prefetch_ms = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - th).count();
        }
    }
    // the race cars first (the player's and the rivals': on screen from the first frame), then the rest (traffic)
    for (const bool race_cars : {true, false})
        for (const Vehicle& v : vehicles) {
            if ((v.kind == VehicleKind::kRaceCar) != race_cars) continue;
            if (v.model < 0 || std::size_t(v.model) >= heads.size()) continue;
            const int file = car_file(heads[std::size_t(v.model)]);
            if (file < 0) continue;
            const int paint = draw_paint(dev, file, v).paint;
            for (int lod = 0; lod <= 4; ++lod) {   // 3 and 4 too (the far blocks: a car first seen far off draws them)
                if (!go()) { stop = "the wait ended"; return int(car_models.size() - before); }
                if (spent() > budget_ms) { stop = "the time budget"; return int(car_models.size() - before); }
                car_model(dev, file, paint, lod);
            }
        }
    return int(car_models.size() - before);
}

CarPaint car_paint_env(int p, CarPaint base) {
    if (const char* e = std::getenv(p == 0 ? "B3_PAINT" : "B3_PAINT_P2")) {
        std::uint32_t rgb = 0;
        if (!std::strcmp(e, "game")) base.custom = false;
        else if (b3asset::parse_rgb(e, rgb)) { base.custom = true; base.rgb = rgb; }
    }
    if (const char* e = std::getenv("B3_PAINT_SECOND")) {
        std::uint32_t rgb = 0;
        if (b3asset::parse_rgb(e, rgb)) { base.second = true; base.rgb2 = rgb; }
    }
    if (const char* e = std::getenv("B3_DECALS")) {
        if (!std::strcmp(e, "0")) base.decals = false;
        else if (!std::strcmp(e, "1")) base.decals = true;
    }
    if (const char* e = std::getenv("B3_PAINT_FINISH")) {   // padpaint
        if (!std::strcmp(e, "gloss")) base.finish = 0;
        else if (!std::strcmp(e, "metallic")) base.finish = 1;
        else if (!std::strcmp(e, "pearl")) base.finish = 2;
        else if (!std::strcmp(e, "chrome")) base.finish = 3;
    }
    return base;
}

const View::PaintMap* View::paint_map(b3gfx::Device& dev, int file) {
    if (file < 0 || std::size_t(file) >= cars.size()) return nullptr;
    auto it = paint_maps.find(file);
    if (it == paint_maps.end()) {   // the first need: the map made (on a worker in the window)
        PaintMap& pm = paint_maps[file];
        pm.pending = true;
        auto make = [&pm, bytes = cars[std::size_t(file)].full()]() {
            std::string why;
            const auto t0 = b3live::FastClock::now();
            const bool ok = b3asset::car_paint_map(b3asset::Bytes{bytes.data(), bytes.size()}, pm.map, &why);
            pm.ms = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count();
            return std::pair<bool, std::string>(ok, why);
        };
        pm.job = std::async(async_paint ? std::launch::async : std::launch::deferred, std::move(make));
        it = paint_maps.find(file);
    }
    PaintMap& pm = it->second;
    if (pm.pending) {
        if (async_paint && pm.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return nullptr;   // the game's paint meanwhile
        const auto [ok, why] = pm.job.get();
        pm.pending = false;
        pm.ok = ok;
        if (!ok) std::fprintf(stderr, "car paint: %s: %s (drawn as the game's)\n", cars[std::size_t(file)].path.c_str(), why.c_str());
        else
            std::fprintf(stderr, "car paint: %s: %d paints, reference %d, %d decal islands, %d parts kept (%.0f ms%s)\n",
                         cars[std::size_t(file)].path.c_str(), pm.map.palettes, pm.map.ref, pm.map.decal_islands, pm.map.parts_kept, pm.ms,
                         async_paint ? ", on a worker" : "");
    }
    if (!pm.ok) return nullptr;
    if (pm.tex == b3gfx::kNone) pm.tex = b3view::upload_texture(dev, {pm.map.mask});
    return &pm;
}

namespace {
b3view::RowMat row(const Mat34& m) { b3view::RowMat o; std::memcpy(o.r, m.r, sizeof o.r); return o; }
}  // namespace

std::vector<b3asset::TrackAnimState> View::anim_states(const Frame& f, bool* captured) const {
    std::vector<b3asset::TrackAnimState> out;
    anim_states(f, out, captured);
    return out;
}

void View::anim_states(const Frame& f, std::vector<b3asset::TrackAnimState>& out, bool* captured) const {
    const auto& anims = hi.model.track_anims;
    out.resize(anims.size());   // every entry assigned below
    bool all = f.anim_valid && f.anim.size() == anims.size();
    for (std::size_t k = 0; k < anims.size(); ++k) {
        if (all && f.anim[k].material == anims[k].material) {
            const AnimMaterial& a = f.anim[k];
            out[k] = b3asset::TrackAnimState{a.cur, a.p12, a.p13, a.period, a.t};
        } else {
            all = false;
            out[k] = b3asset::track_anim_at(anims[k], f.anim_now);
        }
    }
    if (captured) *captured = all;
}

// each high-detail unit's items (hi_unit, then its instances hi_inst) with the world-space box of their vertices (the
// model's draw ranges: items k map to model.draws[k - item_base]) gpu10
void View::wb_reorder(b3view::Scene& sc, bool high) {
    const auto t0 = b3live::FastClock::now();
    b3asset::Model& m = sc.model;
    (high ? wb_.hi_part : wb_.lo_part).clear();
    const std::size_t nd = m.draws.size();
    const char* const which = high ? "high" : "LOD";
    if (sc.item_base != 0 || sc.items.size() != nd || m.indices.empty()) {
        std::printf("[b3live] WP-W world batch build (%s): not batched (items %zu, draws %zu, base %zu)\n", which, sc.items.size(), nd, sc.item_base);
        return;
    }
    static const std::uint32_t cap = [] {
        const char* e = std::getenv("B3NATIVE_WORLD_BATCH_MAX");
        const long v = e && *e ? std::atol(e) : 65535L;
        return std::uint32_t(v > 3 ? v : 65535L);
    }();
    // every range disjoint from the others or the same as another's (then shared: such items keep their range)
    std::vector<std::uint32_t> ord(nd);
    for (std::size_t k = 0; k < nd; ++k) ord[k] = std::uint32_t(k);
    std::sort(ord.begin(), ord.end(), [&](std::uint32_t a, std::uint32_t b) {
        return m.draws[a].first_index != m.draws[b].first_index ? m.draws[a].first_index < m.draws[b].first_index
                                                                 : m.draws[a].index_count < m.draws[b].index_count;
    });
    std::vector<char> shared(nd, 0);
    for (std::size_t i = 0; i < nd; ++i) {
        const auto& d = m.draws[ord[i]];
        if (std::uint64_t(d.first_index) + d.index_count > m.indices.size()) {
            std::printf("[b3live] WP-W world batch build (%s): not batched (draw %u's range beyond the indices)\n", which, ord[i]);
            return;
        }
        if (i == 0) continue;
        const auto& e = m.draws[ord[i - 1]];
        if (d.first_index == e.first_index && d.index_count == e.index_count) { shared[ord[i]] = shared[ord[i - 1]] = 1; continue; }
        if (d.index_count > 0 && std::uint64_t(e.first_index) + e.index_count > d.first_index) {
            std::printf("[b3live] WP-W world batch build (%s): not batched (draws %u and %u overlap)\n", which, ord[i - 1], ord[i]);
            return;
        }
    }
    // an item's world-space box (its placement applied to its range's corners, as make_unit_box)
    auto item_box = [&](std::size_t k, float b[6]) {
        const auto& d = m.draws[k];
        float lo3[3] = {1e30f, 1e30f, 1e30f}, hi3[3] = {-1e30f, -1e30f, -1e30f};
        bool got = false;
        for (std::uint32_t i = d.first_index; i < d.first_index + d.index_count; ++i) {
            const std::uint32_t vi = m.indices[i];
            if (vi >= m.vertices.size()) continue;
            const float* p = m.vertices[vi].pos;
            for (int a = 0; a < 3; ++a) { lo3[a] = std::min(lo3[a], p[a]); hi3[a] = std::max(hi3[a], p[a]); }
            got = true;
        }
        if (!got) return false;
        const float* M = sc.items[k].model;
        for (int a = 0; a < 3; ++a) { b[a] = 1e30f; b[a + 3] = -1e30f; }
        for (int c = 0; c < 8; ++c) {
            const float x = (c & 1) ? hi3[0] : lo3[0], y = (c & 2) ? hi3[1] : lo3[1], z = (c & 4) ? hi3[2] : lo3[2];
            const float w[3] = {M[0] * x + M[4] * y + M[8] * z + M[12], M[1] * x + M[5] * y + M[9] * z + M[13], M[2] * x + M[6] * y + M[10] * z + M[14]};
            for (int a = 0; a < 3; ++a) { b[a] = std::min(b[a], w[a]); b[a + 3] = std::max(b[a + 3], w[a]); }
        }
        return true;
    };
    // the units' static items (load_prepared's index rule: "unit N" without "instance")
    std::map<int, std::vector<int>> by_unit;
    for (std::size_t k = 0; k < nd; ++k) {
        const std::string& p = m.draws[k].part;
        int u = 0;
        if (std::sscanf(p.c_str(), "unit %d", &u) == 1 && p.find("instance") == std::string::npos) by_unit[u].push_back(int(k));
    }
    // B3NATIVE_WORLD_BATCH_DIAG=1 (a measurement): the eligible unit items' distinct draw states over the whole scene
    // (what a merge across units could reach), their textures, and the first field that splits items of one texture
    static const bool diag = [] { const char* e = std::getenv("B3NATIVE_WORLD_BATCH_DIAG"); return e && *e == '1'; }();
    if (diag) {
        auto first_diff = [](const b3gfx::DrawItem& a, const b3gfx::DrawItem& b) -> const char* {
            auto fd = [](const void* x, const void* y, std::size_t n) { return std::memcmp(x, y, n) != 0; };
            if (a.texture != b.texture) return "texture";
            if (a.blend != b.blend) return "blend";
            if (fd(a.tint, b.tint, sizeof a.tint)) return "tint";
            if (fd(a.model, b.model, sizeof a.model)) return "model";
            if (fd(&a.lighting, &b.lighting, 4)) return "lighting";
            if (fd(&a.alpha_ref, &b.alpha_ref, 4)) return "alpha_ref";
            if (a.shading != b.shading) return "shading";
            if (a.track_type != b.track_type) return "track_type";
            if (fd(a.track_param, b.track_param, sizeof a.track_param)) return "track_param";
            if (fd(a.instance, b.instance, sizeof a.instance)) return "instance";
            if (a.gs_test != b.gs_test) return "gs_test";
            if (a.textured != b.textured) return "textured";
            if (fd(&a.blend_fix, &b.blend_fix, 4)) return "blend_fix";
            if (a.cull != b.cull) return "cull";
            if (fd(&a.uv_scroll, &b.uv_scroll, 4)) return "uv_scroll";
            return "other";
        };
        std::vector<int> reps;
        std::map<std::string, int> why;
        std::set<b3gfx::TextureId> texs;
        std::size_t n_el = 0;
        if (high) wb_state_.assign(nd, -1);
        for (std::size_t k = 0; k < nd; ++k) {
            const auto& d = m.draws[k];
            const std::string& p = d.part;
            int u = 0;
            if (!(std::sscanf(p.c_str(), "unit %d", &u) == 1 && p.find("instance") == std::string::npos)) continue;
            const b3gfx::DrawItem& it = sc.items[k];
            if (!(d.transform < 0 && d.anim < 0 && it.blend != b3gfx::Blend::kAlpha && it.index_count > 0 && !shared[k])) continue;
            ++n_el;
            texs.insert(it.texture);
            int s = -1;
            const char* w = nullptr;
            for (std::size_t r = 0; r < reps.size() && s < 0; ++r) {
                const b3gfx::DrawItem& h = sc.items[std::size_t(reps[r])];
                b3gfx::DrawItem t = it;
                t.first_index = h.first_index;
                t.index_count = h.index_count;
                if (items_same(h, t)) s = int(r);
                else if (!w && h.texture == it.texture) w = first_diff(h, it);
            }
            if (s < 0) {
                s = int(reps.size());
                reps.push_back(int(k));
                ++why[w ? w : "new texture"];
            }
            if (high) wb_state_[k] = s;
        }
        std::string ws;
        for (const auto& [k, v] : why) ws += " " + k + " " + std::to_string(v) + ";";
        std::printf("[b3live] WP-W diag (%s): %zu eligible unit items, %zu distinct draw states, %zu textures; a new state's reason:%s\n",
                    which, n_el, reps.size(), texs.size(), ws.c_str());
        std::fflush(stdout);
    }
    std::vector<std::uint32_t> nfirst(nd, UINT32_MAX);
    std::vector<std::uint32_t> nidx;
    nidx.reserve(m.indices.size());
    // the sequence: every unit's static items of the opaque / alpha-tested phase (blended ones keep their place: their
    // order is the blend's), units in order (the whole track's list order), each unit's in its order
    static const int mode = world_batch_mode();
    std::vector<int> seq;
    for (const auto& [u, ks] : by_unit)
        for (const int k : ks) {
            const b3gfx::DrawItem& it = sc.items[std::size_t(k)];
            if (it.blend != b3gfx::Blend::kAlpha && !it.post_fog && !it.effect && !it.overlay && it.shading != b3gfx::Shading::kSky) seq.push_back(k);
        }
    const std::size_t n = seq.size();
    struct G { std::vector<int> mem; bool elig = false; std::uint32_t count = 0; };
    std::vector<G> gs;
    std::vector<std::array<float, 6>> bx(n);
    std::vector<char> hb(n, 0);
    std::vector<int> gpos(n, -1);
    for (std::size_t q = 0; q < n; ++q) hb[q] = item_box(std::size_t(seq[q]), bx[q].data());
    for (std::size_t q = 0; q < n; ++q) {
        const std::size_t k = std::size_t(seq[q]);
        const b3gfx::DrawItem& it = sc.items[k];
        const auto& d = m.draws[k];
        const bool elig = d.transform < 0 && d.anim < 0 && it.blend != b3gfx::Blend::kAlpha && !it.post_fog && !it.effect && !it.overlay &&
                          !it.car_ && it.index_count > 0 && it.index_count % 3 == 0 && it.index_count <= cap && !shared[k] && hb[q];
        ++wb_.n_items;
        // the latest group of an earlier item whose box touches this one's (no box: touches every box)
        int need = -1;
        for (std::size_t p = 0; p < q && mode != 2; ++p) {
            if (gpos[p] <= need) continue;
            bool touch = true;
            if (hb[p] && hb[q])
                for (int a = 0; a < 3 && touch; ++a) {
                    const float e = 0.05f + 1e-5f * (std::fabs(bx[q][std::size_t(a)]) + std::fabs(bx[q][std::size_t(a) + 3]));
                    touch = bx[p][std::size_t(a)] <= bx[q][std::size_t(a) + 3] + e && bx[q][std::size_t(a)] <= bx[p][std::size_t(a) + 3] + e;
                }
            if (touch) need = gpos[p];
        }
        int g = -1;
        if (elig)
            for (int j = int(gs.size()) - 1; j >= 0 && j >= need; --j) {
                G& c = gs[std::size_t(j)];
                if (!c.elig || std::uint64_t(c.count) + it.index_count > cap) continue;
                b3gfx::DrawItem t = it;
                const b3gfx::DrawItem& h = sc.items[std::size_t(c.mem[0])];
                t.first_index = h.first_index;
                t.index_count = h.index_count;
                if (items_same(h, t)) { g = j; break; }
            }
        if (g < 0) {
            g = int(gs.size());
            gs.emplace_back();
            gs.back().elig = elig;
        }
        gs[std::size_t(g)].mem.push_back(int(k));
        gs[std::size_t(g)].count += it.index_count;
        gpos[q] = g;
    }
    // the layout: the groups in their order (a one-item group too), each group's members one after another
    for (const G& c : gs) {
        for (const int k : c.mem) {
            const auto& d = m.draws[std::size_t(k)];
            if (nfirst[std::size_t(k)] != UINT32_MAX) continue;
            nfirst[std::size_t(k)] = std::uint32_t(nidx.size());
            nidx.insert(nidx.end(), m.indices.begin() + d.first_index, m.indices.begin() + d.first_index + d.index_count);
        }
        if (c.mem.size() > 1) {
            ++wb_.n_groups;
            wb_.n_batched += c.mem.size();
        } else {
            ++wb_.n_single;
        }
    }
    wb_.n_units += by_unit.size();
    // which items take part (the per-list sort's key is the item's new first index, within its scene)
    std::vector<char>& part = high ? wb_.hi_part : wb_.lo_part;
    part.assign(nd, 0);
    for (const int k : seq) part[std::size_t(k)] = 1;
    // every other range in its old order (identical ranges keep one copy)
    for (std::size_t i = 0; i < nd; ++i) {
        const std::uint32_t k = ord[i];
        if (nfirst[k] != UINT32_MAX) continue;
        const auto& d = m.draws[k];
        if (i > 0 && nfirst[ord[i - 1]] != UINT32_MAX && m.draws[ord[i - 1]].first_index == d.first_index && m.draws[ord[i - 1]].index_count == d.index_count) {
            nfirst[k] = nfirst[ord[i - 1]];
            continue;
        }
        nfirst[k] = std::uint32_t(nidx.size());
        nidx.insert(nidx.end(), m.indices.begin() + d.first_index, m.indices.begin() + d.first_index + d.index_count);
    }
    const std::size_t old_n = m.indices.size();
    wb_.bytes += old_n * 4;
    m.indices.swap(nidx);
    std::vector<std::uint32_t>().swap(nidx);
    for (std::size_t k = 0; k < nd; ++k) {
        m.draws[k].first_index = nfirst[k];
        sc.items[k].first_index = nfirst[k];
    }
    const double ms = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count();
    wb_.ms += ms;
    std::printf("[b3live] WP-W world batch build (%s, max %u): %zu units, %zu static items laid out in %zu groups; indices %zu -> %zu; %.1f ms\n",
                which, cap, by_unit.size(), n, gs.size(), old_n, m.indices.size(), ms);
    std::fflush(stdout);
}

void View::wb_fill() {
    wb_.ready = !wb_.hi_part.empty() || !wb_.lo_part.empty();
    std::printf("[b3live] WP-W world batch build: %llu static unit items in %llu units -> %llu draws at most (%llu groups of %llu items + %llu "
                "single), %.1f ms; index buffers rewritten %.2f MB at load (no new geometry)\n",
                (unsigned long long)wb_.n_items, (unsigned long long)wb_.n_units, (unsigned long long)(wb_.n_groups + wb_.n_single),
                (unsigned long long)wb_.n_groups, (unsigned long long)wb_.n_batched, (unsigned long long)wb_.n_single, wb_.ms,
                double(wb_.bytes) / 1048576.0);
    std::fflush(stdout);
}

// list_src_[s0, end) (the track units' part of a static list): the units' static items that take part (wb_ hi_part /
// lo_part) first
void View::wb_sort(std::size_t s0) {
    const b3gfx::DrawItem* const hb = hi.items.data();
    const b3gfx::DrawItem* const lb = lo.items.data();
    auto key = [&](const b3gfx::DrawItem* p) -> std::uint64_t {   // 0: not taking part
        if (p >= hb && p < hb + hi.items.size() && std::size_t(p - hb) < wb_.hi_part.size() && wb_.hi_part[std::size_t(p - hb)])
            return (std::uint64_t(1) << 32) | p->first_index;
        if (p >= lb && p < lb + lo.items.size() && std::size_t(p - lb) < wb_.lo_part.size() && wb_.lo_part[std::size_t(p - lb)])
            return (std::uint64_t(2) << 32) | p->first_index;
        return 0;
    };
    wb_keyed_.clear();
    wb_rest_.clear();
    for (std::size_t i = s0; i < list_src_.size(); ++i) {
        const std::uint64_t k = key(list_src_[i]);
        if (k) wb_keyed_.emplace_back(k, list_src_[i]);
        else wb_rest_.push_back(list_src_[i]);
    }
    std::sort(wb_keyed_.begin(), wb_keyed_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::size_t w = s0, runs = 0;
    for (std::size_t i = 0; i < wb_keyed_.size(); ++i) {
        runs += i == 0 || !hud_mergeable(*wb_keyed_[i - 1].second, *wb_keyed_[i].second);
        list_src_[w++] = wb_keyed_[i].second;
    }
    for (const b3gfx::DrawItem* p : wb_rest_) list_src_[w++] = p;
    ++wb_lists_;
    wb_members_ += wb_keyed_.size();
    wb_draws_ += runs;
}

static View::UnitBox make_unit_box(const b3view::Scene& sc, int u, const std::vector<int>& ks, std::size_t n_static) {
    const b3view::Scene& hi = sc;   // (the body as mac5 wrote it for the high units)
    {
        View::UnitBox b{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}, ks, {}};
        b.unit = u;
        b.n_static = n_static;
        b.ibox.assign(ks.size() * 6, 0.0f);
        for (std::size_t q = 0; q < ks.size(); ++q) { b.ibox[q * 6] = 1.0f; b.ibox[q * 6 + 3] = -1.0f; }   // no box yet
        bool any = false;
        for (std::size_t q = 0; q < ks.size(); ++q) {
            const int k = ks[q];
            const std::size_t d = std::size_t(k) - hi.item_base;
            if (std::size_t(k) < hi.item_base || d >= hi.model.draws.size()) { any = false; break; }   // no range: never cull
            const auto& r = hi.model.draws[d];
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi3[3] = {-1e30f, -1e30f, -1e30f};
            bool got = false;
            for (std::uint32_t i = r.first_index; i < r.first_index + r.index_count && i < hi.model.indices.size(); ++i) {
                const std::uint32_t vi = hi.model.indices[i];
                if (vi >= hi.model.vertices.size()) continue;
                const float* p = hi.model.vertices[vi].pos;
                for (int a = 0; a < 3; ++a) { lo[a] = std::min(lo[a], p[a]); hi3[a] = std::max(hi3[a], p[a]); }
                got = true;
            }
            if (!got) continue;
            const float* M = hi.items[std::size_t(k)].model;   // the item's placement (column-major; identity for the track)
            float ilo[3] = {1e30f, 1e30f, 1e30f}, ihi[3] = {-1e30f, -1e30f, -1e30f};
            for (int c = 0; c < 8; ++c) {
                const float x = (c & 1) ? hi3[0] : lo[0], y = (c & 2) ? hi3[1] : lo[1], z = (c & 4) ? hi3[2] : lo[2];
                const float w[3] = {M[0] * x + M[4] * y + M[8] * z + M[12], M[1] * x + M[5] * y + M[9] * z + M[13],
                                    M[2] * x + M[6] * y + M[10] * z + M[14]};
                for (int a = 0; a < 3; ++a) { b.lo[a] = std::min(b.lo[a], w[a]); b.hi[a] = std::max(b.hi[a], w[a]); }
                for (int a = 0; a < 3; ++a) { ilo[a] = std::min(ilo[a], w[a]); ihi[a] = std::max(ihi[a], w[a]); }
            }
            for (int a = 0; a < 3; ++a) { b.ibox[q * 6 + std::size_t(a)] = ilo[a]; b.ibox[q * 6 + 3 + std::size_t(a)] = ihi[a]; }
            any = true;
        }
        if (!any) {
            for (int a = 0; a < 3; ++a) { b.lo[a] = -1e30f; b.hi[a] = 1e30f; }
            for (std::size_t q = 0; q < ks.size(); ++q) { b.ibox[q * 6] = 1.0f; b.ibox[q * 6 + 3] = -1.0f; }   // never culled
        }
        return b;
    }
}

namespace { bool file_shadow(const std::vector<std::uint8_t>& b, Vehicle::Shadow& s); }   // below (fe2)

// reflect-tunnel: env_world_map's world box per lo item, from the lo model's vertices; called at the load before
// release_model_cpu frees them, and again by env_world_map when the item count changed
void View::env_boxes_fill() {
    if (env_lo_boxes.size() == lo.items.size()) return;
    env_lo_boxes.assign(lo.items.size(), {1, 1, 1, 0, 0, 0});
    for (std::size_t k = 0; k < lo.items.size(); ++k) {
        const std::size_t d = k - lo.item_base;
        if (k < lo.item_base || d >= lo.model.draws.size()) continue;
        const auto& r = lo.model.draws[d];
        float a[3] = {1e30f, 1e30f, 1e30f}, b[3] = {-1e30f, -1e30f, -1e30f};
        bool got = false;
        for (std::uint32_t i = r.first_index; i < r.first_index + r.index_count && i < lo.model.indices.size(); ++i) {
            const std::uint32_t vi = lo.model.indices[i];
            if (vi >= lo.model.vertices.size()) continue;
            const float* p = lo.model.vertices[vi].pos;
            for (int c = 0; c < 3; ++c) { a[c] = std::min(a[c], p[c]); b[c] = std::max(b[c], p[c]); }
            got = true;
        }
        if (!got) continue;
        const float* M = lo.items[k].model;
        std::array<float, 6> w = {1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f};
        for (int c = 0; c < 8; ++c) {
            const float x = (c & 1) ? b[0] : a[0], y = (c & 2) ? b[1] : a[1], z = (c & 4) ? b[2] : a[2];
            const float q[3] = {M[0] * x + M[4] * y + M[8] * z + M[12], M[1] * x + M[5] * y + M[9] * z + M[13], M[2] * x + M[6] * y + M[10] * z + M[14]};
            for (int i = 0; i < 3; ++i) { w[std::size_t(i)] = std::min(w[std::size_t(i)], q[i]); w[std::size_t(3 + i)] = std::max(w[std::size_t(3 + i)], q[i]); }
        }
        env_lo_boxes[k] = w;
    }
}


// reflect-tunnel: see view.h. kNone (the sky alone) when off, when CAR REFLECTIONS is Off, without the car or the
// capture's inputs, or when the game's switch D_00665F20 is clear.
std::uint32_t View::env_world_map(b3gfx::Device& dev, const Frame& f, const std::vector<ModelHead>& heads,
                                  const b3view::CarGlobals* globals) {
    if (!car_env_world || car_reflect == 0 || f.env_track == 0 || f.env_car == 0 || !sky.has_enviro) return b3gfx::kNone;
    const Vehicle* car = nullptr;
    for (const auto& v : f.vehicles) if (v.kind == VehicleKind::kRaceCar && v.id == f.env_car) car = &v;
    if (!car || car->model < 0 || std::size_t(car->model) >= heads.size()) return b3gfx::kNone;
    // REFLECTION UPDATE every second frame: per view (its car), every other call returns the map drawn the call before
    // (env_slot is not stepped, so the next map goes to the other slot and the kept one stays as it is)
    EnvKeep* keep = nullptr;
    if (env_every_second) {
        for (EnvKeep& k : env_keep) if (!keep && k.car == f.env_car && k.calls) keep = &k;   // this view's
        for (EnvKeep& k : env_keep) if (!keep && !k.calls) keep = &k;                         // else a free one
        if (!keep) keep = &env_keep[0];
        if (keep->car != f.env_car || !keep->calls) *keep = EnvKeep{f.env_car};
        if (keep->calls++ % 2 == 1 && keep->map != b3gfx::kNone) return keep->map;
    }
    // BuildCustomCameraData's lEnvMapCentre: the car's matrix applied to the middle of its box (+0xE80 / +0xE90)
    Vehicle::Shadow box;
    const int file = car_file(heads[std::size_t(car->model)]);
    if (file < 0 || !file_shadow(cars[std::size_t(file)].full(), box)) return b3gfx::kNone;
    b3gfx::EnvPass ep;
    float mid[3];
    for (int k = 0; k < 3; ++k) mid[k] = 0.5f * (box.sup[k] + box.inf[k]);
    for (int k = 0; k < 3; ++k) ep.centre[k] = mid[0] * car->main.r[0][k] + mid[1] * car->main.r[1][k] + mid[2] * car->main.r[2][k] + car->main.r[3][k];
    const float up[3] = {0, 1, 0};
    b3view::frame_params(sky, ep.centre, up, false, false, ep.fp);
    ep.fp.present_scale = 1.0f;
    ep.zfar = env_far;   // REFLECTION DISTANCE (100: the game's)
    ep.face = env_face;  // REFLECTION RESOLUTION (128: the game's)
    // (B3_ENV_FACE_CYCLE=<n> switches 128 / 256 every n maps, as toggling the row live does: render_env's targets are
    // made again at the new size each time)
    if (static const int cyc = [] { const char* e = std::getenv("B3_ENV_FACE_CYCLE"); return e ? std::atoi(e) : 0; }(); cyc > 0) {
        static unsigned calls = 0;
        ep.face = (calls++ / unsigned(cyc)) % 2 ? 256 : 128;
    }
    env_boxes_fill();
    const float kw = float(ep.face) / float(ep.face - 2);   // render_env's widened faces
    // the faces a world box (lo xyz, hi xyz; lo > hi: no box, every face) reaches within `reach` of the centre; 0: none
    const auto face_mask = [&](const std::array<float, 6>& w, float reach) -> std::uint8_t {
        if (!(w[0] <= w[3])) return 0x3F;
        float d2 = 0;   // the box's distance from the centre against the env cameras' far plane
        for (int i = 0; i < 3; ++i) {
            const float e = std::max({w[std::size_t(i)] - ep.centre[i], 0.0f, ep.centre[i] - w[std::size_t(3 + i)]});
            d2 += e * e;
        }
        if (d2 > reach * reach) return 0;
        std::uint8_t mask = 0;
        for (int fc = 0; fc < 6; ++fc) {
            float F[3], R[3], U[3];
            b3gfx::env_face(fc, F, R, U);
            int out[5] = {0, 0, 0, 0, 0};
            for (int c = 0; c < 8; ++c) {
                const float p[3] = {((c & 1) ? w[3] : w[0]) - ep.centre[0], ((c & 2) ? w[4] : w[1]) - ep.centre[1], ((c & 4) ? w[5] : w[2]) - ep.centre[2]};
                const float x = R[0] * p[0] + R[1] * p[1] + R[2] * p[2], y = U[0] * p[0] + U[1] * p[1] + U[2] * p[2];
                const float z = (F[0] * p[0] + F[1] * p[1] + F[2] * p[2]) * kw;
                out[0] += x < -z; out[1] += x > z; out[2] += y < -z; out[3] += y > z; out[4] += z <= 0.0f;
            }
            bool cull = false;
            for (int q = 0; q < 5; ++q) cull = cull || out[q] == 8;
            if (!cull) mask |= std::uint8_t(1U << fc);
        }
        return mask;
    };
    // src/native/native_render.cpp: B3NATIVE_ENVVIS=1 (the game in this process) leaves +0x58 bits 2..7 zero
    // (DoUnitFrustumTesting for camera 0 only), so no hint: every slot, face_mask's 100 m culls alone.
    static const bool envvis_nohint = [] {
        const char* a = std::getenv("B3NATIVE_ENVVIS");
        const char* b = std::getenv("B3PORT_ENVVIS_NOHINT");
        return (a && std::strcmp(a, "1") == 0) || (b && std::strcmp(b, "1") == 0);
    }();
    std::set<int> done;
    for (int j = 0; j < 17; ++j) {
        const int u = f.env_unit[j];
        // env cameras 1..3: bits 2..7 (further than the game's 100 m, every streamed slot, culled by distance)
        if (u < 0 || (env_far <= 100.0f && !envvis_nohint && ((f.vis[j] >> 2) & 0x3F) == 0) || !done.insert(u).second) continue;
        const auto it = lo_unit.find(u);
        if (it == lo_unit.end()) continue;
        for (int k : it->second) {
            if (k < 0 || std::size_t(k) >= lo.items.size()) continue;
            const std::uint8_t mask = face_mask(env_lo_boxes[std::size_t(k)], ep.zfar);
            if (!mask) continue;
            ep.items.push_back(lo.items[std::size_t(k)]);
            ep.faces.push_back(mask);
        }
    }
    std::size_t prop_seen = 0, prop_boxed = 0, prop_in = 0;   // (B3_ENV_TRACE)
    const std::size_t track_items = ep.items.size();
    if (env_props && f.props_off != 1) {   // REFLECTION DETAIL Track and props
        const float reach = std::min(ep.zfar, kEnvPropReach);
        const auto prop_box = [&](int k, const float* M) {   // the hi item's mesh box under the model matrix M
            std::array<float, 6> w = {1, 1, 1, 0, 0, 0};
            if (k < 0 || std::size_t(k) >= hi_local_boxes.size()) return w;
            auto& b = hi_local_boxes[std::size_t(k)];
            if (b[0] == 2.0f && b[3] == 0.0f) {   // its mesh's box in its own space, once
                b = {1, 1, 1, 0, 0, 0};
                const std::size_t d = std::size_t(k) - hi.item_base;
                if (std::size_t(k) >= hi.item_base && d < hi.model.draws.size()) {
                    const auto& r = hi.model.draws[d];
                    std::array<float, 6> m = {1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f};
                    for (std::uint32_t i = r.first_index; i < r.first_index + r.index_count && i < hi.model.indices.size(); ++i) {
                        const std::uint32_t vi = hi.model.indices[i];
                        if (vi >= hi.model.vertices.size()) continue;
                        const float* p = hi.model.vertices[vi].pos;
                        for (int c = 0; c < 3; ++c) { m[std::size_t(c)] = std::min(m[std::size_t(c)], p[c]); m[std::size_t(3 + c)] = std::max(m[std::size_t(3 + c)], p[c]); }
                    }
                    if (m[0] <= m[3]) b = m;
                }
            }
            if (!(b[0] <= b[3])) return w;
            w = {1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f};
            for (int c = 0; c < 8; ++c) {
                const float x = (c & 1) ? b[3] : b[0], y = (c & 2) ? b[4] : b[1], z = (c & 4) ? b[5] : b[2];
                const float q[3] = {M[0] * x + M[4] * y + M[8] * z + M[12], M[1] * x + M[5] * y + M[9] * z + M[13], M[2] * x + M[6] * y + M[10] * z + M[14]};
                for (int i = 0; i < 3; ++i) { w[std::size_t(i)] = std::min(w[std::size_t(i)], q[i]); w[std::size_t(3 + i)] = std::max(w[std::size_t(3 + i)], q[i]); }
            }
            return w;
        };
        if (hi_local_boxes.size() != hi.items.size()) hi_local_boxes.assign(hi.items.size(), {2, 2, 2, 0, 0, 0});   // 2 > 0: not yet
        const auto add = [&](const b3gfx::DrawItem& d, int k) {
            ++prop_seen;
            const auto w = prop_box(k, d.model);
            if (!(w[0] <= w[3])) return;   // (a prop without a box is left out: never every face)
            ++prop_boxed;
            if (const std::uint8_t mask = face_mask(w, reach)) { ep.items.push_back(d); ep.faces.push_back(mask); ++prop_in; }
        };
        for (int k : always) {   // the static props draw_list draws (not the hidden / dynamised ones)
            const auto ip = item_prop.find(k);
            if (ip == item_prop.end() || std::binary_search(f.hidden.begin(), f.hidden.end(), std::uint16_t(ip->second))) continue;
            if (std::size_t(k) < hi.items.size()) add(hi.items[std::size_t(k)], k);
        }
        for (const auto& p : f.props) {   // the dynamic list, at the placements' live matrices
            const auto it = prop_items.find(p.placement);
            if (it == prop_items.end()) continue;
            for (int k : it->second) {
                if (k < 0 || std::size_t(k) >= hi.items.size()) continue;
                b3gfx::DrawItem d = hi.items[std::size_t(k)];
                to_colmajor(p.m, d.model);
                add(d, k);
            }
        }
        // the streamed units' instances (lamp posts, signs, gantries, barriers: each unit's +0x3E list, hi_inst), as
        // draw_list draws them for the streamed slots
        std::set<int> inst_done;
        for (int j = 0; j < 17; ++j) {
            const int u = f.slot_unit[j];
            if (u < 0 || !inst_done.insert(u).second || skip_units.count(u)) continue;
            if (const auto it = hi_inst.find(u); it != hi_inst.end())
                for (int k : it->second)
                    if (k >= 0 && std::size_t(k) < hi.items.size()) add(hi.items[std::size_t(k)], k);
        }
    }
    std::size_t car_in = 0;   // (B3_ENV_TRACE)
    if (env_cars && globals) {   // the other vehicles near the centre, coarse, without their own reflections
        std::vector<Vehicle> near;
        for (const Vehicle& v : f.vehicles) {
            if (v.id == f.env_car) continue;   // (the car the map is round: its own body is not in its reflection)
            float d2 = 0;
            for (int k = 0; k < 3; ++k) d2 += (v.main.r[3][k] - ep.centre[k]) * (v.main.r[3][k] - ep.centre[k]);
            if (d2 < kEnvCarReach * kEnvCarReach) near.push_back(v);
        }
        if (!near.empty()) {
            b3view::CarGlobals g = *globals;
            g.env_world = b3gfx::kNone;
            std::vector<b3gfx::DrawItem> cars_out;
            const int lod_was = car_lod;
            car_lod = 1;
            vehicle_draws(dev, f.cam, near, f.vehicles, heads, false, ep.centre, g, cars_out, false,
                          night_on(f) || rain_on(f) ? tail_level() : -1.0f);
            car_lod = lod_was;
            for (b3gfx::DrawItem& d : cars_out) {
                if (d.shading != b3gfx::Shading::kCar) continue;
                b3gfx::CarParams& c = d.car_mut();
                c.env_mode = 0;   // no env pass on a car in a reflection (and nothing samples the map being drawn)
                c.env_world = b3gfx::kNone;
                c.env_texture = b3gfx::kNone;
                c.reflect = 0.0f;
                const float* M = d.model;   // a car part's box: 3 m round its origin (no mesh boxes for car parts)
                const std::array<float, 6> w = {M[12] - 3.0f, M[13] - 3.0f, M[14] - 3.0f, M[12] + 3.0f, M[13] + 3.0f, M[14] + 3.0f};
                if (const std::uint8_t mask = face_mask(w, ep.zfar)) { ep.items.push_back(d); ep.faces.push_back(mask); ++car_in; }
            }
        }
    }
    // at night (with the props in the map) the fixtures glow in it: the gain makes up for the car's night env scale and
    // the grade's world multiplier, which the car pixel takes after the map
    if (env_props && night_on(f)) {
        const float wl = 0.2126f * night.world[0] + 0.7152f * night.world[1] + 0.0722f * night.world[2];
        const float k = night.car[1] * wl;
        ep.night_glow = k > 1e-3f ? std::clamp(1.0f / k, 1.0f, 8.0f) : 1.0f;
    }
    if (std::getenv("B3_ENV_TRACE"))   // what the env map holds this frame
        std::fprintf(stderr, "env: tick %zu car %08x centre %.1f %.1f %.1f items %zu (track %zu; props %zu of %zu boxed, %zu seen; car draws %zu; far %.0f; night glow %.2f)\n",
                     f.tick, unsigned(f.env_car), ep.centre[0], ep.centre[1], ep.centre[2], ep.items.size(), track_items, prop_in, prop_boxed,
                     prop_seen, car_in, double(ep.zfar), double(ep.night_glow));
    if (ep.items.empty()) { if (keep) keep->map = b3gfx::kNone; return b3gfx::kNone; }   // nothing within reach: the sky alone
    const int slot = env_slot;
    env_slot ^= 1;
    const std::uint32_t map = dev.render_env(slot, ep);
    if (keep) keep->map = map;
    return map;
}

void View::build_track_boxes() {
    track_boxes.clear();
    lo_boxes.clear();
    hi_box_at.clear();
    std::map<int, std::vector<int>> by_unit;
    for (const auto& [u, ks] : hi_unit) if (!skip_units.count(u)) by_unit[u].insert(by_unit[u].end(), ks.begin(), ks.end());
    for (const auto& [u, ks] : hi_inst) if (!skip_units.count(u)) by_unit[u].insert(by_unit[u].end(), ks.begin(), ks.end());
    for (auto& [u, ks] : by_unit) {
        const auto hu = hi_unit.find(u);   // gpu9: hi_unit's items first (by_unit took them before hi_inst's)
        hi_box_at[u] = track_boxes.size();
        track_boxes.push_back(make_unit_box(hi, u, ks, hu != hi_unit.end() ? hu->second.size() : 0));
    }
    for (const auto& [u, ks] : lo_unit)   // the LOD units (the resident path's cull)
        if (!skip_units.count(u)) lo_boxes.emplace(u, make_unit_box(lo, u, ks, ks.size()));
    g20_build();   // the props' boxes (B3_PROP_FRUSTUM)
}

// view.h track_boxes_step; load_prepared's phase 5: build_track_boxes above in slices of `budget_ms` (one unit at
// least): the high units' boxes, then the LOD units', then g20_build on a pass of its own.
bool View::track_boxes_step(LpJob& J, double budget_ms) {
    const auto t0 = std::chrono::steady_clock::now();
    const auto over = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() >= budget_ms; };
    if (J.bx_stage == 0) {
        track_boxes.clear();
        lo_boxes.clear();
        hi_box_at.clear();
        std::map<int, std::vector<int>> by_unit;
        for (const auto& [u, ks] : hi_unit) if (!skip_units.count(u)) by_unit[u].insert(by_unit[u].end(), ks.begin(), ks.end());
        for (const auto& [u, ks] : hi_inst) if (!skip_units.count(u)) by_unit[u].insert(by_unit[u].end(), ks.begin(), ks.end());
        J.bx_hi.assign(std::make_move_iterator(by_unit.begin()), std::make_move_iterator(by_unit.end()));
        J.bx_at = 0;
        J.bx_lo = lo_unit.cbegin();
        J.bx_stage = 1;
    }
    if (J.bx_stage == 1) {
        for (std::size_t k = 0; J.bx_at < J.bx_hi.size(); ++J.bx_at, ++k) {
            if (k > 0 && over()) return false;
            const auto& [u, ks] = J.bx_hi[J.bx_at];
            const auto hu = hi_unit.find(u);   // gpu9: hi_unit's items first (by_unit took them before hi_inst's)
            hi_box_at[u] = track_boxes.size();
            track_boxes.push_back(make_unit_box(hi, u, ks, hu != hi_unit.end() ? hu->second.size() : 0));
        }
        std::vector<std::pair<int, std::vector<int>>>().swap(J.bx_hi);
        J.bx_stage = 2;
        if (over()) return false;
    }
    if (J.bx_stage == 2) {
        for (std::size_t k = 0; J.bx_lo != lo_unit.cend(); ++J.bx_lo, ++k) {   // the LOD units (the resident path's cull)
            if (k > 0 && over()) return false;
            const auto& [u, ks] = *J.bx_lo;
            if (!skip_units.count(u)) lo_boxes.emplace(u, make_unit_box(lo, u, ks, ks.size()));
        }
        J.bx_stage = 3;
        return false;   // (g20_build on the next pass)
    }
    g20_build();   // the props' boxes (B3_PROP_FRUSTUM)
    J.bx_stage = 4;
    return true;
}

// B3NATIVE_STATIC_SPLIT=1 -- the static part's cost by phase (it runs on the tick-prep worker, outside the render
// thread's samplers)
namespace {
struct StaticSplit {
    std::atomic<std::uint64_t> parts{0}, ns[4] = {}, items{0}, hits{0};
    static bool on() {
        static const bool v = [] { const char* e = std::getenv("B3NATIVE_STATIC_SPLIT"); return e && *e == '1'; }();
        return v;
    }
};
StaticSplit g_static_split;
}  // namespace

// r9B (view.h static_prep): draw_list's static part (sky, track units, backdrops, the always-drawn items, water) into
// `out` from out0, merged on its own as static_emit merges it; on the tick-prep worker or the render thread.
bool View::perf_lod_far(int u, const float eye[3], float crash_far) const {
    const auto hb = hi_box_at.find(u);
    if (hb == hi_box_at.end() || hb->second >= track_boxes.size() || lo_unit.find(u) == lo_unit.end()) return false;
    const UnitBox& b = track_boxes[hb->second];
    float d2 = 0.0f, np[3], cc[3];
    for (int a = 0; a < 3; ++a) {
        np[a] = std::clamp(eye[a], b.lo[a], b.hi[a]);
        cc[a] = 0.5f * (b.lo[a] + b.hi[a]);
        d2 += (eye[a] - np[a]) * (eye[a] - np[a]);
    }
    // view.h perf_cone_cos: a unit whose nearest point or centre lies ahead uses lod_far_ahead (0: never LOD)
    bool ahead = perf_fwd().ok && (perf_ahead(np, eye) || perf_ahead(cc, eye));
    const PerfFwd& pw = perf_fwd();
    // view.h perf_cone_screen: a box touching the frustum is ahead; perf_hold_vb: ahead lately is ahead
    if (!ahead && perf_cone_screen > 0.0f && perf_cone_cos <= 1.0f && pw.ok) ahead = perf_box_on_screen(b.lo, b.hi);
    if (perf_hold_vb > 0 && pw.ok && pw.now_ok) {
        if (ahead) {
            perf_unit_ahead_vb_[u] = pw.now;
        } else if (const auto hv = perf_unit_ahead_vb_.find(u); hv != perf_unit_ahead_vb_.end() && pw.now - hv->second < std::uint32_t(perf_hold_vb)) {
            ahead = true;
        }
    }
    const bool seen = perf_fwd().ok && (perf_ahead(np, eye, kPerfSeenCos) || perf_ahead(cc, eye, kPerfSeenCos));
    // view.h perf_core_cos: directly ahead lod_far_core (0: never LOD; < 0: as ahead)
    const bool core = ahead && lod_far_core >= 0.0f && perf_core_cos <= 1.0f && (perf_ahead(np, eye, perf_core_cos) || perf_ahead(cc, eye, perf_core_cos));
    const float lim_ahead = ahead ? lod_far_ahead : lod_far;
    float lim = core ? lod_far_core : lim_ahead;
    // view.h crash_side_far; crash_far 0 unless the view car is crashed: the sides' distance shortened
    if (crash_far > 0.0f && !ahead && perf_fwd().ok && (lim <= 0.0f || crash_far < lim)) {
        if (d2 > crash_far * crash_far && !(lim > 0.0f && d2 > lim * lim)) ++perf_crash_units_;
        lim = crash_far;
    }
    const bool lod = lim > 0.0f && d2 > lim * lim;
    if (core && !lod && lim_ahead > 0.0f && d2 > lim_ahead * lim_ahead) ++perf_core_units_;
    bool& was = perf_unit_lod_[u];
    if (was && !lod && seen) ++perf_pop_track_;
    was = lod;
    if (perf_pop_edge && pw.ok && pw.now_ok) {   // view.h perf_pop_edge: on-screen high <-> LOD changes
        perf_edge_note(perf_unit_edge_[u], !lod, perf_box_on_screen(b.lo, b.hi), pw.now, 0);
    }
    return lod;
}

// view.h lod_swapshot: the Vita's shots asked for at run time (b3gfx_gxm.cpp; weak: absent elsewhere)
extern "C" __attribute__((weak)) void b3vita_shot_request(unsigned frames);
extern "C" __attribute__((weak)) std::uint64_t b3vita_vblank();

// the shots for one event (a gap's start, a swap), while the budget lasts
void View::lod_shot(const char* what, int u, const Frame& f, float d) const {
    if (lod_swapshot <= 0 || lod_shot_events_ >= lod_swapshot_events || !b3vita_shot_request) return;
    ++lod_shot_events_;
    b3vita_shot_request(unsigned(lod_swapshot));
    std::printf("[b3live] LOD-SWAPSHOT %d of %d: %d frames from VBlank %llu (%s, unit %d, %.0f m; tick VBlank %u)\n", lod_shot_events_,
                lod_swapshot_events, lod_swapshot, b3vita_vblank ? (unsigned long long)b3vita_vblank() : 0ull, what, u, double(d),
                unsigned(f.fx.tick_vblank));
    std::fflush(stdout);
}

// view.h lod_hold: where unit u stands in the game's slots this frame: 0 a main block (any slot, culled or not), 1 no
// main block but its LOD block in an env slot (+0xC4: func_00301D50 found the cell, the high block not resident)
int View::lod_state(int u, const Frame& f) const {
    for (int j = 0; j < 17; ++j)
        if (f.slot_unit[j] == u) return 0;
    for (int j = 0; j < 17; ++j)
        if (f.env_unit[j] == u) return 1;
    return 2;
}

// the box's nearest point's distance from the eye and whether its nearest point or centre lies within the counters' 25
// deg
float View::lod_unit_dist(int u, const float eye[3], bool* seen) const {
    if (seen) *seen = false;
    const auto hb = hi_box_at.find(u);
    if (hb == hi_box_at.end() || hb->second >= track_boxes.size()) return -1.0f;
    const UnitBox& b = track_boxes[hb->second];
    float d2 = 0.0f, np[3], cc[3];
    for (int a = 0; a < 3; ++a) {
        np[a] = std::clamp(eye[a], b.lo[a], b.hi[a]);
        cc[a] = 0.5f * (b.lo[a] + b.hi[a]);
        d2 += (eye[a] - np[a]) * (eye[a] - np[a]);
    }
    if (seen && perf_fwd().ok) *seen = perf_ahead(np, eye, kPerfSeenCos) || perf_ahead(cc, eye, kPerfSeenCos);
    return std::sqrt(d2);
}

void View::lod_list_begin(const Frame& f) const {
    if (f.tick == lod_list_tick_) return;   // (the same tick's list made again: the same answers)
    lod_list_prev_tick_ = lod_list_tick_;
    lod_list_tick_ = f.tick;
    ++lod_lists_;
}

// a unit the game draws this list (a main block that passed its cull), with the game's kind
void View::lod_note(int u, bool high, const Frame& f, const float eye[3]) const {
    LodSeen& r = lod_seen_[u];
    if (r.cur_tick == f.tick) return;   // (noted for this tick already)
    r.prev_tick = r.cur_tick;
    r.prev_kind = r.cur_kind;
    r.cur_tick = f.tick;
    r.cur_kind = high ? 2 : 1;
    if (!(r.prev_kind == 1 && high) || r.prev_tick == kNoTick) return;
    // a swap LOD -> high: continuous when the unit was drawn in the last list, else a gap in the game's slots
    const bool gap = r.prev_tick != lod_list_prev_tick_ && lod_list_prev_tick_ != kNoTick && r.prev_tick < lod_list_prev_tick_;
    const bool held = gap && r.held_tick != kNoTick && r.held_tick > r.prev_tick;
    bool seen = false;
    const float d = lod_unit_dist(u, eye, &seen);
    ++lod_swaps_;
    lod_swaps_seen_ += seen;
    if (gap) {
        ++lod_swaps_gap_;
        lod_gap_ticks_ += f.tick - r.prev_tick;
        lod_gap_held_ += held;
    }
    if (seen && d >= 0.0f && d < 400.0f && (gap || lod_shot_events_ < lod_swapshot_events / 2)) lod_shot(gap ? "a swap after a gap" : "a swap", u, f, d);
    if (lod_swaplog && (lod_logged_ < 60 || (gap && lod_logged_ < 240))) {
        ++lod_logged_;
        std::printf("[b3live] LOD-SWAP unit %d at VBlank %u (tick %zu): LOD -> high, %.0f m, %s; the game's slots: %s%s\n", u,
                    unsigned(f.fx.tick_vblank), f.tick, double(d), seen ? "ahead (25 deg)" : "aside", gap ? "absent for " : "continuous",
                    gap ? (std::to_string(f.tick - r.prev_tick) + " ticks" + (held ? ", held at LOD (B3_LOD_HOLD)" : ", nothing drawn")).c_str() : "");
        std::fflush(stdout);
    }
}

// the units drawn lately (within lod_hold_ticks) that have no main block this list: with B3_LOD_HOLD 1 those whose LOD
// block the game still holds in an env slot, with 2 any; drawn from their LOD units (not in `done`, with one)
void View::lod_holds(const Frame& f, const std::set<int>& done, std::vector<int>& out) const {
    for (auto& [u, r] : lod_seen_) {
        if (r.cur_tick == kNoTick || r.cur_tick >= f.tick || f.tick - r.cur_tick > std::size_t(lod_hold_ticks)) continue;
        if (done.count(u) || skip_units.count(u) || lo_unit.find(u) == lo_unit.end()) continue;
        const int st = lod_state(u, f);
        if (st == 0 || (st == 2 && lod_hold < 2)) continue;   // (a main block the game culled: never held)
        if (r.held_tick != f.tick) {
            ++lod_held_;
            (st == 1 ? lod_held_env_ : lod_held_absent_) += 1;
        }
        r.held_tick = f.tick;
        out.push_back(u);
    }
}

// this list's units with no main block that were drawn within 8 ticks (the game's own gaps), and the totals
void View::lod_list_end(const Frame& f) const {
    if (lod_counted_tick_ == f.tick) return;
    lod_counted_tick_ = f.tick;
    for (const auto& [u, r] : lod_seen_) {
        if (r.cur_tick == kNoTick || r.cur_tick >= f.tick || f.tick - r.cur_tick > 8) continue;
        const int st = lod_state(u, f);
        if (st == 1) ++lod_env_only_;
        else if (st == 2) ++lod_absent_;
        if (st != 0 && r.cur_tick == lod_list_prev_tick_ && lod_swapshot > 0) {   // drawn the last list, no main block now
            bool seen = false;
            const float d = lod_unit_dist(u, f.cam.m.r[3], &seen);
            if (seen) lod_shot(st == 1 ? "a gap's start (LOD block in an env slot)" : "a gap's start (no block)", u, f, d);
        }
    }
    if (!lod_swaplog || lod_lists_ % 600 != 0) return;
    std::printf("[b3live] LOD-SWAPLOG (B3_LOD_SWAPLOG 1; B3_LOD_HOLD %d, %d ticks): %llu static lists; LOD -> high swaps %llu (%llu within 25 deg); "
                "with a gap in the game's slots %llu (%.1f ticks on average; %llu held at LOD); units drawn within 8 ticks with no main block: "
                "%llu list-units with their LOD block in an env slot, %llu with neither; held at LOD %llu list-units (%llu env slot, %llu neither)\n",
                lod_hold, lod_hold_ticks, (unsigned long long)lod_lists_, (unsigned long long)lod_swaps_, (unsigned long long)lod_swaps_seen_,
                (unsigned long long)lod_swaps_gap_, lod_swaps_gap_ ? double(lod_gap_ticks_) / double(lod_swaps_gap_) : 0.0,
                (unsigned long long)lod_gap_held_, (unsigned long long)lod_env_only_, (unsigned long long)lod_absent_, (unsigned long long)lod_held_,
                (unsigned long long)lod_held_env_, (unsigned long long)lod_held_absent_);
    std::fflush(stdout);
}

// view.h perf_unit_seen: the game's own track pops for comparison: a unit the game held at LOD last list and holds high
// now, while within the counters' 25 deg (its box's nearest point or centre)
void View::perf_unit_seen(int u, bool game_high, const float eye[3]) const {
    std::uint8_t& was = perf_unit_game_[u];
    const std::uint8_t now = game_high ? 2 : 1;
    if (was == 1 && now == 2 && perf_fwd().ok) {
        const auto hb = hi_box_at.find(u);
        if (hb != hi_box_at.end() && hb->second < track_boxes.size()) {
            const UnitBox& b = track_boxes[hb->second];
            float np[3], cc[3];
            for (int a = 0; a < 3; ++a) {
                np[a] = std::clamp(eye[a], b.lo[a], b.hi[a]);
                cc[a] = 0.5f * (b.lo[a] + b.hi[a]);
            }
            if (perf_ahead(np, eye, kPerfSeenCos) || perf_ahead(cc, eye, kPerfSeenCos)) ++perf_pop_track_game_;
        }
    }
    was = now;
}

namespace {
std::atomic<std::uint64_t> g_perf_pop_prop{0};   // props cut by their size shown again within 25 deg
std::atomic<std::uint64_t> g_small_at_side_cut{0};   // side alpha-tested props cut by B3_TRACK_SMALL60_AT_SIDE only
}  // namespace
void View::small_side_count(bool side, float px, float lim_before) {
    if (side && px >= lim_before) g_small_at_side_cut.fetch_add(1, std::memory_order_relaxed);
}

// view.h perf_prop_seen: a prop (a hi item) that the size cut left out last time and that is drawn now while within the
// counters' 25 deg is a pop (each item is tested by one part / chunk at a time: its byte is its own)
void View::perf_prop_seen(const b3gfx::DrawItem& it, bool cut, const float c[3], const float eye[3]) const {
    if (hi.items.empty() || &it < hi.items.data()) return;
    const std::size_t k = std::size_t(&it - hi.items.data());
    if (k >= perf_prop_cut_.size()) return;
    std::uint8_t& s = perf_prop_cut_[k];
    if (cut) {
        s = 1;
        return;
    }
    if (s && perf_ahead(c, eye, kPerfSeenCos)) g_perf_pop_prop.fetch_add(1, std::memory_order_relaxed);
    s = 0;
}

// view.h perf_pop_edge: the counters [units, props, traffic, carlod][up, down, flips]
std::atomic<std::uint64_t>* View::perf_edge_counts() {
    static std::atomic<std::uint64_t> c[12];
    return c;
}

// a prop's size-cut state (it passed the frustum test: on screen) against its last decision (one chunk an item)
void View::perf_prop_edge(const b3gfx::DrawItem& it, bool cut) const {
    const PerfFwd& w = perf_fwd();
    if (!w.now_ok || hi.items.empty() || &it < hi.items.data()) return;
    const std::size_t k = std::size_t(&it - hi.items.data());
    if (k >= perf_prop_edge_.size()) return;
    std::uint32_t& e = perf_prop_edge_[k];
    const std::uint32_t now = w.now, last = e & 0x7FFFu, shown = (e >> 15) & 1u, down = e >> 16;
    const bool full = !cut;
    if (e != 0 && ((now - last) & 0x7FFFu) <= 8u && bool(shown) != full) {
        std::atomic<std::uint64_t>* c = perf_edge_counts() + 3;
        if (full) {
            c[0].fetch_add(1, std::memory_order_relaxed);
            if (down != 0 && std::uint16_t(std::uint16_t(now) - std::uint16_t(down)) <= 120u) c[2].fetch_add(1, std::memory_order_relaxed);
        } else {
            c[1].fetch_add(1, std::memory_order_relaxed);
        }
    }
    std::uint32_t nd = down;
    if (e != 0 && shown && !full) nd = (now | 1u) & 0xFFFFu;
    e = (nd << 16) | (full ? 0x8000u : 0u) | (now & 0x7FFFu);
    if (e == 0) e = 0x10000u;   // (never 0 once decided: down 1 is a VBlank long past)
}

void View::perf_edge_line() const {
    const std::atomic<std::uint64_t>* c = perf_edge_counts();
    auto n = [&](int k) { return (unsigned long long)c[k].load(std::memory_order_relaxed); };
    std::printf("[b3live] PERF-POP edge (since the start; on screen; up = reduced -> full / down / flips = up within 2 s of a down): "
                "units %llu/%llu/%llu props %llu/%llu/%llu traffic %llu/%llu/%llu carlod %llu/%llu/%llu; coronas dropped on screen %.2f a frame "
                "(%llu frames); VBlanks %u-%u (CONE_SCREEN %.1f, HOLD %d VB)\n",
                n(0), n(1), n(2), n(3), n(4), n(5), n(6), n(7), n(8), n(9), n(10), n(11),
                perf_edge_cor_frames_ ? double(perf_edge_cor_drop_) / double(perf_edge_cor_frames_) : 0.0, (unsigned long long)perf_edge_cor_frames_,
                unsigned(perf_edge_vb0_), unsigned(perf_edge_vb1_), double(perf_cone_screen), perf_hold_vb);
}

void View::perf_fwd_line() const {
    if (perf_pop_edge) perf_edge_line();   // view.h perf_pop_edge
    std::printf("[b3live] PERF-FWD pops (since the start; within 25 deg ahead): props %llu (a prop cut by its size shown again); the "
                "game's own: track %llu (a unit it held at LOD now high), traffic %llu (from beyond its radius, at %.0f m on average); "
                "coronas kept by the cone %.1f a frame (B3_PERF_CORONAS_AHEAD %d)\n",
                (unsigned long long)g_perf_pop_prop.load(std::memory_order_relaxed), (unsigned long long)perf_pop_track_game_,
                (unsigned long long)perf_pop_traffic_game_, perf_pop_traffic_game_ ? perf_pop_traffic_game_m_ / double(perf_pop_traffic_game_) : 0.0,
                perf_corona_frames_ ? double(perf_corona_cone_) / double(perf_corona_frames_) : 0.0, int(perf_coronas_ahead));
    if (perf_traffic_oncoming || perf_coronas_traffic || corona_nofade)   // view.h perf_traffic_oncoming
        std::printf("[b3live] CAR-FAR (B3_PERF_TRAFFIC_ONCOMING %d, B3_PERF_CORONAS_TRAFFIC %d, B3_CORONA_NOFADE %d): oncoming vehicles kept past "
                    "the side cut %llu (vehicle-lists, at %.0f m on average); traffic / wreck lights kept outside the cone %.1f a frame\n",
                    int(perf_traffic_oncoming), int(perf_coronas_traffic), int(corona_nofade), (unsigned long long)perf_oncoming_kept_,
                    perf_oncoming_kept_ ? perf_oncoming_m_ / double(perf_oncoming_kept_) : 0.0,
                    perf_corona_frames_ ? double(perf_corona_traffic_) / double(perf_corona_frames_) : 0.0);
    if (perf_next_traffic_on())
        std::printf("[b3live] PERF-NEXT traffic (since the start): ONCOMING_FAR %.0f m: %llu oncoming side bodies not drawn (lights kept); "
                    "SIDE_FAR %.0f m: %llu side traffic not drawn; PAYLOAD_FAR %.0f m: %llu vehicles' payloads not drawn (%llu objects); "
                    "CARLOD_TRAFFIC x %.2f: %llu side traffic at a lower LOD; CARLOD_TRAFFIC_AHEAD x %.2f: %llu traffic ahead at a lower LOD\n",
                    double(perf_oncoming_far), (unsigned long long)perf_oncoming_capped_, double(perf_side_far), (unsigned long long)perf_side_far_cut_,
                    double(perf_payload_far), (unsigned long long)perf_payload_cut_, (unsigned long long)perf_payload_objs_cut_,
                    double(perf_car_lod_traffic), (unsigned long long)perf_carlod_traffic_low_, double(perf_car_lod_traffic_ahead),
                    (unsigned long long)perf_carlod_traffic_ahead_low_);
    if (crash_side_far > 0.0f)
        std::printf("[b3live] PERF-NEXT crash (since the start): B3NATIVE_CRASH_SIDE_FAR %.0f m (cone %s): %llu frames with the view car "
                    "crashed; %llu side traffic not drawn, %llu side track units drawn from LOD by it alone\n",
                    double(crash_side_far), perf_cone_cos <= 1.0f ? "on" : "OFF: inactive", (unsigned long long)perf_crash_frames_,
                    (unsigned long long)perf_crash_veh_cut_, (unsigned long long)perf_crash_units_);
    if (lod60_small_at_side > 0.0f)
        std::printf("[b3live] PERF-NEXT props (since the start): B3_TRACK_SMALL60_AT_SIDE %.1f px: %llu side alpha-tested props cut by it alone\n",
                    double(lod60_small_at_side), (unsigned long long)g_small_at_side_cut.load(std::memory_order_relaxed));
}

void View::static_part(const Frame& f, bool game_cull, const float eye[3], unsigned epoch, std::vector<b3gfx::DrawItem>& out, std::size_t out0,
                       bool emit, std::atomic<int>* emit_claim) {
    // B3NATIVE_STATIC_CHUNK=1, default 0: the tick-prep job's part (static_out_) in chunks the render thread can share
    // at its wait; B3_PREP_CHECK's rebuild and the render thread's own part stay plain
    if (static_chunk > 0 && sc_ && &out == &static_out_ && out0 == 0 && !(whole_track && !game_cull)) {
        static_part_chunked(f, game_cull, eye, epoch, out, out0, emit, emit_claim);
        return;
    }
    const bool ss_on = StaticSplit::on();   // B3NATIVE_STATIC_SPLIT
    std::uint64_t ss_t[5] = {ss_on ? b3perf::now_ns() : 0, 0, 0, 0, 0};
    {
        // a free camera gets the cloud layer faded at its open top; B3SKY_SKIP (diagnostics) leaves out sky items by
        // bit (0, 1: the dome, 2: the clouds)
        static const char* const skip = std::getenv("B3SKY_SKIP");   // dlworld: read once
        static const unsigned m = skip ? unsigned(std::strtoul(skip, nullptr, 0)) : 0U;
        list_src_.clear();   // dlworld fix 3: the static part's sources
        for (std::size_t k = 0; k < sky.items.size(); ++k)
            if (!(m >> k & 1U)) list_src_.push_back(&(free_view && int(k) == sky.cloud_item ? sky.cloud_free : sky.items[k]));
    }
    // the frame's own matrix (cull_view_proj): 0 every corner beyond one plane (no pixel), 2 every corner inside the
    // guard band's planes, else 1.
    const float* V = sp_V_;   // cull_view_proj / cull_guard as taken when the part was started (sp_take)
    auto clip_one = [g = sp_guard_](const float* V, const float lo[3], const float hi3[3]) {
        int out[5] = {0, 0, 0, 0, 0}, in = 0;
        for (int c = 0; c < 8; ++c) {
            const float x = (c & 1) ? hi3[0] : lo[0], y = (c & 2) ? hi3[1] : lo[1], z = (c & 4) ? hi3[2] : lo[2];
            const float cx = V[0] * x + V[4] * y + V[8] * z + V[12], cy = V[1] * x + V[5] * y + V[9] * z + V[13];
            const float cw = V[3] * x + V[7] * y + V[11] * z + V[15], gw = cw * g;
            const bool ox0 = cx < -gw, ox1 = cx > gw, oy0 = cy < -gw, oy1 = cy > gw, ow = cw <= 0.0f;
            out[0] += ox0; out[1] += ox1; out[2] += oy0; out[3] += oy1; out[4] += ow;
            in += !(ox0 || ox1 || oy0 || oy1 || ow);
        }
        for (int k = 0; k < 5; ++k) if (out[k] == 8) return 0;
        return in == 8 ? 2 : 1;
    };
    // view.h cull_vp2: with the camera half a tick on, kept when either sees it (the larger answer)
    auto clip_test = [V, V2 = sp_V2_, &clip_one](const float lo[3], const float hi3[3]) {
        const int a = clip_one(V, lo, hi3);
        return V2 != nullptr && a < 2 ? std::max(a, clip_one(V2, lo, hi3)) : a;
    };
    // L60 WP-1 (2) (view.h coh_, B3NATIVE_STATIC_COHERENT): clip_test answered from a box's memo when its slack proves
    // the same answer under this camera; the reference part (coh_.build) makes the memos; else the test itself
    const bool coh = !coh_plain_ && V != nullptr && sp_V2_ == nullptr && !free_view && coh_begin(V, eye, sp_guard_, epoch);
    auto clip_m = [&, g = sp_guard_](const float lo[3], const float hi3[3], CullMemo* mp) -> int {   // (mp: null without coh)
        if (!coh || mp == nullptr) return clip_test(lo, hi3);
        CullMemo& mm = *mp;
        Coherent& c = coh_;
        ++c.part_tests;
        if (c.ring > 0 && mm.gen != 0) {   // the memo's own reference, if still in the ring and its slack proves it
            const Coherent::Ref& rf = c.refs[mm.gen % std::uint32_t(c.ring)];
            if (rf.live && rf.gen == mm.gen && double(mm.slack) > rf.A * double(mm.u) + rf.B + rf.K * (rf.E0 + double(mm.u) + 1.0)) {
                ++c.part_hits;
                ++(mm.gen == c.cur ? c.ring_dup : c.ring_hits);
                if (c.check) {
                    const int t = clip_test(lo, hi3);
                    ++c.checked;
                    if (t != mm.r && ++c.bad <= 8)
                        std::printf("[b3live] DT-CUT coherent cull check (ring): box (%.2f %.2f %.2f)-(%.2f %.2f %.2f) kept %d, tested %d (slack %.4f, u %.2f, A %.6f, B %.6f, age %u)\n",
                                    double(lo[0]), double(lo[1]), double(lo[2]), double(hi3[0]), double(hi3[1]), double(hi3[2]), int(mm.r), t,
                                    double(mm.slack), double(mm.u), rf.A, rf.B, unsigned(c.cur - mm.gen));
                }
                return mm.r;
            }
            ++c.ring_built;   // (made again below, at this part)
        }
        if (!c.build) {
            if (mm.gen != c.gen || !(double(mm.slack) > c.A * double(mm.u) + c.B + c.K * (c.E0 + double(mm.u) + 1.0))) return clip_test(lo, hi3);
            ++c.part_hits;
            if (c.check) {
                const int t = clip_test(lo, hi3);
                ++c.checked;
                if (t != mm.r && ++c.bad <= 8)
                    std::printf("[b3live] WP-1 coherent cull check: box (%.2f %.2f %.2f)-(%.2f %.2f %.2f) kept %d, tested %d (slack %.4f, u %.2f, A %.6f, B %.6f)\n",
                                double(lo[0]), double(lo[1]), double(lo[2]), double(hi3[0]), double(hi3[1]), double(hi3[2]), int(mm.r), t,
                                double(mm.slack), double(mm.u), c.A, c.B);
            }
            return mm.r;
        }
        // the reference part: clip_one's plane values (its own expressions), the class from their signs, the slack that
        // keeps each deciding sign
        float v[8][5];
        bool o[8][5];
        int outn[5] = {0, 0, 0, 0, 0}, in = 0;
        float u = 0.0f;
        for (int k = 0; k < 8; ++k) {
            const float x = (k & 1) ? hi3[0] : lo[0], y = (k & 2) ? hi3[1] : lo[1], z = (k & 4) ? hi3[2] : lo[2];
            const float cx = V[0] * x + V[4] * y + V[8] * z + V[12], cy = V[1] * x + V[5] * y + V[9] * z + V[13];
            const float cw = V[3] * x + V[7] * y + V[11] * z + V[15], gw = cw * g;
            v[k][0] = cx + gw; v[k][1] = gw - cx; v[k][2] = cy + gw; v[k][3] = gw - cy; v[k][4] = cw;
            bool any = false;
            for (int p = 0; p < 5; ++p) {
                o[k][p] = p < 4 ? v[k][p] < 0.0f : v[k][p] <= 0.0f;
                outn[p] += o[k][p];
                any = any || o[k][p];
            }
            in += !any;
            u = std::max(u, std::max(std::fabs(x - float(c.e0[0])), std::max(std::fabs(y - float(c.e0[1])), std::fabs(z - float(c.e0[2])))));
        }
        int r = in == 8 ? 2 : 1;
        float sl = 0.0f;
        for (int p = 0; p < 5; ++p)
            if (outn[p] == 8) {
                r = 0;
                float m = std::fabs(v[0][p]);
                for (int k = 1; k < 8; ++k) m = std::min(m, std::fabs(v[k][p]));
                sl = std::max(sl, m);
            }
        if (r == 2) {
            sl = std::fabs(v[0][0]);
            for (int k = 0; k < 8; ++k) for (int p = 0; p < 5; ++p) sl = std::min(sl, std::fabs(v[k][p]));
        } else if (r == 1) {
            float sa = 0.0f, sb = -1.0f;
            for (int p = 0; p < 5; ++p) {
                float best_in = 0.0f;
                for (int k = 0; k < 8; ++k) {
                    if (o[k][p]) sa = std::max(sa, std::fabs(v[k][p]));
                    else best_in = std::max(best_in, std::fabs(v[k][p]));
                }
                sb = sb < 0.0f ? best_in : std::min(sb, best_in);
            }
            sl = std::min(sa, sb);
        }
        mm.gen = c.gen;
        mm.r = std::int8_t(r);
        mm.slack = sl;
        mm.u = u * (1.0f + 1e-5f) + 1e-3f;
        ++c.built;
        if (double(sl) > c.K * (c.E0 + double(mm.u) + 1.0)) {   // (the signs proven at the reference camera itself)
            ++c.part_hits;
            if (c.check) {
                const int t = clip_test(lo, hi3);
                ++c.checked;
                if (t != r && ++c.bad <= 8)
                    std::printf("[b3live] WP-1 coherent cull check (reference part): kept %d, tested %d (slack %.4f)\n", r, t, double(sl));
            }
            return r;
        }
        return clip_test(lo, hi3);
    };
    // the projection's y scale (the view is a rotation): a box of radius r at distance d spans r / d * ys * 272 rows of
    // 544
    const float ys = V ? std::sqrt(V[1] * V[1] + V[5] * V[5] + V[9] * V[9]) : 1.0f;
    auto dist_box = [eye](const float lo[3], const float hi3[3]) {
        float d2 = 0.0f;
        for (int a = 0; a < 3; ++a) { const float e = eye[a] < lo[a] ? lo[a] - eye[a] : eye[a] > hi3[a] ? eye[a] - hi3[a] : 0.0f; d2 += e * e; }
        return std::sqrt(d2);
    };
    std::set<int> done;
    const std::size_t wb_s0 = list_src_.size();   // the track units' part of the list starts here
    if (whole_track && !game_cull) {   // the whole track (high detail), no streaming pop-in in the distance
        if (track_boxes.empty()) build_track_boxes();
        // frustum cull per unit against the game camera, with a wide horizontal field (aspect 4: nothing a window shows
        // is lost); a free camera draws everything
        float m[16];
        game_view_proj(f.cam, 4.0f, m);
        // gpu9: the units the game holds at high detail this frame; none named: no LOD switch
        std::set<int> high_units, resident;   // (resident = every unit the game holds, high or LOD)
        if (lod60 > 0 && !free_view)
            for (int j = 0; j < 17; ++j) {
                if (f.slot_unit[j] >= 0 && f.slot_kind[j] == 0) high_units.insert(f.slot_unit[j]);
                if (f.slot_unit[j] >= 0) resident.insert(f.slot_unit[j]);
            }
        const bool lod_on = !high_units.empty();
        if (lod_on && ++lod60_calls > 1 && (lod60_calls <= 4 || lod60_calls % 600 == 1))   // the totals of the lists before this one
            std::printf("[b3live] lod60 (gpu9, B3_TRACK_LOD60 %d, near %.0f, small %.1f px): %llu static lists, units drawn %.1f a list, "
                        "%.1f of them from the game's LOD unit (%.1f k triangles a list in place of %.1f k high), %.1f small far instances cut a list (%.1f "
                        "alpha-tested)\n",
                        lod60, double(lod60_near), double(lod60_small), (unsigned long long)(lod60_calls - 1), double(lod60_units) / double(lod60_calls - 1),
                        double(lod60_lo_units) / double(lod60_calls - 1), double(lod60_tris_lo) / double(lod60_calls - 1) / 1e3,
                        double(lod60_tris_hi) / double(lod60_calls - 1) / 1e3, double(lod60_inst_cut) / double(lod60_calls - 1),
                        double(lod60_inst_cut_at) / double(lod60_calls - 1));
        for (const UnitBox& b : track_boxes) {
            bool cull = false;
            if (!free_view) {
                int out[5] = {0, 0, 0, 0, 0};   // corners outside: x < -w, x > w, y < -w, y > w, w <= 0
                for (int c = 0; c < 8; ++c) {
                    const float x = (c & 1) ? b.hi[0] : b.lo[0], y = (c & 2) ? b.hi[1] : b.lo[1], z = (c & 4) ? b.hi[2] : b.lo[2];
                    const float cx = m[0] * x + m[4] * y + m[8] * z + m[12], cy = m[1] * x + m[5] * y + m[9] * z + m[13];
                    const float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
                    out[0] += cx < -cw; out[1] += cx > cw; out[2] += cy < -cw; out[3] += cy > cw; out[4] += cw <= 0.0f;
                }
                for (int k = 0; k < 5; ++k) cull = cull || out[k] == 8;
            }
            if (cull) continue;
            const int t = V && !free_view ? clip_m(b.lo, b.hi, &b.bmemo) : 2;
            if (t == 0) { ++cull_units_cut; continue; }
            if (coh && b.imemo.size() != b.items.size()) b.imemo.assign(b.items.size(), CullMemo{});
            if (lod_on) {   // gpu9: the game's LOD unit for a unit it does not hold high, at lod60_near or more
                ++lod60_units;
                const auto lu = lo_unit.find(b.unit);
                if (lu != lo_unit.end() && !high_units.count(b.unit) && b.n_static <= b.items.size() && dist_box(b.lo, b.hi) >= lod60_near) {
                    ++lod60_lo_units;
                    for (std::size_t q = 0; q < b.n_static; ++q) lod60_tris_hi += hi.items[std::size_t(b.items[q])].index_count / 3;
                    for (int k : lu->second) {
                        list_src_.push_back(&lo.items[std::size_t(k)]);
                        lod60_tris_lo += lo.items[std::size_t(k)].index_count / 3;
                    }
                    const bool boxes = b.ibox.size() == b.items.size() * 6;
                    const bool no_inst = lod60 >= 2 && !resident.count(b.unit);   // the PS2's own set: not held, no props
                    for (std::size_t q = b.n_static; q < b.items.size(); ++q) {   // its instances
                        if (no_inst) {
                            ++lod60_inst_cut;
                            lod60_tris_hi += hi.items[std::size_t(b.items[q])].index_count / 3;
                            continue;
                        }
                        if (boxes) {
                            const float* ib = &b.ibox[q * 6];
                            if (ib[0] <= ib[3]) {
                                if (t == 1 && clip_m(ib, ib + 3, coh ? &b.imemo[q] : nullptr) == 0) { ++cull_items_cut; continue; }
                                float c[3], r2 = 0.0f;
                                for (int a = 0; a < 3; ++a) { c[a] = 0.5f * (ib[a] + ib[a + 3]); r2 += 0.25f * (ib[a + 3] - ib[a]) * (ib[a + 3] - ib[a]); }
                                const float d = std::sqrt((c[0] - eye[0]) * (c[0] - eye[0]) + (c[1] - eye[1]) * (c[1] - eye[1]) + (c[2] - eye[2]) * (c[2] - eye[2]));
                                bool at = false;   // B3_TRACK_SMALL60_AT
                                const float lim = small_px(hi.items[std::size_t(b.items[q])], at);
                                if (V && d > 0.0f && 2.0f * std::sqrt(r2) / d * ys * 272.0f < lim) {
                                    ++lod60_inst_cut;
                                    lod60_inst_cut_at += at;
                                    lod60_tris_hi += hi.items[std::size_t(b.items[q])].index_count / 3;
                                    continue;
                                }
                            }
                        }
                        list_src_.push_back(&hi.items[std::size_t(b.items[q])]);
                    }
                    continue;
                }
            }
            if (t == 2 || b.ibox.size() != b.items.size() * 6) {
                for (int k : b.items) list_src_.push_back(&hi.items[std::size_t(k)]);
                continue;
            }
            for (std::size_t q = 0; q < b.items.size(); ++q) {   // a unit the frame cuts: its items one by one
                const float* ib = &b.ibox[q * 6];
                if (ib[0] <= ib[3] && clip_m(ib, ib + 3, coh ? &b.imemo[q] : nullptr) == 0) { ++cull_items_cut; continue; }
                list_src_.push_back(&hi.items[std::size_t(b.items[q])]);
            }
        }
    }
    // view.h lo_boxes: the resident set's exact cull and small-prop cut with lod60 on (the 60 mode; the Vita's PS2
    // preset draws the resident set); gpu11: the exact cull in the 30 FPS mode too (res_cull_on; no small cut there)
    const bool res_cull = (lod60 > 0 || res_cull_on) && V != nullptr && !free_view && !(whole_track && !game_cull);
    if (res_cull && track_boxes.empty()) build_track_boxes();
    bool res_any = false;
    bool res_hi_small = false;   // view.h small_hi: the small cut below is a high unit's at small_hi
    perf_set_fwd(V, f.fx.tick_vblank, true);   // view.h perf_cone_cos; PERF-EDGE: the tick VBlank
    const float crash_far = crash_far_for(f.blur.crashed);
    const bool perf_pops = perf_pops_on() && res_cull;   // view.h perf_prop_seen / perf_unit_seen
    if (perf_pops && perf_prop_cut_.size() != hi.items.size()) perf_prop_cut_.assign(hi.items.size(), 0);
    if (perf_hold_vb > 0 && res_cull && perf_prop_ahead_vb_.size() != hi.items.size()) perf_prop_ahead_vb_.assign(hi.items.size(), 0);
    const bool perf_edge = perf_pop_edge && res_cull;   // view.h perf_prop_edge
    if (perf_edge && perf_prop_edge_.size() != hi.items.size()) perf_prop_edge_.assign(hi.items.size(), 0);
    // a box's items [q0, q1) of scene sc: whole box t (0 none, 2 all, 1 one by one), the small cut for LOD-held props
    auto res_emit = [&](const b3view::Scene& sc, const UnitBox& bx, std::size_t q0, std::size_t q1, int t, bool small_cut) {
        const bool boxes = bx.ibox.size() == bx.items.size() * 6;
        if (coh && bx.imemo.size() != bx.items.size()) bx.imemo.assign(bx.items.size(), CullMemo{});
        for (std::size_t q = q0; q < q1; ++q) {
            const b3gfx::DrawItem& it = sc.items[std::size_t(bx.items[q])];
            const std::uint64_t tris = it.index_count / 3;
            res_tris_in += tris;
            if (t == 0) { ++res_items_cut; continue; }
            if (boxes && (t == 1 || small_cut)) {
                const float* ib = &bx.ibox[q * 6];
                if (ib[0] <= ib[3]) {
                    if (t == 1 && clip_m(ib, ib + 3, coh ? &bx.imemo[q] : nullptr) == 0) { ++res_items_cut; continue; }
                    if (small_cut) {
                        float c[3], r2 = 0.0f;
                        for (int a = 0; a < 3; ++a) { c[a] = 0.5f * (ib[a] + ib[a + 3]); r2 += 0.25f * (ib[a + 3] - ib[a]) * (ib[a + 3] - ib[a]); }
                        const float d = std::sqrt((c[0] - eye[0]) * (c[0] - eye[0]) + (c[1] - eye[1]) * (c[1] - eye[1]) + (c[2] - eye[2]) * (c[2] - eye[2]));
                        bool at = false;   // B3_TRACK_SMALL60_AT
                        float lim = res_hi_small ? small_hi : small_px(it, at);
                        if (perf_small_ahead >= 0.0f && perf_prop_ahead(it, c, eye)) lim = std::min(lim, perf_small_ahead);
                        bool sd = false;
                        const float lim0 = lim;
                        if (lod60_small_at_side > 0.0f) lim = small_side(it, c, eye, lim, sd);
                        if (d > 0.0f && 2.0f * std::sqrt(r2) / d * ys * 272.0f < lim) {
                            if (sd) small_side_count(true, 2.0f * std::sqrt(r2) / d * ys * 272.0f, lim0);
                            ++res_inst_cut;
                            res_inst_cut_at += at;
                            perf_small_hi_cut_ += res_hi_small;
                            if (perf_pops) perf_prop_seen(it, true, c, eye);
                            if (perf_edge) perf_prop_edge(it, true);
                            continue;
                        }
                        if (perf_pops) perf_prop_seen(it, false, c, eye);
                        if (perf_edge) perf_prop_edge(it, false);
                    }
                }
            }
            res_tris_out += tris;
            list_src_.push_back(&it);
        }
    };
    // view.h lod_hold: the game's per-unit state this list, then (below) the units held at LOD
    const bool lod_track = (lod_hold > 0 || lod_swaplog) && !(whole_track && !game_cull);
    if (lod_track) lod_list_begin(f);
    // one unit's items, from its high (or LOD) unit, with the resident set's cull when on
    auto unit_emit = [&](int u, bool high) {
        const auto& items = high ? hi_unit : lo_unit;
        const auto& sc = high ? hi : lo;
        if (res_cull) {
            res_any = true;
            ++res_units;
            res_lod_units += !high;
            const auto hb = hi_box_at.find(u);
            const UnitBox* hbox = hb != hi_box_at.end() ? &track_boxes[hb->second] : nullptr;
            const UnitBox* sbox = hbox;
            if (!high) { const auto lb = lo_boxes.find(u); sbox = lb != lo_boxes.end() ? &lb->second : nullptr; }
            const auto si = items.find(u);
            const std::size_t ns = si != items.end() ? si->second.size() : 0;
            bool cut = true;
            int t_s = -1;   // the static items' box answer (a high unit's instances test the same box: the same answer)
            if (sbox && sbox->items.size() >= ns && ns > 0) {   // its static items (sbox->items begin with them)
                const int t = clip_m(sbox->lo, sbox->hi, &sbox->bmemo);
                t_s = t;
                cut = cut && t == 0;
                res_emit(sc, *sbox, 0, ns, t, false);
            } else if (si != items.end()) {
                cut = false;
                for (int k : si->second) list_src_.push_back(&sc.items[std::size_t(k)]);
            }
            const auto ii = hi_inst.find(u);
            if (hbox && ii != hi_inst.end() && hbox->items.size() == hbox->n_static + ii->second.size()) {   // its instances (DT-CUT S1:
                // clip_m is a function of the box, the camera and the memo: called again on the same box in the
                // same part it gives the same answer)
                const bool dup = coh && coh_.ring > 0 && sbox == hbox && t_s >= 0;
                if (dup) ++coh_.ring_dup;
                const int t = dup ? t_s : clip_m(hbox->lo, hbox->hi, &hbox->bmemo);
                cut = cut && t == 0;
                res_hi_small = high && small_hi > 0.0f;
                res_emit(hi, *hbox, hbox->n_static, hbox->items.size(), t, res_hi_small || (!high && lod60 > 0 && (lod60_small > 0.0f || lod60_small_at > 0.0f)));
                res_hi_small = false;
            } else if (ii != hi_inst.end()) {
                cut = false;
                for (int k : ii->second) list_src_.push_back(&hi.items[std::size_t(k)]);
            }
            res_units_cut += cut;
            return;
        }
        if (auto it = items.find(u); it != items.end()) for (int k : it->second) list_src_.push_back(&sc.items[std::size_t(k)]);
        if (auto it = hi_inst.find(u); it != hi_inst.end()) for (int k : it->second) list_src_.push_back(&hi.items[std::size_t(k)]);
    };
    for (int j = 0; j < 17 && !(whole_track && !game_cull); ++j) {
        const int u = f.slot_unit[j];
        if (u < 0 || done.count(u) || (game_cull && (f.vis[j] & 3) == 0) || skip_units.count(u)) continue;
        done.insert(u);
        bool high = f.slot_kind[j] == 0;
        if (lod_track) lod_note(u, high, f, eye);   // the game's kind
        if (perf_pops) perf_unit_seen(u, high, eye);   // the game's own pops
        if (high && res_cull && (lod_far > 0.0f || crash_far > 0.0f) && perf_lod_far(u, eye, crash_far)) {   // view.h lod_far; PERF-NEXT 7
            high = false;
            ++perf_far_units_;
        }
        unit_emit(u, high);
    }
    if (lod_track && lod_hold > 0) {   // a unit the game drew lately with no main block now, drawn from its LOD unit
        lod_hold_scratch_.clear();
        lod_holds(f, done, lod_hold_scratch_);
        for (const int u : lod_hold_scratch_) {
            done.insert(u);
            unit_emit(u, false);
        }
    }
    if (lod_track) lod_list_end(f);
    if (coh) coh_end(0);   // L60 WP-1 (2)
    if (ss_on) ss_t[1] = b3perf::now_ns();
    resb_sort(wb_s0, whole_track && !game_cull);   // its passes when on, else WP-W (view.h wb_)
    if (!free_view) g17_apply(wb_s0, eye);   // B3_TRACK_BFC's compacted items for the held units
    if (ss_on) ss_t[2] = b3perf::now_ns();
    if (wb_.ready && !wb_state_.empty()) {   // this list's eligible high unit items and their distinct states
        const b3gfx::DrawItem* const hb = hi.items.data();
        std::set<int> st;
        for (const b3gfx::DrawItem* p : list_src_)
            if (p >= hb && p < hb + hi.items.size() && std::size_t(p - hb) < wb_state_.size() && wb_state_[std::size_t(p - hb)] >= 0) {
                ++wb_diag_items_;
                st.insert(wb_state_[std::size_t(p - hb)]);
            }
        wb_diag_states_ += st.size();
    }
    if (wb_.ready && (wb_lists_ <= 3 || wb_lists_ % 600 == 0)) {   // the totals so far (this list included)
        const double n = double(wb_lists_);
        if (!wb_state_.empty())
            std::printf("[b3live] WP-W diag: %.1f eligible high unit items a list in %.1f distinct draw states\n", double(wb_diag_items_) / n,
                        double(wb_diag_states_) / n);
        std::printf("[b3live] WP-W world batch (B3NATIVE_WORLD_BATCH): %llu static lists: the units' static items %.1f a list -> %.1f draws "
                    "after the merge (%.2f items a draw); build: %llu items -> %llu groups of %llu + %llu single\n",
                    (unsigned long long)wb_lists_, double(wb_members_) / n, double(wb_draws_) / n,
                    wb_draws_ ? double(wb_members_) / double(wb_draws_) : 0.0, (unsigned long long)wb_.n_items,
                    (unsigned long long)wb_.n_groups, (unsigned long long)wb_.n_batched, (unsigned long long)wb_.n_single);
        std::fflush(stdout);
    }
    if (res_any && (++res_calls <= 4 || res_calls % 600 == 0)) {   // the totals so far (this list included)
        const double n = double(res_calls);
        std::printf("[b3live] lod60 resident (gpu10, B3_TRACK_LOD60 %d, small %.1f px): %llu static lists, units held %.1f a list (%.1f at LOD), "
                    "%.1f wholly off screen; items cut %.1f (frustum) + %.1f (small LOD-held props; %.1f of them alpha-tested, B3_TRACK_SMALL60_AT %.1f) "
                    "a list; %.1f k triangles a list drawn of %.1f k\n",
                    lod60, double(lod60_small), (unsigned long long)res_calls, double(res_units) / n, double(res_lod_units) / n,
                    double(res_units_cut) / n, double(res_items_cut) / n, double(res_inst_cut) / n, double(res_inst_cut_at) / n,
                    double(lod60_small_at), double(res_tris_out) / n / 1e3, double(res_tris_in) / n / 1e3);
        if (lod_far > 0.0f || small_hi > 0.0f || perf_traffic_far > 0.0f || perf_car_lod != 1.0f)   // view.h
            std::printf("[b3live] PERF-DETAIL: LOD_FAR %.0f m: %.2f high units a list drawn at LOD; SMALL_HI %.1f px: %.2f high-unit props cut a "
                        "list; TRAFFIC_FAR %.0f m: %llu vehicles not drawn; CARLOD x %.2f: %llu vehicles at a lower LOD (since the start)\n",
                        double(lod_far), double(perf_far_units_) / n, double(small_hi), double(perf_small_hi_cut_) / n, double(perf_traffic_far),
                        (unsigned long long)perf_traffic_cut_, double(perf_car_lod), (unsigned long long)perf_carlod_low_);
        if (lod_far > 0.0f || perf_traffic_far > 0.0f)   // view.h: what visibly appeared ahead because of the cuts
            std::printf("[b3live] PERF-AHEAD pops (since the start; within 25 deg ahead): track %llu (a unit from LOD to high), traffic %llu "
                        "(a cut vehicle shown again, at %.0f m on average); %llu static lists\n", (unsigned long long)perf_pop_track_,
                        (unsigned long long)perf_pop_traffic_, perf_pop_traffic_ ? perf_pop_traffic_m_ / double(perf_pop_traffic_) : 0.0,
                        (unsigned long long)res_calls);
        if (perf_core_cos <= 1.0f)   // view.h perf_core_cos: what the narrow cone kept that the 35 deg values cut
            std::printf("[b3live] PERF-CORE: LOD_FAR_CORE %.0f m: %.2f units a list kept high; TRAFFIC_FAR_CORE %.0f m: %llu vehicles drawn "
                        "(since the start)\n", double(lod_far_core), double(perf_core_units_) / n, double(traffic_far_core),
                        (unsigned long long)perf_core_veh_);
        if (perf_pops_on() || perf_next_traffic_on() || lod60_small_at_side > 0.0f || crash_side_far > 0.0f) perf_fwd_line();
        std::fflush(stdout);
    }
    for (int b : f.backdrops)
        if (auto it = backdrop.find(b); b >= 0 && it != backdrop.end() && !skip_backdrops.count(b)) for (int k : it->second) list_src_.push_back(&hi.items[std::size_t(k)]);
    // view_gpu20.inc, B3_PROP_FRUSTUM: a prop whose world box is beyond one plane (clip_m) is not listed
    const bool g20s = g20_on_ > 0 && V != nullptr && !free_view && !(sun_shadows && prop_shadows) && g20_box_.size() == always.size() * 6;
    if (g20s) {
        g20_cut_now_.clear();
        if (coh && g20_memo_.size() != always.size()) g20_memo_.assign(always.size(), CullMemo{});
    }
    // view.h static_propmemo: each entry's placement from always_prop_ (made once per load, -1 none)
    const bool pm = static_propmemo > 0;
    if (pm && always_prop_.size() != always.size()) {
        always_prop_.resize(always.size());
        for (std::size_t q = 0; q < always.size(); ++q) {
            const auto ip = item_prop.find(always[q]);
            always_prop_[q] = ip != item_prop.end() ? ip->second : -1;
        }
        ++t60.pm_builds;
        pm_builds_run_.fetch_add(1, std::memory_order_relaxed);   // DT-SJ R4 (the round-2 line: t60 is reset every 600 frames)
    }
    for (std::size_t q = 0; q < always.size(); ++q) {
        const int k = always[q];
        if (pm) {
            const int pl = always_prop_[q];
            if (static_propmemo == 2) {   // the check: the map's answer
                const auto ip = item_prop.find(k);
                ++t60.pm_checked;
                if ((ip != item_prop.end() ? ip->second : -1) != pl && ++t60.pm_bad <= 4)
                    std::printf("[b3live] TICK-60 prop memo check: always %zu (item %d) kept %d, the map %d\n", q, k, pl, ip != item_prop.end() ? ip->second : -1);
            }
            if (pl != -1 && (f.props_off == 1 || std::binary_search(f.hidden.begin(), f.hidden.end(), std::uint16_t(pl)))) continue;
        } else if (const auto ip = item_prop.find(k); ip != item_prop.end() &&
            (f.props_off == 1 || std::binary_search(f.hidden.begin(), f.hidden.end(), std::uint16_t(ip->second))))
            continue;   // no props in this mode, or dynamised / gone: CB3PropManager::Render skips state 2
        if (g20s) {
            const float* ib = &g20_box_[q * 6];
            const std::uint64_t tris = hi.items[std::size_t(k)].index_count / 3;
            ++g20_seen_;
            g20_tris_seen_ += tris;
            if (ib[0] <= ib[3] && clip_m(ib, ib + 3, coh ? &g20_memo_[q] : nullptr) == 0) {
                ++g20_cut_;
                g20_tris_cut_ += tris;
                if (g20_verify_ > 0) g20_cut_now_.push_back(int(q));
                continue;
            }
        }
        list_src_.push_back(&hi.items[std::size_t(k)]);
    }
    if (g20s) g20_static_end(V, sp_V2_, sp_guard_);
    // Water: RenderBeforeVehicles draws, when D_00665F1D is set, the STATIC +0x2C object the camera unit's high block
    // +0x6E names (plain static objects) and the +0x30 object +0x6F names through material type 7
    list_water_.clear();
    if (f.water_on != 0) water.append(hi, f.current_unit, list_water_, skip_water);
    for (const auto& d : list_water_) list_src_.push_back(&d);
    resb_capture();   // a census pair (B3NATIVE_RESB_CENSUS / _VERIFY)
    if (!emit && emit_claim != nullptr) {   // B3NATIVE_STATIC_EMIT_AUTO, view.h sp_claim_
        int e = 0;
        emit = emit_claim->compare_exchange_strong(e, 1);
    }
    if (!ss_on && emit) {
        static_emit(epoch, out, out0);   // dlworld fix 3: the static part
        return;
    }
    ss_t[3] = b3perf::now_ns();
    StaticSplit& ss = g_static_split;   // B3NATIVE_STATIC_SPLIT
    if (!emit) {   // B3NATIVE_STATIC_EMIT_HERE: static_join emits (and adds the emit's share, static_split_tail)
        if (ss_on) for (int k = 0; k < 3; ++k) ss.ns[k].fetch_add(ss_t[k + 1] - ss_t[k], std::memory_order_relaxed);
        return;
    }
    const std::uint64_t hits0 = list_hits;
    static_emit(epoch, out, out0);
    ss_t[4] = b3perf::now_ns();
    for (int k = 0; k < 3; ++k) ss.ns[k].fetch_add(ss_t[k + 1] - ss_t[k], std::memory_order_relaxed);
    static_split_tail(ss_t[4] - ss_t[3], hits0);
}

// B3NATIVE_STATIC_CHUNK=1, default 0; view.h sc_: the static part in chunks.
namespace {
thread_local bool tl_sc_render = false;   // the render thread inside static_steal_try (a chunk's side)
}  // namespace

struct View::StaticChunks {
    struct Chunk {
        int kind = 0;   // 0 the resident units [a, b) of `units`, 1 `always` [a, b), 2 water
        std::size_t a = 0, b = 0;
        std::vector<const b3gfx::DrawItem*> src;   // its own segment of list_src_
        std::vector<b3gfx::DrawItem> water;        // kind 2: its own list (the tail copies it into list_water_)
        std::vector<int> g20_cut;                  // its cut `always` indices (g20_cut_now_ in chunk order)
        std::uint64_t res_units = 0, res_lod_units = 0, res_units_cut = 0, res_items_cut = 0, res_inst_cut = 0, res_inst_cut_at = 0,
                      res_tris_in = 0, res_tris_out = 0;
        std::uint64_t g20_seen = 0, g20_tris_seen = 0, g20_cut_n = 0, g20_tris_cut = 0, pm_checked = 0, pm_bad = 0;
        std::uint64_t coh_tests = 0, coh_hits = 0, coh_checked = 0, coh_bad = 0, coh_built = 0;
        bool res_any = false;
        void reset(int k, std::size_t a0, std::size_t b0) {
            kind = k;
            a = a0;
            b = b0;
            src.clear();
            water.clear();
            g20_cut.clear();
            res_units = res_lod_units = res_units_cut = res_items_cut = res_inst_cut = res_inst_cut_at = res_tris_in = res_tris_out = 0;
            g20_seen = g20_tris_seen = g20_cut_n = g20_tris_cut = pm_checked = pm_bad = 0;
            coh_tests = coh_hits = coh_checked = coh_bad = coh_built = 0;
            res_any = false;
        }
    };
    std::atomic<std::uint32_t> cursor{0xFFFFu};
    std::atomic<int> n{0}, finished{0}, render_chunks{0};
    std::uint32_t gen = 0;
    bool tail_render = false, counted = true;   // (read by the render thread after the job's future)
    std::vector<Chunk> chunks;                  // (resized by the setup only)
    std::vector<std::pair<int, bool>> units;    // the resident units in slot order, deduped; high
    // the part's inputs (static_part's arguments and its locals the chunks read)
    const Frame* f = nullptr;
    bool game_cull = false, emit = true, ss_on = false, coh = false, res_cull = false, g20s = false, pm = false;
    float eye[3] = {};
    float ys = 1.0f;
    unsigned epoch = 0;
    std::vector<b3gfx::DrawItem>* out = nullptr;
    std::size_t out0 = 0, wb_s0 = 0;
    std::atomic<int>* emit_claim = nullptr;
    std::uint64_t ss_t0 = 0;
};

void View::static_part_chunked(const Frame& f, bool game_cull, const float eye[3], unsigned epoch, std::vector<b3gfx::DrawItem>& out,
                               std::size_t out0, bool emit, std::atomic<int>* emit_claim) {
    StaticChunks& c = *sc_;
    c.gen = (c.gen + 1) & 0xFFFFu;
    c.cursor.store((c.gen << 16) | 0xFFFFu);   // closed first (seq_cst): no claim of the last job's cursor can succeed now
    c.finished.store(0, std::memory_order_relaxed);
    c.render_chunks.store(0, std::memory_order_relaxed);
    c.tail_render = false;
    c.counted = false;
    c.ss_on = StaticSplit::on();   // B3NATIVE_STATIC_SPLIT
    c.ss_t0 = c.ss_on ? b3perf::now_ns() : 0;
    c.f = &f;
    c.game_cull = game_cull;
    std::memcpy(c.eye, eye, sizeof c.eye);
    c.epoch = epoch;
    c.out = &out;
    c.out0 = out0;
    c.emit = emit;
    c.emit_claim = emit_claim;
    {   // the sky (static_part's own block)
        static const char* const skip = std::getenv("B3SKY_SKIP");
        static const unsigned m = skip ? unsigned(std::strtoul(skip, nullptr, 0)) : 0U;
        list_src_.clear();
        for (std::size_t k = 0; k < sky.items.size(); ++k)
            if (!(m >> k & 1U)) list_src_.push_back(&(free_view && int(k) == sky.cloud_item ? sky.cloud_free : sky.items[k]));
    }
    const float* V = sp_V_;
    c.coh = !coh_plain_ && V != nullptr && sp_V2_ == nullptr && !free_view && coh_begin(V, eye, sp_guard_, epoch, true);
    c.ys = V ? std::sqrt(V[1] * V[1] + V[5] * V[5] + V[9] * V[9]) : 1.0f;
    c.wb_s0 = list_src_.size();
    c.res_cull = (lod60 > 0 || res_cull_on) && V != nullptr && !free_view;   // (the whole track without the game cull: never chunked)
    if (c.res_cull && track_boxes.empty()) build_track_boxes();
    perf_set_fwd(V, f.fx.tick_vblank, true);   // view.h perf_cone_cos; PERF-EDGE: the tick VBlank
    const float crash_far = crash_far_for(f.blur.crashed);
    const bool perf_pops = perf_pops_on() && c.res_cull;   // view.h perf_prop_seen / perf_unit_seen
    if (perf_pops && perf_prop_cut_.size() != hi.items.size()) perf_prop_cut_.assign(hi.items.size(), 0);
    if (perf_hold_vb > 0 && c.res_cull && perf_prop_ahead_vb_.size() != hi.items.size()) perf_prop_ahead_vb_.assign(hi.items.size(), 0);
    if (perf_pop_edge && c.res_cull && perf_prop_edge_.size() != hi.items.size()) perf_prop_edge_.assign(hi.items.size(), 0);
    c.units.clear();   // static_part's `done` dedupe, in slot order
    for (int j = 0; j < 17; ++j) {
        const int u = f.slot_unit[j];
        if (u < 0 || (game_cull && (f.vis[j] & 3) == 0) || skip_units.count(u)) continue;
        bool seen = false;
        for (const auto& p : c.units) seen = seen || p.first == u;
        if (seen) continue;
        bool high = f.slot_kind[j] == 0;
        if (perf_pops) perf_unit_seen(u, high, eye);   // the game's own pops
        if (high && c.res_cull && (lod_far > 0.0f || crash_far > 0.0f) && perf_lod_far(u, eye, crash_far)) {   // view.h lod_far; PERF-NEXT 7
            high = false;
            ++perf_far_units_;
        }
        c.units.emplace_back(u, high);
    }
    if (c.coh && c.res_cull)   // the boxes' item memos sized here (res_emit's assign), before any chunk tests them
        for (const auto& [u, high] : c.units) {
            const auto hb = hi_box_at.find(u);
            const UnitBox* hbox = hb != hi_box_at.end() ? &track_boxes[hb->second] : nullptr;
            const UnitBox* sbox = hbox;
            if (!high) { const auto lb = lo_boxes.find(u); sbox = lb != lo_boxes.end() ? &lb->second : nullptr; }
            const auto& items = high ? hi_unit : lo_unit;
            const auto si = items.find(u);
            const std::size_t ns = si != items.end() ? si->second.size() : 0;
            if (sbox && sbox->items.size() >= ns && ns > 0 && sbox->imemo.size() != sbox->items.size()) sbox->imemo.assign(sbox->items.size(), CullMemo{});
            const auto ii = hi_inst.find(u);
            if (hbox && ii != hi_inst.end() && hbox->items.size() == hbox->n_static + ii->second.size() && hbox->imemo.size() != hbox->items.size())
                hbox->imemo.assign(hbox->items.size(), CullMemo{});
        }
    c.g20s = g20_on_ > 0 && V != nullptr && !free_view && !(sun_shadows && prop_shadows) && g20_box_.size() == always.size() * 6;
    if (c.g20s) {
        g20_cut_now_.clear();
        if (c.coh && g20_memo_.size() != always.size()) g20_memo_.assign(always.size(), CullMemo{});
    }
    c.pm = static_propmemo > 0;   // view.h static_propmemo: always_prop_ made before the chunks
    if (c.pm && always_prop_.size() != always.size()) {
        always_prop_.resize(always.size());
        for (std::size_t q = 0; q < always.size(); ++q) {
            const auto ip = item_prop.find(always[q]);
            always_prop_[q] = ip != item_prop.end() ? ip->second : -1;
        }
        ++t60.pm_builds;
        pm_builds_run_.fetch_add(1, std::memory_order_relaxed);   // DT-SJ R4 (the round-2 line: t60 is reset every 600 frames)
    }
    // the chunks: the units in slot groups, the props in index ranges (a third of N), water last
    const int nreq = static_chunk_n;
    const std::size_t nu = c.units.size(), nal = always.size();
    const int nw = f.water_on != 0 ? 1 : 0;
    const int na = nal ? int(std::min<std::size_t>(nal, std::size_t(std::max(1, nreq / 3)))) : 0;
    const int nr = nu ? int(std::min<std::size_t>(nu, std::size_t(std::max(1, nreq - na - nw)))) : 0;
    const int n = nr + na + nw;
    if (c.chunks.size() < std::size_t(n)) c.chunks.resize(std::size_t(n));
    for (int i = 0; i < nr; ++i) c.chunks[std::size_t(i)].reset(0, nu * std::size_t(i) / std::size_t(nr), nu * std::size_t(i + 1) / std::size_t(nr));
    for (int i = 0; i < na; ++i)
        c.chunks[std::size_t(nr + i)].reset(1, nal * std::size_t(i) / std::size_t(na), nal * std::size_t(i + 1) / std::size_t(na));
    if (nw) c.chunks[std::size_t(nr + na)].reset(2, 0, 0);
    c.n.store(n, std::memory_order_release);
    c.cursor.store(c.gen << 16, std::memory_order_release);   // published: chunk 0 next
    if (n == 0) {   // (nothing to share: the tail here)
        c.tail_render = tl_sc_render;
        static_chunk_tail(c);
        return;
    }
    static_chunk_work(c);
}

int View::static_chunk_work(StaticChunks& c) {
    int ran = 0;
    for (;;) {
        std::uint32_t cur = c.cursor.load(std::memory_order_acquire);
        int k = -1;
        for (;;) {
            const int nn = c.n.load(std::memory_order_acquire);
            if (int(cur & 0xFFFFu) >= nn) return ran;   // (none left, closed, or the last job's: a stale value fails below)
            if (c.cursor.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                k = int(cur & 0xFFFFu);
                break;
            }
        }
        static_chunk_run(c, k);
        ++ran;
        if (tl_sc_render) c.render_chunks.fetch_add(1, std::memory_order_relaxed);
        if (c.finished.fetch_add(1, std::memory_order_acq_rel) + 1 == c.n.load(std::memory_order_relaxed)) {   // the last chunk: the tail
            c.tail_render = tl_sc_render;
            static_chunk_tail(c);
            return ran;
        }
    }
}

void View::static_chunk_run(StaticChunks& c, int k) {
    StaticChunks::Chunk& ch = c.chunks[std::size_t(k)];
    const Frame& f = *c.f;
    if (ch.kind == 2) {   // water (static_part's water block, into the chunk's own list)
        if (f.water_on != 0) water.append(hi, f.current_unit, ch.water, skip_water);
        return;
    }
    const float* const eye = c.eye;
    const bool coh = c.coh;
    const float ys = c.ys;
    perf_set_fwd(sp_V_, f.fx.tick_vblank, true);   // the cone's axis on this chunk's thread (PerfFwd is per thread)
    const bool perf_pops = perf_pops_on() && c.res_cull && perf_prop_cut_.size() == hi.items.size();
    const bool perf_edge = perf_pop_edge && c.res_cull && perf_prop_edge_.size() == hi.items.size();
    // static_part's clip_one / clip_test / clip_m (the coherent memos' counts the chunk's own; coh_ read only
    // meanwhile)
    const float* V = sp_V_;
    auto clip_one = [g = sp_guard_](const float* V, const float lo[3], const float hi3[3]) {
        int out[5] = {0, 0, 0, 0, 0}, in = 0;
        for (int c = 0; c < 8; ++c) {
            const float x = (c & 1) ? hi3[0] : lo[0], y = (c & 2) ? hi3[1] : lo[1], z = (c & 4) ? hi3[2] : lo[2];
            const float cx = V[0] * x + V[4] * y + V[8] * z + V[12], cy = V[1] * x + V[5] * y + V[9] * z + V[13];
            const float cw = V[3] * x + V[7] * y + V[11] * z + V[15], gw = cw * g;
            const bool ox0 = cx < -gw, ox1 = cx > gw, oy0 = cy < -gw, oy1 = cy > gw, ow = cw <= 0.0f;
            out[0] += ox0; out[1] += ox1; out[2] += oy0; out[3] += oy1; out[4] += ow;
            in += !(ox0 || ox1 || oy0 || oy1 || ow);
        }
        for (int k = 0; k < 5; ++k) if (out[k] == 8) return 0;
        return in == 8 ? 2 : 1;
    };
    auto clip_test = [V, V2 = sp_V2_, &clip_one](const float lo[3], const float hi3[3]) {
        const int a = clip_one(V, lo, hi3);
        return V2 != nullptr && a < 2 ? std::max(a, clip_one(V2, lo, hi3)) : a;
    };
    auto clip_m = [&, g = sp_guard_](const float lo[3], const float hi3[3], CullMemo* mp) -> int {   // (mp: null without coh)
        if (!coh || mp == nullptr) return clip_test(lo, hi3);
        CullMemo& mm = *mp;
        const Coherent& cc = coh_;
        ++ch.coh_tests;
        if (!cc.build) {
            if (mm.gen != cc.gen || !(double(mm.slack) > cc.A * double(mm.u) + cc.B + cc.K * (cc.E0 + double(mm.u) + 1.0))) return clip_test(lo, hi3);
            ++ch.coh_hits;
            if (cc.check) {
                const int t = clip_test(lo, hi3);
                ++ch.coh_checked;
                if (t != mm.r && ++ch.coh_bad <= 8)
                    std::printf("[b3live] WP-1 coherent cull check: box (%.2f %.2f %.2f)-(%.2f %.2f %.2f) kept %d, tested %d (slack %.4f, u %.2f, A %.6f, B %.6f; DT-RG E2 chunk)\n",
                                double(lo[0]), double(lo[1]), double(lo[2]), double(hi3[0]), double(hi3[1]), double(hi3[2]), int(mm.r), t,
                                double(mm.slack), double(mm.u), cc.A, cc.B);
            }
            return mm.r;
        }
        float v[8][5];
        bool o[8][5];
        int outn[5] = {0, 0, 0, 0, 0}, in = 0;
        float u = 0.0f;
        for (int k = 0; k < 8; ++k) {
            const float x = (k & 1) ? hi3[0] : lo[0], y = (k & 2) ? hi3[1] : lo[1], z = (k & 4) ? hi3[2] : lo[2];
            const float cx = V[0] * x + V[4] * y + V[8] * z + V[12], cy = V[1] * x + V[5] * y + V[9] * z + V[13];
            const float cw = V[3] * x + V[7] * y + V[11] * z + V[15], gw = cw * g;
            v[k][0] = cx + gw; v[k][1] = gw - cx; v[k][2] = cy + gw; v[k][3] = gw - cy; v[k][4] = cw;
            bool any = false;
            for (int p = 0; p < 5; ++p) {
                o[k][p] = p < 4 ? v[k][p] < 0.0f : v[k][p] <= 0.0f;
                outn[p] += o[k][p];
                any = any || o[k][p];
            }
            in += !any;
            u = std::max(u, std::max(std::fabs(x - float(cc.e0[0])), std::max(std::fabs(y - float(cc.e0[1])), std::fabs(z - float(cc.e0[2])))));
        }
        int r = in == 8 ? 2 : 1;
        float sl = 0.0f;
        for (int p = 0; p < 5; ++p)
            if (outn[p] == 8) {
                r = 0;
                float m = std::fabs(v[0][p]);
                for (int k = 1; k < 8; ++k) m = std::min(m, std::fabs(v[k][p]));
                sl = std::max(sl, m);
            }
        if (r == 2) {
            sl = std::fabs(v[0][0]);
            for (int k = 0; k < 8; ++k) for (int p = 0; p < 5; ++p) sl = std::min(sl, std::fabs(v[k][p]));
        } else if (r == 1) {
            float sa = 0.0f, sb = -1.0f;
            for (int p = 0; p < 5; ++p) {
                float best_in = 0.0f;
                for (int k = 0; k < 8; ++k) {
                    if (o[k][p]) sa = std::max(sa, std::fabs(v[k][p]));
                    else best_in = std::max(best_in, std::fabs(v[k][p]));
                }
                sb = sb < 0.0f ? best_in : std::min(sb, best_in);
            }
            sl = std::min(sa, sb);
        }
        mm.gen = cc.gen;
        mm.r = std::int8_t(r);
        mm.slack = sl;
        mm.u = u * (1.0f + 1e-5f) + 1e-3f;
        ++ch.coh_built;
        if (double(sl) > cc.K * (cc.E0 + double(mm.u) + 1.0)) {
            ++ch.coh_hits;
            if (cc.check) {
                const int t = clip_test(lo, hi3);
                ++ch.coh_checked;
                if (t != r && ++ch.coh_bad <= 8)
                    std::printf("[b3live] WP-1 coherent cull check (reference part): kept %d, tested %d (slack %.4f; DT-RG E2 chunk)\n", r, t, double(sl));
            }
            return r;
        }
        return clip_test(lo, hi3);
    };
    if (ch.kind == 0) {   // the resident units [a, b): static_part's slot loop body
        bool res_hi_small = false;   // view.h small_hi
        auto res_emit = [&](const b3view::Scene& sc, const UnitBox& bx, std::size_t q0, std::size_t q1, int t, bool small_cut) {
            const bool boxes = bx.ibox.size() == bx.items.size() * 6;
            const bool memo = coh && bx.imemo.size() == bx.items.size();   // (sized by the setup)
            for (std::size_t q = q0; q < q1; ++q) {
                const b3gfx::DrawItem& it = sc.items[std::size_t(bx.items[q])];
                const std::uint64_t tris = it.index_count / 3;
                ch.res_tris_in += tris;
                if (t == 0) { ++ch.res_items_cut; continue; }
                if (boxes && (t == 1 || small_cut)) {
                    const float* ib = &bx.ibox[q * 6];
                    if (ib[0] <= ib[3]) {
                        if (t == 1 && clip_m(ib, ib + 3, memo ? &bx.imemo[q] : nullptr) == 0) { ++ch.res_items_cut; continue; }
                        if (small_cut) {
                            float cc[3], r2 = 0.0f;
                            for (int a = 0; a < 3; ++a) { cc[a] = 0.5f * (ib[a] + ib[a + 3]); r2 += 0.25f * (ib[a + 3] - ib[a]) * (ib[a + 3] - ib[a]); }
                            const float d = std::sqrt((cc[0] - eye[0]) * (cc[0] - eye[0]) + (cc[1] - eye[1]) * (cc[1] - eye[1]) + (cc[2] - eye[2]) * (cc[2] - eye[2]));
                            bool at = false;   // B3_TRACK_SMALL60_AT
                            float lim = res_hi_small ? small_hi : small_px(it, at);
                            if (perf_small_ahead >= 0.0f && perf_prop_ahead(it, cc, eye)) lim = std::min(lim, perf_small_ahead);
                            bool sd = false;
                            const float lim0 = lim;
                            if (lod60_small_at_side > 0.0f) lim = small_side(it, cc, eye, lim, sd);
                            if (d > 0.0f && 2.0f * std::sqrt(r2) / d * ys * 272.0f < lim) {
                                if (sd) small_side_count(true, 2.0f * std::sqrt(r2) / d * ys * 272.0f, lim0);
                                ++ch.res_inst_cut;
                                ch.res_inst_cut_at += at;
                                if (perf_pops) perf_prop_seen(it, true, cc, eye);
                                if (perf_edge) perf_prop_edge(it, true);
                                continue;
                            }
                            if (perf_pops) perf_prop_seen(it, false, cc, eye);
                            if (perf_edge) perf_prop_edge(it, false);
                        }
                    }
                }
                ch.res_tris_out += tris;
                ch.src.push_back(&it);
            }
        };
        for (std::size_t i = ch.a; i < ch.b; ++i) {
            const int u = c.units[i].first;
            const bool high = c.units[i].second;
            const auto& items = high ? hi_unit : lo_unit;
            const auto& sc = high ? hi : lo;
            if (c.res_cull) {
                ch.res_any = true;
                ++ch.res_units;
                ch.res_lod_units += !high;
                const auto hb = hi_box_at.find(u);
                const UnitBox* hbox = hb != hi_box_at.end() ? &track_boxes[hb->second] : nullptr;
                const UnitBox* sbox = hbox;
                if (!high) { const auto lb = lo_boxes.find(u); sbox = lb != lo_boxes.end() ? &lb->second : nullptr; }
                const auto si = items.find(u);
                const std::size_t ns = si != items.end() ? si->second.size() : 0;
                bool cut = true;
                if (sbox && sbox->items.size() >= ns && ns > 0) {
                    const int t = clip_m(sbox->lo, sbox->hi, &sbox->bmemo);
                    cut = cut && t == 0;
                    res_emit(sc, *sbox, 0, ns, t, false);
                } else if (si != items.end()) {
                    cut = false;
                    for (int q : si->second) ch.src.push_back(&sc.items[std::size_t(q)]);
                }
                const auto ii = hi_inst.find(u);
                if (hbox && ii != hi_inst.end() && hbox->items.size() == hbox->n_static + ii->second.size()) {
                    const int t = clip_m(hbox->lo, hbox->hi, &hbox->bmemo);
                    cut = cut && t == 0;
                    res_hi_small = high && small_hi > 0.0f;
                    res_emit(hi, *hbox, hbox->n_static, hbox->items.size(), t, res_hi_small || (!high && lod60 > 0 && (lod60_small > 0.0f || lod60_small_at > 0.0f)));
                    res_hi_small = false;
                } else if (ii != hi_inst.end()) {
                    cut = false;
                    for (int q : ii->second) ch.src.push_back(&hi.items[std::size_t(q)]);
                }
                ch.res_units_cut += cut;
                continue;
            }
            if (auto it = items.find(u); it != items.end()) for (int q : it->second) ch.src.push_back(&sc.items[std::size_t(q)]);
            if (auto it = hi_inst.find(u); it != hi_inst.end()) for (int q : it->second) ch.src.push_back(&hi.items[std::size_t(q)]);
        }
        return;
    }
    // kind 1: `always` [a, b) (static_part's props loop)
    const bool memo = coh && g20_memo_.size() == always.size();   // (sized by the setup)
    for (std::size_t q = ch.a; q < ch.b; ++q) {
        const int kq = always[q];
        if (c.pm) {
            const int pl = always_prop_[q];
            if (static_propmemo == 2) {   // the check: the map's answer
                const auto ip = item_prop.find(kq);
                ++ch.pm_checked;
                if ((ip != item_prop.end() ? ip->second : -1) != pl && ++ch.pm_bad <= 4)
                    std::printf("[b3live] TICK-60 prop memo check: always %zu (item %d) kept %d, the map %d\n", q, kq, pl, ip != item_prop.end() ? ip->second : -1);
            }
            if (pl != -1 && (f.props_off == 1 || std::binary_search(f.hidden.begin(), f.hidden.end(), std::uint16_t(pl)))) continue;
        } else if (const auto ip = item_prop.find(kq); ip != item_prop.end() &&
            (f.props_off == 1 || std::binary_search(f.hidden.begin(), f.hidden.end(), std::uint16_t(ip->second))))
            continue;
        if (c.g20s) {
            const float* ib = &g20_box_[q * 6];
            const std::uint64_t tris = hi.items[std::size_t(kq)].index_count / 3;
            ++ch.g20_seen;
            ch.g20_tris_seen += tris;
            if (ib[0] <= ib[3] && clip_m(ib, ib + 3, memo ? &g20_memo_[q] : nullptr) == 0) {
                ++ch.g20_cut_n;
                ch.g20_tris_cut += tris;
                if (g20_verify_ > 0) ch.g20_cut.push_back(int(q));
                continue;
            }
        }
        ch.src.push_back(&hi.items[std::size_t(kq)]);
    }
}

void View::static_chunk_tail(StaticChunks& c) {
    const Frame& f = *c.f;
    const float* const eye = c.eye;
    const int n = c.n.load(std::memory_order_relaxed);
    std::uint64_t ss_t[5] = {c.ss_t0, 0, 0, 0, 0};
    // the units' chunks: sources in chunk order, the sums (the coherent cull's part tests before coh_end, as
    // static_part)
    bool res_any = false;
    for (int k = 0; k < n; ++k) {
        const StaticChunks::Chunk& ch = c.chunks[std::size_t(k)];
        if (ch.kind != 0) continue;
        list_src_.insert(list_src_.end(), ch.src.begin(), ch.src.end());
        res_units += ch.res_units;
        res_lod_units += ch.res_lod_units;
        res_units_cut += ch.res_units_cut;
        res_items_cut += ch.res_items_cut;
        res_inst_cut += ch.res_inst_cut;
        res_inst_cut_at += ch.res_inst_cut_at;
        res_tris_in += ch.res_tris_in;
        res_tris_out += ch.res_tris_out;
        res_any = res_any || ch.res_any;
        coh_.part_tests += ch.coh_tests;
        coh_.part_hits += ch.coh_hits;
        coh_.checked += ch.coh_checked;
        coh_.bad += ch.coh_bad;
        coh_.built += ch.coh_built;
    }
    if (c.coh) coh_end(0);   // L60 WP-1 (2)
    if (c.ss_on) ss_t[1] = b3perf::now_ns();
    resb_sort(c.wb_s0, false);   // the units' part, now whole
    if (!free_view) g17_apply(c.wb_s0, eye);
    if (c.ss_on) ss_t[2] = b3perf::now_ns();
    if (wb_.ready && !wb_state_.empty()) {   // WP-W diag (static_part's)
        const b3gfx::DrawItem* const hb = hi.items.data();
        std::set<int> st;
        for (const b3gfx::DrawItem* p : list_src_)
            if (p >= hb && p < hb + hi.items.size() && std::size_t(p - hb) < wb_state_.size() && wb_state_[std::size_t(p - hb)] >= 0) {
                ++wb_diag_items_;
                st.insert(wb_state_[std::size_t(p - hb)]);
            }
        wb_diag_states_ += st.size();
    }
    if (wb_.ready && (wb_lists_ <= 3 || wb_lists_ % 600 == 0)) {   // the totals so far (this list included)
        const double nl = double(wb_lists_);
        if (!wb_state_.empty())
            std::printf("[b3live] WP-W diag: %.1f eligible high unit items a list in %.1f distinct draw states\n", double(wb_diag_items_) / nl,
                        double(wb_diag_states_) / nl);
        std::printf("[b3live] WP-W world batch (B3NATIVE_WORLD_BATCH): %llu static lists: the units' static items %.1f a list -> %.1f draws "
                    "after the merge (%.2f items a draw); build: %llu items -> %llu groups of %llu + %llu single\n",
                    (unsigned long long)wb_lists_, double(wb_members_) / nl, double(wb_draws_) / nl,
                    wb_draws_ ? double(wb_members_) / double(wb_draws_) : 0.0, (unsigned long long)wb_.n_items,
                    (unsigned long long)wb_.n_groups, (unsigned long long)wb_.n_batched, (unsigned long long)wb_.n_single);
        std::fflush(stdout);
    }
    if (res_any && (++res_calls <= 4 || res_calls % 600 == 0)) {   // the totals so far (this list included; after the sums)
        const double nl = double(res_calls);
        std::printf("[b3live] lod60 resident (gpu10, B3_TRACK_LOD60 %d, small %.1f px): %llu static lists, units held %.1f a list (%.1f at LOD), "
                    "%.1f wholly off screen; items cut %.1f (frustum) + %.1f (small LOD-held props; %.1f of them alpha-tested, B3_TRACK_SMALL60_AT %.1f) "
                    "a list; %.1f k triangles a list drawn of %.1f k\n",
                    lod60, double(lod60_small), (unsigned long long)res_calls, double(res_units) / nl, double(res_lod_units) / nl,
                    double(res_units_cut) / nl, double(res_items_cut) / nl, double(res_inst_cut) / nl, double(res_inst_cut_at) / nl,
                    double(lod60_small_at), double(res_tris_out) / nl / 1e3, double(res_tris_in) / nl / 1e3);
        std::fflush(stdout);
    }
    for (int b : f.backdrops)
        if (auto it = backdrop.find(b); b >= 0 && it != backdrop.end() && !skip_backdrops.count(b)) for (int k : it->second) list_src_.push_back(&hi.items[std::size_t(k)]);
    // the props' chunks: sources, GPU-20's counts and cut indices, the prop memo's check counts, in chunk order
    for (int k = 0; k < n; ++k) {
        const StaticChunks::Chunk& ch = c.chunks[std::size_t(k)];
        if (ch.kind != 1) continue;
        list_src_.insert(list_src_.end(), ch.src.begin(), ch.src.end());
        g20_seen_ += ch.g20_seen;
        g20_tris_seen_ += ch.g20_tris_seen;
        g20_cut_ += ch.g20_cut_n;
        g20_tris_cut_ += ch.g20_tris_cut;
        g20_cut_now_.insert(g20_cut_now_.end(), ch.g20_cut.begin(), ch.g20_cut.end());
        t60.pm_checked += ch.pm_checked;
        t60.pm_bad += ch.pm_bad;
        coh_.part_tests += ch.coh_tests;   // (after coh_end, as static_part's props tests: the next part's rebuild test reads them)
        coh_.part_hits += ch.coh_hits;
        coh_.checked += ch.coh_checked;
        coh_.bad += ch.coh_bad;
        coh_.built += ch.coh_built;
    }
    if (c.g20s) g20_static_end(sp_V_, sp_V2_, sp_guard_);
    list_water_.clear();   // water (static_part's): the chunk's list into list_water_ (static_emit's changing items)
    for (int k = 0; k < n; ++k)
        if (c.chunks[std::size_t(k)].kind == 2) list_water_.insert(list_water_.end(), c.chunks[std::size_t(k)].water.begin(), c.chunks[std::size_t(k)].water.end());
    for (const auto& d : list_water_) list_src_.push_back(&d);
    resb_capture();   // a census pair (B3NATIVE_RESB_CENSUS / _VERIFY)
    bool emit = c.emit;
    if (!emit && c.emit_claim != nullptr) {   // B3NATIVE_STATIC_EMIT_AUTO: the last chunk's side takes the claim
        int e = 0;
        emit = c.emit_claim->compare_exchange_strong(e, 1);
    }
    std::vector<b3gfx::DrawItem>& out = *c.out;
    if (!c.ss_on && emit) {
        static_emit(c.epoch, out, c.out0);
        return;
    }
    ss_t[3] = b3perf::now_ns();
    StaticSplit& ss = g_static_split;   // B3NATIVE_STATIC_SPLIT
    if (!emit) {
        if (c.ss_on) for (int k = 0; k < 3; ++k) ss.ns[k].fetch_add(ss_t[k + 1] - ss_t[k], std::memory_order_relaxed);
        return;
    }
    const std::uint64_t hits0 = list_hits;
    static_emit(c.epoch, out, c.out0);
    ss_t[4] = b3perf::now_ns();
    for (int k = 0; k < 3; ++k) ss.ns[k].fetch_add(ss_t[k + 1] - ss_t[k], std::memory_order_relaxed);
    static_split_tail(ss_t[4] - ss_t[3], hits0);
}

// a job's counts, once, after its wait (static_steal_try; the render thread)
void View::static_chunk_count(bool stolen) {
    StaticChunks* c = sc_.get();
    if (c == nullptr || c->counted) {   // (the job was not chunked)
        sc_last_chunked_ = false;
        return;
    }
    c->counted = true;
    sc_last_chunked_ = true;
    const int n = c->n.load(std::memory_order_relaxed), r = c->render_chunks.load(std::memory_order_relaxed);
    ++sc_stats_.jobs;
    sc_stats_.chunks += std::uint64_t(n);
    if (stolen) {
        ++sc_stats_.stolen_jobs;
        sc_stats_.stolen_chunks += std::uint64_t(n);
        return;
    }
    sc_stats_.render_chunks += std::uint64_t(r);
    if (r > 0) ++sc_stats_.helped; else ++sc_stats_.none;
    sc_stats_.render_tails += c->tail_render;
}

// B3NATIVE_STATIC_SPLIT: a part's emit share and the totals' line (also from static_join)
void View::static_split_tail(std::uint64_t emit_ns, std::uint64_t hits0) {
    StaticSplit& ss = g_static_split;
    ss.ns[3].fetch_add(emit_ns, std::memory_order_relaxed);
    ss.items.fetch_add(list_src_.size(), std::memory_order_relaxed);
    ss.hits.fetch_add(list_hits - hits0, std::memory_order_relaxed);
    const std::uint64_t n = ss.parts.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n % 600 == 0) {
        const double d = double(n) * 1e6;
        std::printf("[b3live] RES-M static part split (B3NATIVE_STATIC_SPLIT): %llu parts, ms a part: track select %.3f, WP-W sort %.3f, "
                    "rest (backdrops, always, water) %.3f, emit %.3f; %.1f source items a part, list cache hits %.1f%%, WP-W %s\n",
                    (unsigned long long)n, double(ss.ns[0].load()) / d, double(ss.ns[1].load()) / d, double(ss.ns[2].load()) / d,
                    double(ss.ns[3].load()) / d, double(ss.items.load()) / double(n), 100.0 * double(ss.hits.load()) / double(n),
                    wb_.ready ? "on" : "off");
        std::fflush(stdout);
    }
}

void View::draw_list(b3gfx::Device& dev, const Frame& f, const std::vector<ModelHead>& heads, bool game_cull,
                     const float eye[3], std::vector<b3gfx::DrawItem>& out) {
    // per-stage CPU times for b3replay --profile (prof_on)
    auto lap = [this, t = prof_on ? prof_clock() : 0](int k) mutable { if (!prof_on) return; const std::uint64_t n = prof_clock(); prof_ns[std::size_t(k)] += n - t; t = n; };
    const std::size_t out0 = out.size();   // this call's own items start here (world_merge)
    if (out0 == 0 && !f.split) effects.crash_levels(f.blur.crashed, f.fx.tick_vblank);   // SIXTY-OPT B3NATIVE_FX_CRASH_LEVELS (unset: nothing)
    b3rmark::M rm_view(b3rmark::kViewStatic);
    // view.h t60_parts, B3NATIVE_TICK60_STAGES=1: the list by part (t60_part_names), per kind
    const bool t60on = t60_parts && out0 == 0;
    // b3live/longframe.h, B3VITA_LONGFRAME_SPLIT=1: the same part stamps for the LONG-1 split (the race list only: out0
    // == 0)
    const bool lfon = out0 == 0 && b3live::longframe_split_on();
    const bool stag_on = b3live::sync_tag_on();
    static const char* const kDlTag[11] = {"dl head", "dl props", "dl cars", "dl effects", "dl crash", "dl popcorn+particles", "dl coronas+rain",
                                           "dl sparks+flash", "dl static join", "dl after", "dl after"};
    b3live::SyncTag dl_tag("dl head");   // (puts the caller's tag back at the return)
    std::uint64_t t60p[11] = {};
    const std::uint64_t t60c0 = t60on ? hud_thread_cpu_ns() : 0;
    // b3live/loop_stall.h, B3NATIVE_LOOP_STALL_MS=N, default 0: each part (0-9) of the race list that takes N ms or
    // more prints a LOOP-STALL line with its wall and the loop thread's CPU across it. Off: no read
    const bool stall_on = out0 == 0 && b3live::loop_stall_on();
    static const char* const kDlWhere[10] = {"the list's head: rain dry build, HUD prep submit", "props", "car lists: prefetch_cars, vehicle draws",
                                             "effects.draw + headlights", "crash / barriers", "the popcorn / particle helpers' joins",
                                             "coronas + rain", "the sparks helper's join, flash", "static_join: static_fut_ wait / steal, emit",
                                             "prefetch_load (car models), merge, checks"};
    b3live::LoopStallMark dl_stall;
    int dl_stall_k = -1;
    auto t60_at = [&](int k) {
        if (t60on || lfon) t60p[k] = b3perf::now_ns();
        if (stag_on) b3live::sync_tag() = kDlTag[k];
        if (stall_on && k < 10) {   // the part before ends, this one starts
            if (dl_stall_k >= 0) b3live::loop_stall_end(kDlTag[dl_stall_k], kDlWhere[dl_stall_k], dl_stall);
            dl_stall = b3live::loop_stall_mark();
            dl_stall_k = k;
        }
    };
    t60_at(0);
    if (rain_on(f) && !rain_dry_built) rain_dry_build();   // rain chosen after the load (the roofs' dry draws)
    hud_mirror = f.mirror;   // the markers hud_list places next follow this frame's mirror
    orbit_away[0] = f.orbit_away[0];
    orbit_away[1] = f.orbit_away[1];   // the render thread's place (B3VITA_RPROF; no-op elsewhere)
    // view.h replay_fx_only: no static part kept, handed back or split by this list (the caller's settings back after)
    struct FxOnly {
        View& v;
        bool on, reuse, back, split;
        ~FxOnly() { if (on) { v.static_reuse = reuse; v.list_handback = back; v.list_split = split; } }
    } fx_only{*this, replay_fx_only, static_reuse, list_handback, list_split};
    if (replay_fx_only) static_reuse = list_handback = list_split = false;
    if (!replay_fx_only && out0 == 0) g17_prepare(dev, f, eye);   // B3_TRACK_BFC's index lists for this eye
    if (static_cache.in_list && static_reuse) {   // the last list was not handed back: its kept static part is gone
        static_cache.in_list = false;
        static_cache.valid = false;
        static_cache.items.clear();
        ++hb_lost_;
        ee_forget();
    }
    // view.h list_split: the static part left where it is, the list given as two spans
    head_ = nullptr;
    split_now_ = (list_split || join_split_test) && join_split && out0 == 0;
    split_cross_ = split_check_ = false;
    // (B3_ARM_TEST=1, a proof aid for the step 4 entry points without a caller that arms: every draw_list arms its own
    // frame first, through popcorn_arm / static_arm, and takes it below)
    static const bool arm_test = [] { const char* e = std::getenv("B3_ARM_TEST"); return e && *e == '1'; }();
    if (arm_test && out0 == 0) {
        popcorn_arm(f);
        static_arm(dev, f, game_cull, eye);
    }
    hb_now_ = static_handback && list_handback && static_reuse && out0 == 0;   // (a split join keeps by a swap: static_join)
    bool static_pending = false;   // r9B: the static part is being built on the tick-prep worker
    unsigned prep_epoch = 0;       // (and the device epoch it was started with)
    // the static part kept from the tick's first frame (static_reuse; key: the tick and what selects the items)
    const bool reuse = static_reuse && static_cache.valid && static_cache.tick == f.tick && static_cache.game_cull == game_cull &&
                       static_cache.whole == whole_track && static_cache.free_view == free_view && static_cache.epoch == dev.resource_epoch();
    // view.h static_arm: the static part started ahead for this frame, taken; another frame's: waited for and dropped
    // before anything here steps the materials or starts a part
    const bool armed = !replay_fx_only && armed_.on && !reuse && armed_match(dev, f, game_cull, eye);
    if (armed_.on && !armed && !replay_fx_only) {   // (an arm is the next tick frame's, left as it is)
        static_steal_try();
        static_fut_.get();
        sj_pulled_ = false;   // the dropped part's pull is not the next join's
        armed_.on = false;
        ++arm_stats.stat_dropped;
        if (armed_.by_value) {   // the materials back as they were before the arm
            if (reuse) ++varm_stats.dropped_other; else ++varm_stats.dropped_key;
            arm_value_dropped();
        }
    }
    if (replay_fx_only) {   // none (the device draws the tick frame's)
        ++static_reused;
    } else if (reuse && split_now_) {   // the kept part read in place (the head)
        head_ = static_cache.lend >= 0 ? head_pool_[static_cache.lend].get() : &static_cache.items;
        ++split_reads;
        ++static_reused;
    } else if (reuse) {
        ee_forget();   // the kept part moved or copied by a list without the split
        if (static_cache.lend >= 0) lend_unlend();   // the lent part copied back (not by the split)
        if (hb_now_) {   // the kept vector is this list (no copy); list_done hands it back
            out.swap(static_cache.items);
            static_cache.n = out.size();
            static_cache.in_list = true;
            ++hb_swaps_;
        } else out.insert(out.end(), static_cache.items.begin(), static_cache.items.end());
        ++static_reused;
    } else if (armed) {   // started by static_arm (the materials stepped there, for this frame)
        armed_.on = false;
        if (armed_.by_value) {   // taken by value (its key matched: the same materials' states)
            armed_.by_value = false;
            anim_before_ok_ = false;
            ++varm_stats.taken;
        }
        static_pending = true;
        prep_epoch = armed_.epoch;
        ++arm_stats.stat_taken;
        sj_claimed_ = armed_.claimed;   // run here outside a wait (static_join checks it)
        armed_.claimed = 0;
        this->t60p.flags |= kPtArmed;   // (draw_list has its own t60p: the stage stamps)
    } else {
        if (animate) {   // animated track materials: frame textures and UV scroll of the route's items for this frame
            bool cap = false;
            anim_states(f, anim_scratch, &cap);   // into a kept vector (every entry assigned: the same states)
            b3view::animate(hi, anim_scratch);
            b3view::animate(lo, anim_scratch);
            // CMVIS (Crash Mode's flags flickered with no texture as you spawn in): B3NATIVE_ANIM_LOG=1 prints every
            // 60th stepped frame (and the first 30) each animated material's frame
            static const bool anim_log = [] { const char* e = std::getenv("B3NATIVE_ANIM_LOG"); return e && *e == '1'; }();
            static std::uint64_t anim_n = 0;
            if (anim_log && (anim_n < 30 || anim_n % 60 == 0)) {
                std::string s;
                char b[160];
                const auto& an = hi.model.track_anims;
                for (std::size_t k = 0; k < an.size() && k < anim_scratch.size(); ++k) {
                    const auto& a = an[k];
                    const int cur = anim_scratch[k].cur;
                    const int fr = cur >= 0 && std::size_t(cur) < a.frames.size() ? a.frames[std::size_t(cur)] : -2;
                    const std::string nm = fr >= 0 && std::size_t(fr) < hi.model.textures.size() ? hi.model.textures[std::size_t(fr)].name : "?";
                    const long th = fr >= 0 && std::size_t(fr) < hi.textures.size() ? long(hi.textures[std::size_t(fr)]) : -1;
                    std::size_t items = 0, none = 0;
                    std::string where;   // (the first log: each item's box centre, world)
                    for (const int it : hi.anim_items)
                        if (hi.model.draws[std::size_t(it)].anim == int(k) && std::size_t(it) + hi.item_base < hi.items.size()) {
                            ++items;
                            const b3gfx::DrawItem& di = hi.items[std::size_t(it) + hi.item_base];
                            none += di.texture == b3gfx::kNone ? 1 : 0;
                            if (anim_n == 0) {
                                char w[64];
                                std::snprintf(w, sizeof w, " (%.0f %.0f %.0f)", double(di.bounds[0] + di.bounds[3]) * 0.5,
                                              double(di.bounds[1] + di.bounds[4]) * 0.5, double(di.bounds[2] + di.bounds[5]) * 0.5);
                                where += w;
                            }
                        }
                    if (!where.empty()) s += " at" + where;
                    std::snprintf(b, sizeof b, " [m%d %s %d/%zu t=%.3f p=%.3f tex %ld items %zu none %zu]", a.material, nm.c_str(), cur, a.frames.size(),
                                  double(anim_scratch[k].t), double(anim_scratch[k].period), th, items, none);
                    s += b;
                }
                std::printf("[b3live] CMVIS anim frame %llu tick %zu now %.3f cam (%.0f %.0f %.0f) z (%.2f %.2f %.2f): %zu materials, %s:%s\n", (unsigned long long)anim_n,
                            f.tick, double(f.anim_now), double(f.cam.m.r[3][0]), double(f.cam.m.r[3][1]), double(f.cam.m.r[3][2]),
                            double(f.cam.m.r[2][0]), double(f.cam.m.r[2][1]), double(f.cam.m.r[2][2]), an.size(),
                            cap ? "the game's states" : "recomputed", s.c_str());
            }
            ++anim_n;
        }
        const unsigned epoch = dev.resource_epoch();
        sp_take();   // the settings the part reads, taken now
        // r9B step 3 (view.h static_prep): the static part on the tick-prep worker while the props, cars and effects
        // are built here (both only read hi / lo, the materials stepped above)
        if (PrepWorker* pw = static_prep ? prep_worker() : nullptr) {
            static_pending = true;
            prep_epoch = epoch;
            static_out_.clear();
            sp_emit_ = static_emit_here;   // the emit left to static_join
            // B3NATIVE_STATIC_EMIT_AUTO, view.h sp_claim_: left to whichever side claims it first
            std::shared_ptr<std::atomic<int>> claim = sp_emit_ && static_emit_auto ? std::make_shared<std::atomic<int>>(0) : nullptr;
            sp_claim_ = claim;
            static_fut_ = static_submit(pw, [this, &f, game_cull, eye, epoch, emit = !sp_emit_, claim] {
                const std::uint64_t t0 = b3perf::now_ns();
                static_part(f, game_cull, eye, epoch, static_out_, 0, emit, claim.get());
                static_job_ns_ = b3perf::now_ns() - t0;
                b3perf::sample(b3perf::kPrepStatic, static_job_ns_);
            });
        } else {
            static_part(f, game_cull, eye, epoch, out, out0);
            if (static_reuse) static_keep(f, game_cull, epoch, out.begin() + std::ptrdiff_t(out0), out.end());
        }
    }
    hud_prep_submit();   // r9B step 2: the HUD's rebuild queued after the static part
    t60_at(1);
    // the static part is merged already; dlworld fix 3: so is it with list_cache, its last entry still open (r9B: a
    // static part on the worker: merge0 set again when it is put in)
    std::size_t merge0 = static_reuse ? out.size() : list_cache && world_merge && out.size() > out0 ? out.size() - 1 : out0;
    for (const auto& p : f.props) {   // the dynamic list, at the placements' live matrices
        if (replay_fx_only) break;   // the tick frame's drawn again by the device
        const auto it = prop_items.find(p.placement);
        if (it == prop_items.end()) continue;
        for (int k : it->second) {
            out.push_back(hi.items[std::size_t(k)]);   // placed in the list (no local copy)
            to_colmajor(p.m, out.back().model);
            if (g20_on_ > 0 && g20_dyn_out(k, out.back().model)) out.pop_back();   // B3_PROP_FRUSTUM: beyond the frame
        }
    }
    if (night_on(f) && !night_texinfo.empty()) night_texlog(out, 0);
    lap(0);
    rm_view.to(b3rmark::kViewCars);
    t60_at(2);
    // Cars: RenderVehicle's draws per vehicle, at the LOD the game's Draw code picks from its camera
    frame_now = f.fx.now;
    prefetch_cars(heads, f.vehicles);   // dlworld fix 1
    // view.h sixty_patch: a tick frame of the 60 mode keeps its cars' draws; its in-between frames patch copies
    const bool cars_keep = sixty_patch || sixty_cartab;
    const bool patch_frame = reuse && cars_keep && tick_cars_.valid && tick_cars_.tick == f.tick && tick_cars_.epoch == dev.resource_epoch() &&
                             tick_cars_.reflect == car_reflect;
    const bool tick_record = static_reuse && cars_keep && !reuse;
    if (tick_record) {
        // the last tick's tables kept for this tick frame (the same resources and reflections setting)
        prev_valid_ = cartab_keep && sixty_cartab && !sixty_patch && tick_cars_.valid && tick_cars_.epoch == dev.resource_epoch() &&
                      tick_cars_.reflect == car_reflect;
        if (prev_valid_) {
            prev_cars_.swap(tick_cars_.cars);
            prev_tabs_.swap(tick_cars_.tabs);
        } else prev_cars_.clear();
        tick_cars_.valid = tick_cars_.fx_valid = false;
        tick_cars_.cars.clear();
        tick_cars_.items.clear();
        tick_cars_.fx.clear();
        tick_cars_.ntabs = 0;
        ++sixty_stats.tick_frames;
    }
    if (patch_frame) ++sixty_stats.patch_frames;
    // a 60-mode frame of the tick an earlier frame (its tick frame) drew is an in-between frame: its particles are
    // built half a game step later.
    if (static_reuse && (!p60_tick_valid_ || p60_tick_ != f.tick)) {
        p60_tick_ = f.tick;
        p60_tick_valid_ = true;
        effects.particle_between = false;
    } else {
        if (!static_reuse && p60_tick_valid_ && p60_tick_ != f.tick) p60_tick_valid_ = false;
        effects.particle_between = p60_tick_valid_ && p60_tick_ == f.tick;
    }
    // (B3_PARTICLES60_SHOT_HALF=1, a proof aid: a frame past its tick's instant (alpha > 0, e.g. shots "poll+0.5")
    // draws the in-between build: the half-step particles to look at beside the tick's)
    static const bool p60_shot_half = [] { const char* e = std::getenv("B3_PARTICLES60_SHOT_HALF"); return e && *e == '1'; }();
    if (p60_shot_half && f.alpha > 0.0f) effects.particle_between = true;
    // effects.h popcorn_kick: the popcorn build started on its helper now, with the objects draw_popcorn takes below
    if (show_effects && !(patch_frame && sixty_fxkeep && tick_cars_.fx_valid)) {
        effects.particles = show_particles;   // (set again before effects.draw: the same value)
        effects.popcorn_kick(f.fx, f.tick_cam, corona_view ? *corona_view : f.cam, true);
        effects.fx_early_kick(f.fx);   // RACE-60 WP-2 (B3NATIVE_FX_EARLY_KICK, default 0: nothing)
    }
    // (the fades the shadows and the headlight pools take, made here before the cars -- traffic_fade and the sun box
    // are pure functions of the frame: the same values as made after them before)
    vehicle_fades.resize(f.vehicles.size());   // traffic-popin: the shadows and lights fade with their cars
    for (std::size_t k = 0; k < f.vehicles.size(); ++k) vehicle_fades[k] = traffic_fade(f.vehicles[k], frame_now, f.cam.m.r[3]);
    // SUN SHADOWS: where a car casts a sun shadow its blob fades to 30%, so the two do not stack to black (the box and
    // the gate as post_frame and b3gfx's caster pass make them: towards the ENVIRO sun, the moon at night)
    const std::vector<float>* blob = &vehicle_fades;
    std::vector<float> blob_fades;
    b3gfx::FrameParams::SunShadow box;
    if (sun_shadows && sky.has_enviro && (!night_on(f) || night.moon) && show_effects) {
        float L[3];
        if (night_on(f)) moon_direction(sky.enviro.to_sun, L);
        else std::memcpy(L, sky.enviro.to_sun, sizeof L);
        if (sun_shadow_box(f, L, box)) {
            blob_fades = vehicle_fades;
            const float* m = box.view_proj;
            for (std::size_t k = 0; k < f.vehicles.size(); ++k) {
                const float* p = f.vehicles[k].main.r[3];
                const float x = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12], y = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13];
                const float in = 1.0f - std::clamp((std::max(std::fabs(x), std::fabs(y)) - 0.85f) / 0.1f, 0.0f, 1.0f);
                blob_fades[k] *= 1.0f - 0.7f * in * b3gfx::sun_shadow_gate(vehicle_sky_open(f.vehicles[k], f.vehicles));
            }
            blob = &blob_fades;
        }
    }
    // effects.h prefog_kick: the shadows', skid marks', scrapes' and headlight pools' vertices built on their helper
    // while the cars are listed, with the objects and settings effects.draw / draw_headlights take below
    {
        const bool lights = night_on(f) && night.lights <= 0 && f.fx.valid;
        effects.particles = show_particles;   // (set again before effects.draw: the same value)
        // (effects.h trail_off_log: the matrices the skid marks are drawn with -- this list's own, cull_view_proj
        effects.prefog_kick(dev, f.vehicles, f.fx, blob, show_effects, lights, night.shape, night.lamp, &vehicle_fades, cull_view_proj,
                            cull_view_proj != nullptr && cull_vp2_on ? cull_vp2 : nullptr);
    }
    cars_mode_ = patch_frame ? 2 : tick_record ? 1 : 0;
    if (!replay_fx_only) {   // reflect-tunnel: the track in the env map (and the cars); taillights (the device's)
        b3view::CarGlobals g = car_globals;
        g.env_world = env_world_map(dev, f, heads, &g);
        g17_car_vp_ = free_view ? nullptr : cull_view_proj;   // B3_CAR_FRUSTUM (main view only)
        const float crash_far = crash_far_for(f.blur.crashed);
        if (crash_far > 0.0f) ++perf_crash_frames_;
        perf_veh_now_vb_ = f.fx.tick_vblank;   // view.h perf_hold_vb: the main view updates the vehicles' hold / edge
        perf_veh_main_ = true;
        vehicle_draws(dev, f.cam, f.vehicles, f.vehicles, heads, game_cull, eye, g, out, true,
                      night_on(f) || rain_on(f) ? tail_level() : -1.0f, crash_far);
        perf_veh_main_ = false;
        g17_car_vp_ = nullptr;
    }
    cars_mode_ = 0;
    if (tick_record) {
        tick_cars_.valid = true;
        tick_cars_.tick = f.tick;
        tick_cars_.epoch = dev.resource_epoch();
        tick_cars_.reflect = car_reflect;
    }
    if (ghost && !replay_fx_only) ghost_draws(dev, f, eye, out);   // the Time Attack ghost
    lap(1);
    rm_view.to(b3rmark::kViewEffects);
    t60_at(3);
    // Effects stage: CB3World::Render draws RenderShadows and RenderPreFogEffects after the cars, the specular and the
    // props; b3gfx draws DrawItem::effect after everything else, in this order
    fx_stats = EffectStats{};
    effects.particles = show_particles;
    if (show_effects) effects.draw(dev, f.vehicles, f.fx, out, &fx_stats, blob);
    // night mode (remaster-features): the headlight pools, drawn after the frame is darkened (b3gfx's post-fog stage);
    // nightlights: only on the presets without the projected beams (night.lights 0; else post_frame's lamps)
    if (night_on(f) && night.lights <= 0 && f.fx.valid) effects.draw_headlights(dev, f.vehicles, night.shape, night.lamp, out, &vehicle_fades);
    lap(2);
    rm_view.to(b3rmark::kViewOther);
    t60_at(4);
    // then CB3GameData::Draw after the fog pass, then func_0021C010's STATIC +0x28 entry
    crash_draws(f, out);
    if (crash_objects && f.crash.barriers == 1)
        if (const auto it = barrier.find(f.crash.barrier_group); it != barrier.end())
            for (int k : it->second) out.push_back(hi.items[std::size_t(k)]);
    // Coronas: CB3EffectsManager::RenderPostFogEffects 0x261E00 draws the three corona arrays after the fog pass and
    // CB3GameData::Draw, when D_00665F2C is set [C matched].
    lap(3);
    rm_view.to(b3rmark::kViewPopcorn);
    t60_at(5);
    if (patch_frame && sixty_fxkeep && tick_cars_.fx_valid) {   // the tick frame's popcorn / particles
        out.insert(out.end(), tick_cars_.fx.begin(), tick_cars_.fx.end());
        ++sixty_stats.fx_kept;
    } else {
        const std::size_t fx0 = out.size();
        const std::uint64_t lf_p0 = lfon ? b3perf::now_ns() : 0;   // the popcorn draw, then the particle draw
        if (show_effects) effects.draw_popcorn(dev, f.fx, f.tick_cam, corona_view ? *corona_view : f.cam, out, &fx_stats);
        const std::uint64_t lf_p1 = lfon ? b3perf::now_ns() : 0;
        if (show_effects) effects.draw_particles(dev, f.fx, out, &fx_stats);   // the particle arrays (smoke, dust, glass, fire ...)
        if (lfon) {
            b3live::loop_phase_add(b3live::kLpPopcorn, lf_p1 - lf_p0);
            b3live::loop_phase_add(b3live::kLpParticles, b3perf::now_ns() - lf_p1);
        }
        if (tick_record && sixty_fxkeep) {
            tick_cars_.fx.assign(out.begin() + std::ptrdiff_t(fx0), out.end());
            tick_cars_.fx_valid = true;
        }
    }
    effects.popcorn_settle();   // a started build not taken (none in practice)
    effects.prefog_settle();    // likewise
    lap(4);
    rm_view.to(b3rmark::kViewCoronas);
    t60_at(6);
    corona_stats = CoronaStats{};
    if (corona_tidy_mode() == 1) corona_arrays_clear(corona_arrays);   // DT-CUT2 #7 (B3NATIVE_CORONA_TIDY): capacity kept
    else corona_arrays = CoronaArrays{};
    const CoronaInputs& ci = f.fx.coronas;
    if (show_effects && show_coronas && f.fx.effects_on && ci.valid && ci.k) {
        const Camera& cam = corona_view ? *corona_view : f.cam;
        float pos[3], point[3];
        for (int k = 0; k < 3; ++k) { pos[k] = cam.m.r[3][k]; point[k] = pos[k] - 2.0f * cam.m.r[2][k]; }
        // the players' boost glow colours (CarPaint::flame_custom; -1 the game's)
        const std::int64_t flame[2] = {car_paint[0].flame_custom ? std::int64_t(car_paint[0].flame_rgb) : -1,
                                       car_paint[1].flame_custom ? std::int64_t(car_paint[1].flame_rgb) : -1};
        // view.h corona_nofade: the lights at the game's strength, faded only as their car appears / vanishes
        // (traffic_fade without its 275 m band)
        const std::vector<float>* lfades = &vehicle_fades;
        if (corona_nofade) {
            light_fades_.resize(f.vehicles.size());
            for (std::size_t k = 0; k < f.vehicles.size(); ++k) light_fades_[k] = traffic_fade(f.vehicles[k], frame_now, f.cam.m.r[3], false);
            lfades = &light_fades_;
        }
        if (night_on(f) || rain_on(f)) {   // night mode, rain: the race cars' and traffic's head and tail lights on
            std::vector<Vehicle> lit = f.vehicles;
            for (Vehicle& v : lit)
                if (v.corona.valid && v.kind != VehicleKind::kCrashed) {
                    v.corona.lights |= 0x0C;
                    v.corona.tail = tail_level();   // the tail level, rising to the brake light with the brake
                    v.corona.brake = v.brake;
                }
            build_coronas(ci, lit, point, pos, corona_arrays, lfades, flame);
        } else {
            build_coronas(ci, f.vehicles, point, pos, corona_arrays, lfades, flame);
        }
        // view.h perf_coronas_ahead: with the cone on, a corona within it is kept whatever its source (the camera looks
        // along -r[2]: `point` above)
        const bool cor_cone = coronas_cars_only && perf_coronas_ahead && perf_cone_cos <= 1.0f;
        const float cor_sg = perf_corona_at ? 1.0f : -1.0f;   // view.h perf_corona_at: the camera looks along +r[2]
        float cor_fw[3] = {cor_sg * cam.m.r[2][0], cor_sg * cam.m.r[2][1], cor_sg * cam.m.r[2][2]};
        {
            const float l = std::sqrt(cor_fw[0] * cor_fw[0] + cor_fw[1] * cor_fw[1] + cor_fw[2] * cor_fw[2]);
            for (float& x : cor_fw) x = l > 0.0f ? x / l : 0.0f;
        }
        float cor_cos = perf_cone_cos;   // view.h perf_cone_screen: the camera's diagonal half-FOV (Hor+) + the margin
        if (cor_cone && perf_cone_screen > 0.0f && cam.half_w > 0.0f && cam.half_h > 0.0f) {
            const float hw = std::max(cam.half_w, render_aspect > 0.0f ? cam.half_h * render_aspect : 0.0f);
            cor_cos = perf_screen_cos(std::atan(std::sqrt(hw * hw + cam.half_h * cam.half_h)) * 57.2957795f);
        }
        auto cor_in_cone = [&](const float* p) {
            const float d[3] = {p[0] - pos[0], p[1] - pos[1], p[2] - pos[2]};
            const float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            return l > 0.0f && d[0] * cor_fw[0] + d[1] * cor_fw[1] + d[2] * cor_fw[2] >= cor_cos * l;
        };
        if (cor_cone) ++perf_corona_frames_;
        const bool cor_edge = cor_cone && perf_pop_edge && cull_view_proj != nullptr && !free_view;   // dropped on screen
        auto cor_on_screen = [&](const float* p) {
            const float* m = cull_view_proj;
            const float cx = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12], cy = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13];
            const float cw = m[3] * p[0] + m[7] * p[1] + m[11] * p[2] + m[15];
            return cw > 0.0f && std::fabs(cx) <= cw && std::fabs(cy) <= cw;
        };
        if (cor_edge) ++perf_edge_cor_frames_;
        if (coronas_cars_only) {   // view.h coronas_cars_only: array 0 keeps the race cars' lights
            std::vector<CoronaSlot>& sl = corona_arrays.slot[0];
            std::vector<CoronaSource>& sr = corona_arrays.src[0];
            std::size_t w = 0;
            // view.h perf_coronas_traffic: the traffic's and wrecks' lights kept everywhere too
            auto car_light = [&](CoronaSource c) {
                return perf_coronas_traffic && (c == CoronaSource::kTrafficLight || c == CoronaSource::kCrashedLight);
            };
            for (std::size_t r = 0; r < sl.size() && r < sr.size(); ++r)
                if (sr[r] == CoronaSource::kRaceLight || (cor_cone && cor_in_cone(sl[r].pos) && (++perf_corona_cone_, true)) ||
                    (car_light(sr[r]) && (perf_corona_traffic_ += cor_cone, true))) {
                    sl[w] = sl[r];
                    sr[w] = sr[r];
                    ++w;
                } else if (cor_edge && cor_on_screen(sl[r].pos)) {
                    ++perf_edge_cor_drop_;
                }
            sl.resize(w);
            sr.resize(w);
        }
        b3gfx::TextureId tex[3];
        for (int a = 0; a < 3; ++a) tex[a] = effects.texture(dev, ci.k->texture[a]);
        coronas.draw(dev, cam, corona_arrays, tex, out, &corona_stats, render_aspect);
        // the street lamps' heads (and the billboards' floodlights) as coronas, so the lamps read as lit
        std::vector<CoronaQuad>& quads = scratch_lamps;   // (members: no allocation per frame)
        quads.clear();
        if ((!coronas_cars_only || cor_cone) && (night_on(f) || (tunnel_lights == 1 && day_route))) {   // (not the lamps; by day: TUNNEL LIGHTS' halos; Glow only: the Xbox looks have none)
            night_lamp_coronas(cam, quads, !night_on(f));
            if (cor_cone) {   // the lamps' / boards' halos within the cone only
                std::size_t w = 0;
                for (std::size_t r = 0; r < quads.size(); ++r) {
                    float c[3];
                    for (int k = 0; k < 3; ++k) c[k] = 0.25f * (quads[r].corner[0][k] + quads[r].corner[1][k] + quads[r].corner[2][k] + quads[r].corner[3][k]);
                    if (cor_in_cone(c)) quads[w++] = quads[r];
                    else if (cor_edge && cor_on_screen(c)) ++perf_edge_cor_drop_;
                }
                quads.resize(w);
                perf_corona_cone_ += w;
            }
            if (!quads.empty()) coronas.draw_quads(dev, quads, tex[0], out);
        }
        // rain.h wet_reflection: every light's streak on the wet road (the coronas of array 0: head, tail and brake
        // lights, signals; the lamps' heads and fittings), on the ground the cover grid finds below it
        if (rain_on(f)) {
            std::vector<CoronaQuad>& wet = scratch_wet;
            wet.clear();
            auto reflect = [&](const float* p, const std::uint8_t* rgb, float size, float gain) {
                float gy = 0;
                CoronaQuad q;
                if (!rain_ground(p, gy)) return;
                const float on_road[3] = {p[0], gy + 0.6f, p[2]};   // (a covered road stays dry: no streak)
                if (!rain_sheltered(on_road) && wet_reflection(cam, p, gy, rgb, size, gain, q)) wet.push_back(q);
            };
            for (const CoronaSlot& s : corona_arrays.slot[0]) {
                CoronaQuad cq;
                if (!corona_quad(cam, s, cq, render_aspect)) continue;
                float hs = 0;
                for (int k = 0; k < 3; ++k) hs += (cq.corner[1][k] - cq.corner[0][k]) * (cq.corner[1][k] - cq.corner[0][k]);
                reflect(s.pos, cq.rgb, 0.5f * std::sqrt(hs), night_on(f) ? 0.85f : 0.7f);
            }
            for (const CoronaQuad& lq : quads) {
                float c[3], hs = 0;
                for (int k = 0; k < 3; ++k) {
                    c[k] = 0.25f * (lq.corner[0][k] + lq.corner[1][k] + lq.corner[2][k] + lq.corner[3][k]);
                    hs += (lq.corner[1][k] - lq.corner[0][k]) * (lq.corner[1][k] - lq.corner[0][k]);
                }
                reflect(c, lq.rgb, 0.5f * std::sqrt(hs), 0.8f);
            }
            wet_layer.draw(dev, wet, tex[0], out);
        }
    }
    // rain.h: the falling rain, after the coronas in the same state (the corona texture's soft ends)
    if (rain_on(f) && show_effects && f.fx.effects_on && ci.valid && ci.k) {
        const Camera& cam = corona_view ? *corona_view : f.cam;
        std::vector<CoronaQuad>& quads = scratch_rain;
        float follow[3];   // (an isolated frame: the followed race car's speed along its heading, from its wheels)
        const float fs = follow_speed(f, follow);
        for (float& c : follow) c *= fs;
        rain_layer.build(cam, (double(f.tick) + double(f.alpha)) / 29.97, 1.0f, night_on(f), [this](const float* p) { return rain_sheltered(p); },
                         quads, rain_look, follow);
        rain_layer.draw(dev, quads, effects.texture(dev, ci.k->texture[0]), out);
        // the spray from the wheels (rain.h Spray): the game's tyre smoke texture as mist, graded with the world
        std::vector<CoronaQuad>& mist = scratch_mist;
        spray_layer.build(f.vehicles, cam, (double(f.tick) + double(f.alpha)) / 29.97, night_on(f), [this](const float* p) { return rain_sheltered(p); },
                          mist, spray_look);
        spray_layer.draw(dev, mist, effects.texture(dev, "fxsmoke"), out);
    }
    lap(5);
    rm_view.to(b3rmark::kViewParticles);
    t60_at(7);
    // Sparks: RenderPostFogEffects 0x261E00 draws the six spark arrays after the coronas
    if (show_effects) effects.draw_sparks(dev, f.fx, out, &fx_stats);
    // The crash explosion's full-screen flash: last of the effects drawn before the blue fill and func_00255C90's fades
    if (show_effects) {
        // B3_FLASH_FORCE=<tick> (a proof aid, drawn only): plays the flash as if the crash time had been stamped at
        // that tick (one tick_dt a tick), whatever the game did
        static const long force_tick = std::getenv("B3_FLASH_FORCE") ? std::atol(std::getenv("B3_FLASH_FORCE")) : -1;
        PostIn forced;
        const PostIn* post = &f.post;
        bool crashed = f.blur.crashed;
        if (force_tick >= 0 && long(f.tick) >= force_tick) {
            forced = f.post;
            forced.inputs = forced.has_crash_obj = true;
            forced.flags &= ~0x2000u;
            forced.crash_time = f.fx.now - float(long(f.tick) - force_tick) * f.fx.tick_dt;   // the tick's game step
            post = &forced;
            crashed = true;
        }
        fx_stats.explosion_flash = effects.draw_explosion_flash(dev, f.fx, *post, crashed, corona_view ? *corona_view : f.cam, render_aspect,
                                                                 reduce_flashes, out);
    }
    lap(6);
    rm_view.to(b3rmark::kViewSort);
    t60_at(8);
    if (static_pending) {   // r9B step 3: the worker's static part, put in front of this call's other items
        const std::size_t own = out.size() - out0;   // (static_join may hand static_out_'s storage to `out`)
        b3rmark::M rm_join(b3rmark::kSortJoin);
        static_join(f, game_cull, eye, prep_epoch, out, out0);
        const std::size_t n = out.size() - out0 - own;
        merge0 = static_reuse ? out0 + n : list_cache && world_merge && n > 0 ? out0 + n - 1 : out0;
        // nothing moved (n 0); the joined list's first merges (its static part's last item with the first own items)
        // made on the head's last item
        if (head_ != nullptr) split_cross_ = !static_reuse && list_cache && world_merge && !head_->empty();
    }
    t60_at(9);
    prefetch_load(dev);   // dlworld fix 1: the next queued car models (after this frame's draws)
    if (world_merge) {   // neighbours with the same state as one draw (only among this call's own items)
        b3rmark::M rm_merge(b3rmark::kSortMerge);
        b3gfx::DrawItem* hb = split_cross_ ? &head_->back() : nullptr;   // the joined list's item before merge0
        std::size_t w = merge0;
        for (std::size_t r = merge0; r < out.size(); ++r) {
            if (w > merge0 && hud_mergeable(out[w - 1], out[r])) {
                out[w - 1].index_count += out[r].index_count;
                ++world_merged;
                continue;
            }
            if (w == merge0 && hb != nullptr && hud_mergeable(*hb, out[r])) {
                hb->index_count += out[r].index_count;
                ++world_merged;
                continue;
            }
            if (w != r) out[w] = std::move(out[r]);
            ++w;
        }
        out.resize(w);
    }
    if (split_check_) split_check(out);   // B3_JOIN_CHECK on a split join
    if (head_ != nullptr && join_split_test) {   // B3_JOIN_SPLIT_TEST: the head put in front for a caller without the pair
        out.insert(out.begin(), head_->begin(), head_->end());
        head_ = nullptr;
    }
    if (batch_stats) batch_check(out, out0);
    if (stall_on && dl_stall_k >= 0) {   // the last part's end
        b3live::loop_stall_end(kDlTag[dl_stall_k], kDlWhere[dl_stall_k], dl_stall);
        dl_stall_k = -1;
    }
    if (lfon) {   // the car lists and the static join (both stamps taken, in order: a part not reached adds nothing)
        if (t60p[2] && t60p[3] >= t60p[2]) b3live::loop_phase_add(b3live::kLpCars, t60p[3] - t60p[2]);
        if (t60p[8] && t60p[9] >= t60p[8]) b3live::loop_phase_add(b3live::kLpStatic, t60p[9] - t60p[8]);
        // the other parts (stamp 10 taken here: t60_at(10) below runs only with t60on)
        const std::uint64_t lf10 = b3perf::now_ns();
        auto lf_part = [&t60p, lf10](int ph, int a, int b) {
            const std::uint64_t tb = b == 10 ? lf10 : t60p[b];
            if (t60p[a] && tb >= t60p[a]) b3live::loop_phase_add(ph, tb - t60p[a]);
        };
        lf_part(b3live::kLpDlHead, 0, 1);
        lf_part(b3live::kLpDlEffects, 3, 4);
        lf_part(b3live::kLpDlCrash, 4, 5);
        lf_part(b3live::kLpDlCorona, 6, 7);
        lf_part(b3live::kLpDlSparks, 7, 8);
        lf_part(b3live::kLpDlAfter, 9, 10);
    }
    if (t60on && (reuse || static_pending)) {   // 0 a tick frame (its static part built), 1 in-between (kept)
        t60_at(10);
        const int kd = reuse ? 1 : 0;
        for (int k = 0; k < 10; ++k) t60.part_ns[kd][k] += t60p[k + 1] - t60p[k];
        ++t60.part_n[kd];
        t60.dl_ns[kd] += t60p[10] - t60p[0];
        const std::uint64_t dl_cpu = hud_thread_cpu_ns() - t60c0;
        t60.dl_cpu[kd] += dl_cpu;
        if (t60pt_on) {   // this pass's parts and CPU in its per-pass row (the member, not the local stamps)
            for (int k = 0; k < 10; ++k) this->t60p.part_ns[k] += t60p[k + 1] - t60p[k];
            this->t60p.dl_cpu_ns += dl_cpu;
        }
        if (kd == 0 && t60_slow_ns && t60p[10] - t60p[0] >= t60_slow_ns) {   // B3NATIVE_TICK60_SLOW_MS: a slow tick list
            for (int k = 0; k < 10; ++k) t60.slow_ns[k] += t60p[k + 1] - t60p[k];
            ++t60.slow_n;
            t60.slow_dl += t60p[10] - t60p[0];
            t60.slow_cpu += dl_cpu;
        }
    }
}

// B3_BATCH_STATS=1: the GXM backend's instanced runs (b3gfx/batch.h) over this list, counted and checked at list level
// (every member rebuilt from its run's head + its own record equals it). "[b3view] WP4 batch: ..." every 20 lists.
void View::batch_check(const std::vector<b3gfx::DrawItem>& out, std::size_t out0) {
    std::size_t k = out0;
    while (k < out.size()) {
        std::size_t e = k + 1;
        while (e < out.size() && e - k < 64 && b3gfx::batch::instance_mergeable(out[k], out[e])) ++e;
        if (e - k > 1) {
            ++bst_.runs;
            bst_.in_runs += e - k;
            for (std::size_t j = k + 1; j < e; ++j) bst_.bad += !b3gfx::batch::expands_to(out[k], out[j]);
        }
        bst_.candidates += b3gfx::batch::instance_candidate(out[k]);
        k = e;
    }
    // car neighbours in the same buffers / texture / matrix with another CarParams block, by what differs (the design's
    // car palette needs pairs that differ only on the vertex side: none on the PC bench)
    for (std::size_t j = out0 + 1; j < out.size(); ++j) {
        const auto& a = out[j - 1];
        const auto& b = out[j];
        if (!a.car_ || !b.car_ || a.car_ == b.car_ || a.vertices != b.vertices || a.indices != b.indices || a.texture != b.texture ||
            std::memcmp(a.model, b.model, sizeof a.model) != 0)
            continue;
        ++bst_.car_pairs;
        bst_.car_adj += a.first_index + a.index_count == b.first_index;
        const auto& p = *a.car_;
        const auto& q = *b.car_;
        auto d = [](const float* x, const float* y, std::size_t n) { return std::memcmp(x, y, n * 4) != 0; };
        const bool vtx_only = !d(p.sh, q.sh, 16) && !d(p.light, q.light, 16) && !d(&p.sh_k, &q.sh_k, 1) && !d(p.view_dir, q.view_dir, 3) &&
                              p.alpha_as == q.alpha_as && !d(&p.fade, &q.fade, 1) && !d(&p.fix, &q.fix, 1) && p.env_mode == q.env_mode &&
                              p.env_texture == q.env_texture && p.env_frame_units == q.env_frame_units && !d(&p.reflect, &q.reflect, 1) &&
                              !d(&p.sky_open, &q.sky_open, 1) && p.zones == q.zones && (p.zones <= 0 || !d(&p.zone[0][0], &q.zone[0][0], 128)) &&   // (zones read only while zones > 0)
                              a.blend == b.blend && a.cull == b.cull;
        bst_.car_vtx_only += vtx_only;
        bst_.car_vtx_only_adj += vtx_only && a.first_index + a.index_count == b.first_index;
        bst_.car_d_base += d(p.base, q.base, 4) || d(p.full, q.full, 4);
        bst_.car_d_env += d(p.env_colour, q.env_colour, 4);
        bst_.car_d_frag += p.alpha_as != q.alpha_as || d(&p.fix, &q.fix, 1) || p.env_mode != q.env_mode || d(&p.fade, &q.fade, 1);
        bst_.car_d_blend += p.alpha_as != q.alpha_as || d(&p.fix, &q.fix, 1) || d(&p.fade, &q.fade, 1);
        bst_.car_d_envmode += p.env_mode != q.env_mode;
        bst_.car_d_light += d(p.light, q.light, 16) || d(&p.sh_k, &q.sh_k, 1) || d(p.sh, q.sh, 16);
        bst_.car_d_zone += p.zones != q.zones || (p.zones > 0 && d(&p.zone[0][0], &q.zone[0][0], 128));
    }
    // opaque car runs grouped by merge key (same car: the car-level values in the key; any car: not)
    auto opq = [](const b3gfx::DrawItem& it) {
        if (it.shading != b3gfx::Shading::kCar || !it.car_) return false;
        const auto& c = *it.car_;
        return !c.alpha_as && c.fix == 128.0f && c.fade == 1.0f;
    };
    auto same_key = [](const b3gfx::DrawItem& a, const b3gfx::DrawItem& b, bool car_level) {
        const auto& p = *a.car_;
        const auto& q = *b.car_;
        auto d = [](const void* x, const void* y, std::size_t n) { return std::memcmp(x, y, n) != 0; };
        if (a.vertices != b.vertices || a.indices != b.indices || a.texture != b.texture || a.blend != b.blend || a.cull != b.cull) return false;
        if (p.env_mode != q.env_mode || d(p.env_colour, q.env_colour, 16) || p.env_texture != q.env_texture || p.env_frame_units != q.env_frame_units ||
            d(&p.reflect, &q.reflect, 4) || d(&p.sky_open, &q.sky_open, 4) || p.zones != q.zones || d(&p.zone[0][0], &q.zone[0][0], 4 * 16 * std::size_t(p.zones)))
            return false;
        if (car_level && (d(p.sh, q.sh, 64) || d(p.view_dir, q.view_dir, 12))) return false;
        return true;
    };
    for (std::size_t j = out0; j < out.size(); ++j) bst_.pal_car += out[j].shading == b3gfx::Shading::kCar && out[j].car_;
    for (std::size_t j = out0; j < out.size();) {
        if (!opq(out[j])) { ++j; continue; }
        std::size_t e = j;
        while (e < out.size() && opq(out[e])) ++e;
        ++bst_.pal_segs;
        bst_.pal_opq += e - j;
        for (int x = 0; x < 2; ++x) {
            std::vector<std::size_t> heads;
            for (std::size_t k = j; k < e; ++k) {
                bool hit = false;
                for (std::size_t h : heads) if (same_key(out[h], out[k], x == 0)) { hit = true; break; }
                if (!hit) heads.push_back(k);
            }
            (x == 0 ? bst_.pal_groups : bst_.pal_groups_x) += heads.size();
        }
        for (std::size_t k = j + 1; k < e; ++k) bst_.pal_adj += same_key(out[k - 1], out[k], true);
        for (std::size_t k = j; k < e; ++k)   // what keeps each pair of the run apart (first field that differs)
            for (std::size_t m = k + 1; m < e; ++m) {
                const auto& a = out[k];
                const auto& b = out[m];
                if (same_key(a, b, true)) continue;
                const auto& p = *a.car_;
                const auto& q = *b.car_;
                if (a.texture != b.texture) ++bst_.pal_dtex;
                else if (p.env_mode != q.env_mode || std::memcmp(p.env_colour, q.env_colour, 16) != 0) ++bst_.pal_denv;
                else if (p.zones != q.zones || std::memcmp(&p.zone[0][0], &q.zone[0][0], 64 * std::size_t(p.zones)) != 0) ++bst_.pal_dzone;
                else ++bst_.pal_dother;
            }
        bst_.pal_max = std::max<std::uint64_t>(bst_.pal_max, e - j);
        j = e;
    }
    // neighbouring car items (blended too) with the same key and the same blend inputs: one draw in list order
    for (std::size_t j = out0 + 1; j < out.size(); ++j) {
        const auto& a = out[j - 1];
        const auto& b = out[j];
        if (a.shading != b3gfx::Shading::kCar || b.shading != b3gfx::Shading::kCar || !a.car_ || !b.car_ || opq(a) || opq(b)) continue;
        const auto& p = *a.car_;
        const auto& q = *b.car_;
        bst_.pal_badj += same_key(a, b, true) && p.alpha_as == q.alpha_as && p.fix == q.fix && p.fade == q.fade;
    }
    bst_.items += out.size() - out0;
    if (++bst_.lists % 20 == 0) batch_line();
}

void View::batch_line() const {
    if (!bst_.lists) return;
    const double n = double(bst_.lists);
    std::printf("[b3view] WP4 batch (B3_BATCH_STATS): %llu lists: %.1f items, %.1f instance candidates; %.1f runs of %.1f items a list "
                "(-%.1f draws); %llu members not rebuilt exactly; car pairs %.1f (contiguous %.1f; vertex-side only %.1f, contiguous %.1f; "
                "base/full %.1f, env colour %.1f, fragment %.1f (blend: ALPHA_1 As / FIX / fade %.1f, env mode %.1f), lighting %.1f, zones %.1f)\n",
                (unsigned long long)bst_.lists, double(bst_.items) / n, double(bst_.candidates) / n, double(bst_.runs) / n, double(bst_.in_runs) / n,
                double(bst_.in_runs - bst_.runs) / n, (unsigned long long)bst_.bad, double(bst_.car_pairs) / n, double(bst_.car_adj) / n,
                double(bst_.car_vtx_only) / n, double(bst_.car_vtx_only_adj) / n, double(bst_.car_d_base) / n, double(bst_.car_d_env) / n,
                double(bst_.car_d_frag) / n, double(bst_.car_d_blend) / n, double(bst_.car_d_envmode) / n, double(bst_.car_d_light) / n, double(bst_.car_d_zone) / n);
    std::printf("[b3view] WP-I car groups (B3_BATCH_STATS): a list %.1f car items, %.1f opaque in %.1f runs (longest %llu); merge groups same car "
                "%.1f (-%.1f draws), any car %.1f (-%.1f draws); adjacent same-key pairs %.1f; blended neighbours same key %.1f; "
                "pairs in runs apart by texture %.1f, env %.1f, zones %.1f, other %.1f\n",
                double(bst_.pal_car) / n, double(bst_.pal_opq) / n, double(bst_.pal_segs) / n, (unsigned long long)bst_.pal_max,
                double(bst_.pal_groups) / n, double(bst_.pal_opq - bst_.pal_groups) / n, double(bst_.pal_groups_x) / n,
                double(bst_.pal_opq - bst_.pal_groups_x) / n, double(bst_.pal_adj) / n, double(bst_.pal_badj) / n, double(bst_.pal_dtex) / n,
                double(bst_.pal_denv) / n, double(bst_.pal_dzone) / n, double(bst_.pal_dother) / n);
    std::fflush(stdout);
}

// PC SETTINGS > CAR REFLECTIONS on the draws added since `first`.
void View::apply_car_reflections(std::vector<b3gfx::DrawItem>& out, std::size_t first, float strength) const {
    if (car_reflect == 1) return;
    for (std::size_t k = first; k < out.size(); ++k) {
        b3gfx::CarParams& c = b3view::CarParamsPool::mut(out[k]);   // car_mut()'s result, in place for car_pool's slots
        if (car_reflect == 0) c.env_mode = 0;
        else c.reflect = c.env_texture == b3gfx::kNone ? 0.0f : strength;
    }
}

// the player's paint on a car's draws since `first` (the atlas's: the paint map's modes; the wheels' draws their tint),
// the game's paint `game_paint` where the body is the game's.
void View::paint_car_items(std::vector<b3gfx::DrawItem>& out, std::size_t first, const b3view::CarModel& cm, const PaintMap& pm,
                           const CarPaint& own, int game_paint) const {
    if (cm.scene.textures.empty()) return;
    const b3gfx::TextureId atlas = cm.scene.textures.front();
    float paint[3], paint2[3];
    if (own.custom) b3asset::custom_paint_texel(own.rgb, paint);
    else for (int c = 0; c < 3; ++c) paint[c] = pm.map.main[std::clamp(game_paint, 0, pm.map.palettes - 1)][c];
    if (own.custom && own.second) b3asset::custom_paint_texel(own.rgb2, paint2);
    else std::memcpy(paint2, paint, sizeof paint2);
    float decal[3], wheel[3];   // the decals' and the wheels' colours
    b3asset::custom_paint_texel(own.decal_rgb, decal);
    b3asset::custom_paint_texel(own.wheel_rgb, wheel);
    for (std::size_t k = first; k < out.size(); ++k) {
        if (out[k].texture != atlas) continue;
        b3gfx::CarParams& c = out[k].car_mut();
        c.paint_mode = (own.custom ? 1 : 0) | (own.decals ? 0 : 2) | (own.finish == 1 ? 4 : own.finish == 2 ? 8 : own.finish == 3 ? 12 : 0) |
                       (own.decals && own.decal_custom ? 16 : 0) | (c.wheel && own.wheel_custom ? 32 : 0);
        std::memcpy(c.paint3, decal, sizeof c.paint3);
        std::memcpy(c.paint4, wheel, sizeof c.paint4);
        std::memcpy(c.paint, paint, sizeof c.paint);
        std::memcpy(c.paint2, paint2, sizeof c.paint2);
        c.paint_ref = pm.map.ref_level;
        c.paint_mask = pm.tex;
    }
}

// one car file's picture as the game's car-page thumbnails show a car -- a 3/4 front view from above, on nothing -- in
// the game's paint `paint` and, with `own`, the player's paint layers (the same paint code as the car on the page).
bool View::render_car_picture(b3gfx::Device& dev, int file, int paint, const CarPaint* own, float s, float ox, float oy, int w, int h,
                              std::vector<std::uint8_t>& rgba) {
    PictureJob job;
    return car_picture_begin(dev, file, paint, own, s, ox, oy, w, h, job) && car_picture_take(dev, job, true, rgba) == 1;
}

// a car picture begun (Device::picture_begin, twice: on black and on white); false: none (the paint map still on its
// way, no model)
bool View::car_picture_begin(b3gfx::Device& dev, int file, int paint, const CarPaint* own, float s, float ox, float oy, int w, int h,
                             PictureJob& job) {
    job = PictureJob{};
    if (file < 0 || std::size_t(file) >= cars.size() || w <= 0 || h <= 0) return false;
    const auto t_all = b3live::FastClock::now();
    const PaintMap* pm = own && own->on() ? paint_map(dev, file) : nullptr;
    const double ms_pm = std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t_all).count();
    if (own && own->on() && !pm && paint_maps.count(file) && paint_maps[file].pending) return false;   // the map on its way
    thumb_model_ = true;   // (a model loaded here only: thumb_only_models)
    b3view::CarModel* cm = car_model(dev, file, pm && own->custom ? pm->map.ref : paint, 3);   // (the showroom's detail)
    thumb_model_ = false;
    if (!cm) return false;
    if (!frontend_globals) {
        std::string why;
        if (!b3view::load_car_globals(dev, game, car_globals, &why)) std::fprintf(stderr, "cars: %s (slots 1-4 untextured)\n", why.c_str());
        frontend_globals = true;
    }
    const float yaw = thumb_angles[0] * 3.14159265f / 180.0f, pitch = thumb_angles[1] * 3.14159265f / 180.0f,
                fov = thumb_angles[2] * 3.14159265f / 180.0f;
    // the car about the origin, turned by `yaw`; the camera on the far side of +z, raised by `pitch`, looking at the
    // middle
    const float ca = std::cos(yaw), sa = std::sin(yaw);
    b3view::CarPose pose;
    static const float kSh[9] = {0.3893f, 0.3764f, 0.1550f, -0.0201f, -0.0322f, 0.2018f, 0.1293f, -0.0159f, -0.1250f};   // a studio light
    std::memcpy(pose.sh, kSh, sizeof pose.sh);
    pose.main.r[0][0] = ca; pose.main.r[0][2] = -sa;
    pose.main.r[2][0] = sa; pose.main.r[2][2] = ca;
    pose.body = pose.main;
    const float dist = 10.0f, target[3] = {0.0f, 0.5f, 0.0f};
    const float eye[3] = {target[0], target[1] + std::sin(pitch) * dist, target[2] + std::cos(pitch) * dist};
    float fwd[3] = {target[0] - eye[0], target[1] - eye[1], target[2] - eye[2]};
    const float fl = std::sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    for (float& v : fwd) v /= fl;
    b3gfx::FrameParams fp;
    b3view::frame_params(sky, eye, fwd, false, false, fp);
    car_frame(fp);
    float vm[16], pr[16], vp[16];
    const float up[3] = {0, 1, 0};
    b3gfx::mat4_look(eye, fwd, up, vm);
    b3gfx::mat4_perspective_reverse_z(fov, float(w) / float(h), 0.05f, pr);
    b3gfx::mat4_mul(pr, vm, vp);
    const float fit[16] = {s, 0, 0, 0, 0, s, 0, 0, 0, 0, 1, 0, ox, oy, 0, 1};   // NDC: x' = s x + ox (column-major)
    b3gfx::mat4_mul(fit, vp, fp.view_proj);
    fp.present_scale = 255.0f / 128.0f;
    std::memcpy(fp.sun_colour, car_globals.sun_colour, sizeof fp.sun_colour);
    std::vector<b3gfx::DrawItem> items;
    b3view::add_car_draws(*cm, car_globals, pose, eye, eye, items);
    if (pm && own) paint_car_items(items, 0, *cm, *pm, *own, paint);
    job.w = w;
    job.h = h;
    job.file = file;
    job.begun_tick = hud_tick;
    const auto tb = b3live::FastClock::now();
    fp.clear[0] = fp.clear[1] = fp.clear[2] = 0.0f;
    job.ids[0] = dev.picture_begin(w, h, fp, items);
    const auto tm = b3live::FastClock::now();
    fp.clear[0] = fp.clear[1] = fp.clear[2] = 1.0f;
    job.ids[1] = job.ids[0] ? dev.picture_begin(w, h, fp, items) : 0;
    if (std::getenv("B3_THUMB_LOG"))   // diagnostics
        std::fprintf(stderr, "car thumbnails: %s begun in %.1f ms (paint map %.1f; pictures %.1f + %.1f ms)\n", cars[std::size_t(file)].path.c_str(),
                     std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t_all).count(), ms_pm,
                     std::chrono::duration<double, std::milli>(tm - tb).count(),
                     std::chrono::duration<double, std::milli>(b3live::FastClock::now() - tm).count());
    if (job.ids[0] && job.ids[1]) return true;
    std::vector<std::uint8_t> drop;
    if (job.ids[0]) dev.picture_take(job.ids[0], drop, true);
    job = PictureJob{};
    return false;
}

// a begun car picture once the GPU has drawn it (wait: waited for): 1 `rgba` the picture (its coverage from the two
// backgrounds), 0 not yet, -1 failed (the job ends)
int View::car_picture_take(b3gfx::Device& dev, PictureJob& job, bool wait, std::vector<std::uint8_t>& rgba) {
    if (!wait && job.on() && thumb_job_expired(job.begun_tick, hud_tick)) {   // its fence never passed (a lost device): given up
        for (int k = 0; k < 2; ++k) if (job.ids[k]) dev.picture_drop(job.ids[k]);
        std::fprintf(stderr, "car thumbnails: %s: a picture not done in %llu ticks, given up\n",
                     job.file >= 0 && std::size_t(job.file) < cars.size() ? cars[std::size_t(job.file)].path.c_str() : "?",
                     static_cast<unsigned long long>(kThumbJobTicks));
        job = PictureJob{};
        return -1;
    }
    // B3_THUMB_LOST=1: the window's pictures never come (as on a lost device)
    static const bool lost = [] { const char* e = std::getenv("B3_THUMB_LOST"); return e && e[0] == '1'; }();
    if (lost && !wait) return job.on() ? 0 : -1;
    for (int k = 0; k < 2; ++k) {
        if (!job.ids[k]) continue;
        const int r = dev.picture_take(job.ids[k], job.px[k], wait);
        if (r == 0) continue;
        job.ids[k] = 0;
        if (r < 0) job.failed = true;
    }
    if (job.on()) return 0;
    const std::size_t n = std::size_t(job.w) * std::size_t(job.h);
    const bool ok = !job.failed && n > 0 && job.px[0].size() >= n * 4 && job.px[1].size() >= n * 4;
    static const float gain = [] { const char* e = std::getenv("B3_THUMB_GAIN"); return float(e && *e ? std::atof(e) : 1.3); }();
    if (ok) picture_from_backgrounds(job.px[0].data(), job.px[1].data(), n, gain, rgba);
    job = PictureJob{};
    return ok ? 1 : -1;
}

// the models loaded only for thumbnails given back (their GPU buffers and textures) once no thumbnail of their car is
// drawn in this build or has a picture on its way (scrolled off the carousel, another page)
void View::thumb_models_release(b3gfx::Device& dev) {
    std::set<int> busy = thumb_files_used;
    for (const auto& [k, sl] : hud_thumb_textures) if (sl.job.on()) busy.insert(sl.job.file);
    for (const auto& [f, fit] : thumb_fit) if (fit.job.on()) busy.insert(f);
    for (const PictureJob& j : thumb_orphans) busy.insert(j.file);
    for (auto it = thumb_only_models.begin(); it != thumb_only_models.end();) {
        if (busy.count(std::get<0>(*it))) { ++it; continue; }
        const auto m = car_models.find(*it);
        std::size_t shared = 0;
        if (m != car_models.end() && m->second) {
            std::vector<GpuIds> other_ids;   // every other loaded model, the car globals, the showroom
            {
                for (const auto& [key, cm] : car_models)
                    if (cm && key != *it) {
                        other_ids.emplace_back();
                        other_ids.back().add_items(cm->scene.items);
                        other_ids.back().add_textures(cm->scene.textures);
                    }
                other_ids.emplace_back();
                for (const b3view::CarGlobals* g : {&car_globals, &room.globals}) {
                    for (const b3gfx::TextureId t : g->slot) other_ids.back().add_texture(t);
                    other_ids.back().add_texture(g->env_sky);
                }
                for (const b3view::Scene* sc : {&room.hi, &room.sky}) {
                    other_ids.back().add_items(sc->items);
                    other_ids.back().add_textures(sc->textures);
                }
            }
            GpuIds mine;
            mine.add_items(m->second->scene.items);
            mine.add_textures(m->second->scene.textures);
            std::vector<const GpuIds*> others;
            for (const GpuIds& o : other_ids) others.push_back(&o);
            const GpuIds rel = releasable_ids(mine, others, &shared);
            for (const b3gfx::BufferId b : rel.buffers) dev.release_buffer(b);
            for (const b3gfx::TextureId t : rel.textures) dev.release_texture(t);
            if (shared)   // (never expected: a model's ids are its own; kept rather than released under another's draws)
                std::fprintf(stderr, "car thumbnails: model %s palette %d: %zu GPU ids named elsewhere, kept\n",
                             cars[std::size_t(std::get<0>(*it))].path.c_str(), std::get<1>(*it), shared);
        }
        if (std::getenv("B3_THUMB_LOG"))
            std::fprintf(stderr, "car thumbnails: model %s palette %d released (%zu shared ids kept)\n", cars[std::size_t(std::get<0>(*it))].path.c_str(),
                         std::get<1>(*it), shared);
        if (m != car_models.end()) car_models.erase(m);
        it = thumb_only_models.erase(it);
    }
}

// the cars index of a car-page thumbnail's car ("COMPCAR3" -> PVEH/COMP/CAR3.BGV), -1 none
int View::thumb_file(const std::string& name) {
    if (cars_job) cars_join();
    const auto it = thumb_file_of.find(name);
    if (it != thumb_file_of.end()) return it->second;
    int found = -1;
    if (hud_thumbnail_name(name) && (name.compare(0, 4, "XCUS") == 0 || name.compare(0, 4, "XBET") == 0)) {
        // an extra car's model, its folder's file (the slots as the game numbers them); added to `cars` when scan_cars
        // did not read it (the folder changed since)
        for (const b3native::ExtraCar& c : extra_cars_now().cars) {
            if (c.gtid_name() != name) continue;
            for (std::size_t k = 0; k < cars.size() && found < 0; ++k)
                if (cars[k].path == c.model) found = int(k);
            if (found < 0) {
                CarFile cf;
                cf.path = c.model;
                if (b3asset::read_file(cf.path, cf.bytes) && cf.bytes.size() > 0xE00) {
                    cf.head.assign(cf.bytes.begin(), cf.bytes.begin() + std::min<std::size_t>(cf.bytes.size(), 0x1000));
                    cars.push_back(std::move(cf));
                    found = int(cars.size() - 1);
                }
            }
            break;
        }
    } else if (hud_thumbnail_name(name)) {
        for (const char* ext : {".BGV", ".BTV"}) {   // a race car's, else a traffic vehicle's (carousel_models.h)
            const std::string want = "PVEH/" + name.substr(0, 4) + "/CAR" + name.substr(7) + ext;
            for (std::size_t k = 0; k < cars.size() && found < 0; ++k) {
                std::string p = cars[k].path;
                for (char& c : p) c = c == '\\' ? '/' : char(std::toupper(static_cast<unsigned char>(c)));
                if (p.size() >= want.size() && p.compare(p.size() - want.size(), want.size(), want) == 0) found = int(k);
            }
        }
    }
    return thumb_file_of[name] = found;
}

void View::vehicle_draws(b3gfx::Device& dev, const Camera& cam, const std::vector<Vehicle>& vehicles, const std::vector<Vehicle>& lights,
                         const std::vector<ModelHead>& heads, bool game_cull, const float eye[3], const b3view::CarGlobals& globals,
                         std::vector<b3gfx::DrawItem>& out, bool hide_own, float tail, float crash_far) {
    Camera lod_cam;   // the LOD choice's camera with car_lod60 applied (view.h)
    if (car_lod60 != 1.0f) { lod_cam = cam; lod_cam.lod_scale *= car_lod60; }
    const Camera& lcam = car_lod60 != 1.0f ? lod_cam : cam;
    if (car_lean != 0 && ++car_lean_passes_ % 600 == 0) cut_log(false, 4);
    perf_set_fwd(g17_car_vp_ ? g17_car_vp_ : cull_view_proj, perf_veh_now_vb_, true);   // view.h perf_cone_cos; PERF-EDGE's VBlank
    const bool veh_edge = perf_pop_edge && perf_veh_main_ && perf_fwd().ok;   // view.h perf_pop_edge: the main view only
    const std::uint32_t veh_now = perf_veh_now_vb_;
    if (veh_edge) {
        if (perf_edge_vb0_ == 0) perf_edge_vb0_ = veh_now | 1u;
        perf_edge_vb1_ = veh_now;
    }
    if (perf_veh_main_ && perf_cone_cos <= 1.0f && perf_fwd().ok && (perf_pop_edge || perf_cone_screen > 0.0f) && perf_edge_fov_lines_++ % 3600 == 0) {
        float th = 0.0f, tv = 0.0f, dg = 0.0f;   // the camera's and the matrix's half-FOVs, the cone used
        perf_half_fov(perf_fwd().V, th, tv, dg);
        std::printf("[b3live] PERF-EDGE fov (VBlank %u): camera half_w %.4f half_h %.4f (render aspect %.3f); matrix half-FOV h %.1f v %.1f "
                    "diagonal %.1f deg; cone %.1f deg (B3_PERF_CONE_DEG's %.1f, CONE_SCREEN %.1f)\n", unsigned(veh_now), double(cam.half_w),
                    double(cam.half_h), double(render_aspect), double(std::atan(th) * 57.2957795f), double(std::atan(tv) * 57.2957795f), double(dg),
                    double(std::acos(std::min(1.0f, perf_fwd().cos_eff)) * 57.2957795f), double(std::acos(std::min(1.0f, perf_cone_cos)) * 57.2957795f),
                    double(perf_cone_screen));
        std::fflush(stdout);
    }
    for (const auto& v : vehicles) {
        b3rmark::M rm_car(b3rmark::kCarPose);   // view_cars' parts (B3VITA_RPROF)
        if (v.model < 0 || std::size_t(v.model) >= heads.size()) continue;
        // CB3TrafficSystem::Draw's choice (game_draws): beyond 275 m always; the camera-dependent tests with V. A
        // traffic vehicle not in the player car's list is never drawn, V or not: the list is game state, not the
        // camera.
        if (perf_traffic_far > 0.0f && perf_fwd().ok && v.kind == VehicleKind::kTraffic) {   // the game's own traffic pops
            const bool far = v.cull == Vehicle::kFar || v.cull == Vehicle::kNotListed;
            const auto pf = perf_veh_far_.find(std::uint32_t(v.id));
            if (!far && pf != perf_veh_far_.end() && pf->second) {
                const float p[3] = {v.main.r[3][0], v.main.r[3][1], v.main.r[3][2]};
                if (perf_ahead(p, eye, kPerfSeenCos)) {
                    float d2 = 0.0f;
                    for (int k = 0; k < 3; ++k) d2 += (p[k] - eye[k]) * (p[k] - eye[k]);
                    ++perf_pop_traffic_game_;
                    perf_pop_traffic_game_m_ += double(std::sqrt(d2));
                }
            }
            perf_veh_far_[std::uint32_t(v.id)] = far;
        }
        if (v.cull == Vehicle::kFar || v.cull == Vehicle::kNotListed || (game_cull && v.cull != Vehicle::kDrawn)) continue;
        // RenderRaceCars 0x199A20: the view's own car is not drawn while IsPlayerVisible is false (the look-back
        // camera, whose eye sits inside the car's body). Game state, so with or without V.
        if (hide_own && v.own_hidden) continue;
        // view.h perf_traffic_far: traffic and wrecks beyond this distance from the eye not drawn (drawn only; crashing
        // traffic kept)
        bool veh_ahead = false, veh_seen = false;   // (seen: the fixed measuring cone, whatever the config)
        if (perf_fwd().ok) {
            const float p[3] = {v.main.r[3][0], v.main.r[3][1], v.main.r[3][2]};
            veh_ahead = perf_ahead(p, eye);
            veh_seen = perf_ahead(p, eye, kPerfSeenCos);
            if (perf_hold_vb > 0) {   // view.h perf_hold_vb: the main view's call updates, the others read
                const std::uint32_t id = std::uint32_t(v.id);
                if (veh_ahead && perf_veh_main_) {
                    perf_veh_ahead_vb_[id] = veh_now;
                } else if (!veh_ahead) {
                    const auto hv = perf_veh_ahead_vb_.find(id);
                    veh_ahead = hv != perf_veh_ahead_vb_.end() && veh_now - hv->second < std::uint32_t(perf_hold_vb);
                }
            }
        }
        const float veh_p[3] = {v.main.r[3][0], v.main.r[3][1], v.main.r[3][2]};
        const bool veh_on = veh_edge && perf_pt_on_screen(veh_p, 3.0f);   // on screen (a 3 m margin)
        // view.h crash_side_far; crash_far 0 unless the view car is crashed and the cone is set: moving side traffic
        // beyond crash_far not drawn (race cars, wrecks and crashing traffic kept; the cone untouched)
        if (crash_far > 0.0f && perf_fwd().ok && !veh_ahead && v.kind == VehicleKind::kTraffic && !(v.flags & 4)) {
            float d2 = 0.0f;
            for (int k = 0; k < 3; ++k) d2 += (v.main.r[3][k] - eye[k]) * (v.main.r[3][k] - eye[k]);
            if (d2 > crash_far * crash_far) {
                ++perf_crash_veh_cut_;
                perf_veh_cut_[std::uint32_t(v.id)] = true;   // (a later showing while ahead counts as a pop)
                continue;
            }
        }
        if (perf_traffic_far > 0.0f && v.kind != VehicleKind::kRaceCar && !(v.kind == VehicleKind::kTraffic && (v.flags & 4))) {
            float d2 = 0.0f;
            for (int k = 0; k < 3; ++k) d2 += (v.main.r[3][k] - eye[k]) * (v.main.r[3][k] - eye[k]);
            float lim = veh_ahead ? traffic_far_ahead : perf_traffic_far;
            // view.h perf_traffic_oncoming: a vehicle at the sides facing the eye (its headlights towards it: object
            // +z, the lights' front) keeps the ahead value
            bool oncoming = false;
            if (perf_traffic_oncoming && !veh_ahead) {
                const float e[3] = {eye[0] - v.main.r[3][0], eye[1] - v.main.r[3][1], eye[2] - v.main.r[3][2]};
                const float* z = v.main.r[2];
                const float el = std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]), zl = std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
                oncoming = el > 0.0f && zl > 0.0f && e[0] * z[0] + e[1] * z[1] + e[2] * z[2] >= 0.5f * el * zl;
                if (oncoming) lim = traffic_far_ahead;
                // view.h perf_oncoming_far: the oncoming side body capped (its lights are the corona list's)
                if (oncoming && perf_oncoming_far > 0.0f && (lim <= 0.0f || perf_oncoming_far < lim)) {
                    lim = perf_oncoming_far;
                    if (d2 > lim * lim) ++perf_oncoming_capped_;
                }
            }
            // view.h perf_side_far: moving side traffic (not oncoming, not crashing) at its own distance
            if (perf_side_far > 0.0f && !veh_ahead && !oncoming && v.kind == VehicleKind::kTraffic) {
                if (d2 > perf_side_far * perf_side_far && !(lim > 0.0f && d2 > lim * lim)) ++perf_side_far_cut_;
                lim = perf_side_far;
            }
            if (veh_ahead && traffic_far_core >= 0.0f && perf_core_cos <= 1.0f) {   // view.h perf_core_cos
                const float p[3] = {v.main.r[3][0], v.main.r[3][1], v.main.r[3][2]};
                if (perf_ahead(p, eye, perf_core_cos)) {
                    if (lim > 0.0f && d2 > lim * lim && (traffic_far_core == 0.0f || d2 <= traffic_far_core * traffic_far_core)) ++perf_core_veh_;
                    lim = traffic_far_core;
                }
            }
            bool& was = perf_veh_cut_[std::uint32_t(v.id)];
            if (lim > 0.0f && d2 > lim * lim) {
                ++perf_traffic_cut_;
                was = true;
                if (veh_edge) perf_edge_note(perf_veh_cut_edge_[std::uint32_t(v.id)], false, veh_on, veh_now, 2);
                continue;
            }
            if (veh_edge) perf_edge_note(perf_veh_cut_edge_[std::uint32_t(v.id)], true, veh_on, veh_now, 2);
            if (oncoming && perf_traffic_far > 0.0f && d2 > perf_traffic_far * perf_traffic_far) {   // kept by it
                ++perf_oncoming_kept_;
                perf_oncoming_m_ += double(std::sqrt(d2));
            }
            if (was && veh_seen) {
                ++perf_pop_traffic_;
                perf_pop_traffic_m_ += double(std::sqrt(d2));
            }
            was = false;
        }
        int file = car_file(heads[std::size_t(v.model)]);
        if (file < 0) continue;
        int lod = car_lod >= 0 ? car_lod : game_lod(lcam, v);
        const int lod_game = lod;   // before PERF-DETAIL's scale
        // view.h perf_car_lod_traffic: moving side traffic's own scale
        const bool traffic_lod = perf_car_lod_traffic > 0.0f && !veh_ahead && v.kind == VehicleKind::kTraffic && !(v.flags & 4);
        // view.h perf_car_lod_traffic_ahead: moving traffic inside the cone's own scale
        const bool traffic_lod_ahead = perf_car_lod_traffic_ahead > 0.0f && veh_ahead && v.kind == VehicleKind::kTraffic && !(v.flags & 4);
        if (car_lod < 0 && (perf_car_lod != 1.0f || traffic_lod || traffic_lod_ahead) && lod < (v.kind == VehicleKind::kRaceCar ? 3 : 2)) {   // view.h perf_car_lod
            Camera pc = lcam;
            pc.lod_scale *= traffic_lod_ahead ? perf_car_lod_traffic_ahead
                            : veh_ahead && perf_car_lod_ahead > 0.0f ? perf_car_lod_ahead : traffic_lod ? perf_car_lod_traffic : perf_car_lod;
            const int lo2 = game_lod(pc, v);
            if (lo2 < lod) {
                lod = lo2;
                ++perf_carlod_low_;
                perf_carlod_traffic_low_ += traffic_lod;
                perf_carlod_traffic_ahead_low_ += traffic_lod_ahead;
            }
        }
        if (veh_edge) {   // a model change by PERF-DETAIL's scale alone (the game's own choice unchanged), on screen
            PerfEdge& e = perf_veh_lod_edge_[std::uint32_t(v.id)];
            int& gl = perf_veh_game_lod_[std::uint32_t(v.id)];
            const bool same = e.state >= 0 && gl == lod_game;
            if (same && veh_now - e.last <= 8u && int(e.state) != lod && veh_on) {
                std::atomic<std::uint64_t>* ec = perf_edge_counts() + 9;
                if (lod > int(e.state)) {
                    ec[0].fetch_add(1, std::memory_order_relaxed);
                    if (e.down != 0 && veh_now - e.down <= 120u) ec[2].fetch_add(1, std::memory_order_relaxed);
                } else {
                    ec[1].fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (same && lod < int(e.state)) e.down = veh_now | 1u;
            gl = lod_game;
            e.state = std::int8_t(lod);
            e.last = veh_now;
        }
        // a local player's own paint. A custom colour is drawn over the reference paint's texture (the brightest: the
        // most shading levels; an HD pack's replacement of it too)
        const DrawPaint dp = draw_paint(dev, file, v);
        const CarPaint* own = dp.own;
        const PaintMap* pm = dp.pm;
        b3view::CarModel* cm = car_model(dev, file, dp.paint, lod);
        if (!cm) continue;
        std::optional<b3view::CarPose> fresh;
        if (!car_lean) fresh.emplace();
        b3view::CarPose& p = car_lean ? car_pose_ : *fresh;
        if (car_lean) b3view::pose_reset(p);
        auto write_pose = [&](b3view::CarPose& p, bool g17) -> bool {
        p.main = row(v.main);
        p.body = row(v.body);
        p.parts = v.parts;
        p.nbit = v.nbit;
        p.nwheel = v.nwheel;
        for (int k = 0; k < v.nbit; ++k) { p.bit[k] = row(v.bit[k]); p.bit_state[k] = v.bit_state[k]; }
        for (int k = 0; k < v.nwheel; ++k) { p.wheel[k] = row(v.wheel[k]); p.wheel_speed[k] = v.wheel_speed[k]; }
        p.lit = v.lit;
        if (tail >= 0.0f && v.kind != VehicleKind::kCrashed) { p.tail = tail; p.brake = v.brake; }   // taillights
        p.glass = glass_damage ? v.glass : 0;
        // B3_PAYLOADS=0: not drawn, the renderer before payloads1, for comparisons
        static const bool kPayloads = [] { const char* e = std::getenv("B3_PAYLOADS"); return !(e && e[0] == '0'); }();
        p.npay = kPayloads ? std::min(v.npay, b3view::CarPose::kMaxPayload) : 0;
        // view.h perf_payload_far: a moving traffic vehicle's load drawn only near or inside the cone
        if (p.npay > 0 && perf_payload_far > 0.0f && !veh_ahead && v.kind == VehicleKind::kTraffic && !(v.flags & 4) && !v.pay_released) {
            float pd2 = 0.0f;
            for (int k = 0; k < 3; ++k) pd2 += (v.main.r[3][k] - eye[k]) * (v.main.r[3][k] - eye[k]);
            if (pd2 > perf_payload_far * perf_payload_far) {
                if (g17) {   // (the main pose only, not C1 =2's comparison copy)
                    ++perf_payload_cut_;
                    perf_payload_objs_cut_ += std::uint64_t(p.npay);
                }
                p.npay = 0;
            }
        }
        for (int k = 0; k < p.npay; ++k) {   // (on board: the item's matrix x the interpolated main matrix)
            p.pay[k] = row(v.pay_released ? v.pay[k] : mul(v.pay[k], v.main));
            p.pay_list[k] = v.pay_list[k];
        }
        if (p.npay > 0 && payload_logged.insert(std::uint64_t(v.id) * 2u + (v.pay_released ? 1u : 0u)).second)
            std::fprintf(stderr, "payloads1: vehicle %08X (%s, %s) drawn with %d payload objects (C%d first)%s\n", unsigned(v.id),
                         cars[std::size_t(file)].path.c_str(), v.kind == VehicleKind::kTraffic ? "traffic" : v.kind == VehicleKind::kCrashed ? "crashed" : "race car",
                         p.npay, int(p.pay_list[0]), v.pay_released ? ", released: body parts" : "");
        if (v.kind == VehicleKind::kTraffic)
            b3view::traffic_parts(*cm, v.spin, v.steer, v.spin_axis, v.steer_axis, v.speed, p);
        if (v.zones_valid && deform) {
            p.deformed = v.deformed;
            for (int z = 0; z < 8; ++z) p.zone[z] = row(v.zone[z]);
            for (int k = 0; k < v.nbit; ++k) {
                p.bit_deformed[k] = v.bit_deformed[k];
                for (int z = 0; z < 2; ++z) p.bit_zone[k][z] = row(v.bit_zone[k][z]);
            }
        }
        b3view::car_shading_scales(v.deformed, v.damage, v.exploded, v.explode_time, p.shininess, p.lighting);
        if (g17 && g17_car_vp_ != nullptr && g17_car_out(*cm, p)) return false;   // B3_CAR_FRUSTUM
        std::memcpy(p.sh, v.sh, sizeof p.sh);
        if (v.sh_count < 9) {
            // [G] the capture holds only L00 of traffic / crashed vehicles ([0, 0x60) of their EssentialParams): the
            // nearest race car's coefficients scaled to this L00
            const Vehicle* ref = nullptr;
            float best = 1e30f;
            for (const auto& u : lights) {
                if (u.sh_count < 9 || !(u.sh[0] > 0)) continue;
                float d2 = 0;
                for (int k = 0; k < 3; ++k) d2 += (u.main.r[3][k] - v.main.r[3][k]) * (u.main.r[3][k] - v.main.r[3][k]);
                if (d2 < best) { best = d2; ref = &u; }
            }
            if (ref && v.sh_count >= 1)
                for (int k = 0; k < 9; ++k) p.sh[k] = ref->sh[k] * (v.sh[0] / ref->sh[0]);
        }
        return true;
        };
        if (!write_pose(p, true)) continue;
        // C1 =2: the old way's pose (fresh, every field its default first) for the comparison below
        std::optional<b3view::CarPose> pose_ref;
        if (car_lean == 2) {
            pose_ref.emplace();
            write_pose(*pose_ref, false);
        }
        // traffic-popin (view.h traffic_fade): traffic fades in where it appears, out where it is removed and towards
        // the 275 m cut, as opacity (car.frag: fade < 0)
        const float fade = traffic_fade(v, frame_now, cam.m.r[3]);
        if (!(fade >= 1.0f / 256.0f)) continue;
        // dlworld fix 4: the reflections (apply_car_reflections) and the fade written as the draws' CarParams are made
        b3view::CarDrawExtra extra;
        extra.reflect_mode = car_reflect;
        extra.strength = globals.env_frame_units ? 0.0f : v.kind == VehicleKind::kTraffic ? carlook::current().traffic : 1.0f;
        extra.fade = fade;
        // view.h sixty_patch: an in-between frame's car from the tick frame's draws, given this instant's inputs
        const std::size_t b0 = out.size(), vi = std::size_t(&v - vehicles.data());
        bool patched = false;
        // B3_CARTAB_CHECK: every n-th car made from a table made again by add_car_draws and compared (the tick frames'
        // too)
        auto tab_check = [&](bool kept) {
            if (cartab_check <= 0 || ++cartab_n_ % std::uint64_t(cartab_check) != 0) return;
            cartab_ref_.clear();
            b3view::add_car_draws(*cm, globals, p, eye, cam.lod_pos, cartab_ref_, &car_pool, &extra);
            const std::size_t nref = cartab_ref_.size();
            const bool same = cartab_ref_.size() == out.size() - b0 && b3view::car_draws_same(cartab_ref_.data(), out.data() + b0, cartab_ref_.size());
            ++cartab_checked;
            cartab_bad += !same;
            if (kept) {
                ++cartab_keep_checked;
                cartab_keep_bad += !same;
            }
            cartab_ref_.clear();
            if (!same || cartab_checked % 600 == 1) {
                std::printf("[b3live] WP-LIST cartab check (B3_CARTAB_CHECK %d): %llu cars compared, %llu differ (WP-X tick frames' kept tables %llu, "
                            "%llu differ)%s\n",
                            cartab_check, (unsigned long long)cartab_checked, (unsigned long long)cartab_bad,
                            (unsigned long long)cartab_keep_checked, (unsigned long long)cartab_keep_bad,
                            same ? "" : ": this one DIFFERS (vehicle index, model file below)");
                if (!same) std::printf("[b3live] WP-LIST cartab check: vehicle %zu file %d lod %d%s, %zu draws vs %zu\n", vi, file, lod,
                                       kept ? " (WP-X: a tick frame, the last tick's table)" : "", out.size() - b0, nref);
                std::fflush(stdout);
            }
        };
        const b3view::CarTab* lean_tab = nullptr;   // DT-CUT C1 =2: the table this car's draws came from
        bool lean_skip = false;
        if (cars_mode_ == 2 && !pm) {
            const TickCar* tc = nullptr;
            for (const TickCar& c : tick_cars_.cars)
                if (c.vi == vi) { tc = &c; break; }
            if (tc == nullptr || tc->id != v.id || tc->data != v.data) {
                ++sixty_stats.why_built[0];
            } else if (tc->file != file || tc->paint != int(v.paint) || tc->lod != lod) {
                ++sixty_stats.why_built[1];
            } else if (!sixty_patch) {   // view.h sixty_cartab: the draws made from the tick's table
                rm_car.to(b3rmark::kCarPatch);
                int why = 2;
                patched = tc->tab >= 0 &&
                          b3view::car_draws_from_tab(*cm, globals, p, eye, cam.lod_pos, tick_cars_.tabs[std::size_t(tc->tab)], out, car_pool, extra, &why,
                                                     car_lean != 0);
                if (patched) lean_tab = &tick_cars_.tabs[std::size_t(tc->tab)];
                if (!patched) ++sixty_stats.why_built[why == 1 ? 4 : 2];
                if (patched) tab_check(false);
            } else {
                rm_car.to(b3rmark::kCarPatch);
                out.insert(out.end(), tick_cars_.items.begin() + std::ptrdiff_t(tc->b), tick_cars_.items.begin() + std::ptrdiff_t(tc->e));
                // (B3_SIXTY_PATCH_NOFIX=1, a proof aid: the tick's draws left as they are -- B3_SIXTY_FORCE's check
                // must see it)
                static const bool nofix = std::getenv("B3_SIXTY_PATCH_NOFIX") != nullptr;
                patched = nofix || b3view::patch_car_draws(*cm, p, eye, cam.lod_pos, out.data() + b0, out.size() - b0, car_pool, extra);
                lean_skip = patched;
                if (!patched) {
                    out.resize(b0);
                    ++sixty_stats.why_built[2];
                }
            }
            ++(patched ? sixty_stats.cars_patched : sixty_stats.cars_built);
        }
        rm_car.to(b3rmark::kCarAdd);
        // the tick frame records the walk as the draws are made (no copies)
        b3view::CarTab* rec = nullptr;
        if (cars_mode_ == 1 && !sixty_patch) {
            if (tick_cars_.ntabs == tick_cars_.tabs.size()) tick_cars_.tabs.emplace_back();
            rec = &tick_cars_.tabs[tick_cars_.ntabs];
            if (prev_valid_ && !pm) {   // the last tick's table of this vehicle slot (its own slot's first; else any
                // untaken table of the same model, paint and LOD: a table holds no vehicle
                // state, car_draws_from_tab checks its inputs and the model object)
                TickCar* pc = nullptr;
                bool own = false;
                for (TickCar& c : prev_cars_)
                    if (c.vi == vi) { pc = &c; own = true; break; }
                auto same_model = [&](const TickCar& c) { return c.tab >= 0 && c.file == file && c.paint == int(v.paint) && c.lod == lod; };
                if (pc == nullptr || !same_model(*pc)) {
                    for (TickCar& c : prev_cars_)
                        if (same_model(c)) { pc = &c; break; }
                }
                if (pc == nullptr || (!own && pc->tab < 0)) ++sixty_stats.keep_why[0];
                else if (!same_model(*pc)) ++sixty_stats.keep_why[1];
                else {
                    rm_car.to(b3rmark::kCarPatch);
                    int why = 2;
                    b3view::CarTab& pt = prev_tabs_[std::size_t(pc->tab)];
                    patched = b3view::car_draws_from_tab(*cm, globals, p, eye, cam.lod_pos, pt, out, car_pool, extra, &why, car_lean != 0);
                    if (patched) {
                        std::swap(*rec, pt);   // the table kept for this tick (its vectors' storage traded)
                        lean_tab = rec;
                        pc->tab = -1;
                        tab_check(true);
                    } else ++sixty_stats.keep_why[why == 1 ? 2 : 3];
                    rm_car.to(b3rmark::kCarAdd);
                }
                ++(patched ? sixty_stats.keep_used : sixty_stats.keep_built);
            }
        }
        if (!patched) b3view::add_car_draws(*cm, globals, p, eye, cam.lod_pos, out, &car_pool, &extra, rec);
        if (!patched && pm) paint_car_items(out, b0, *cm, *pm, *own, int(v.paint));   // the atlas's draws take the paint map
        if (replay_tag)   // view.h replay_tag: the parts' vehicle, for the device's replayed in-between frame
            for (std::size_t q = b0; q < out.size(); ++q)
                if (out[q].car_) out[q].car_->rp_vehicle = std::uint16_t(vi + 1);
        if (car_lean != 0) ++car_lean_cars_;
        if (car_lean == 2 && pose_ref && !lean_skip) {   // DT-CUT C1 =2: this car built again the old way
            car_lean_ref_.clear();
            if (lean_tab != nullptr)
                b3view::car_draws_from_tab(*cm, globals, *pose_ref, eye, cam.lod_pos, *lean_tab, car_lean_ref_, car_pool, extra, nullptr, false);
            else
                b3view::add_car_draws(*cm, globals, *pose_ref, eye, cam.lod_pos, car_lean_ref_, &car_pool, &extra);
            if (lean_tab == nullptr && pm) paint_car_items(car_lean_ref_, 0, *cm, *pm, *own, int(v.paint));
            if (replay_tag)
                for (auto& it : car_lean_ref_)
                    if (it.car_) it.car_->rp_vehicle = std::uint16_t(vi + 1);
            const bool same = car_lean_ref_.size() == out.size() - b0 && b3view::car_draws_same_full(car_lean_ref_.data(), out.data() + b0, car_lean_ref_.size());
            ++car_lean_checked_;
            car_lean_bad_ += !same;
            if (!same && car_lean_bad_ <= 8)
                std::printf("[b3live] DT-CUT car lean check (B3NATIVE_CAR_LEAN 2): vehicle %zu (file %d lod %d, %s) differs: %zu draws, the old way %zu\n",
                            vi, file, lod, lean_tab ? "from a table" : "built", out.size() - b0, car_lean_ref_.size());
            car_lean_ref_.clear();
        }
        rm_car.to(b3rmark::kCarRec);
        if (cars_mode_ == 1) {   // the tick frame's draws of this car, kept for its in-between frames
            TickCar c;
            c.vi = vi;
            c.id = v.id;
            c.data = v.data;
            c.file = file;
            c.paint = int(v.paint);
            c.lod = lod;
            if (rec) c.tab = int(tick_cars_.ntabs++);
            else {
                c.b = tick_cars_.items.size();
                tick_cars_.items.insert(tick_cars_.items.end(), out.begin() + std::ptrdiff_t(b0), out.end());
                c.e = tick_cars_.items.size();
            }
            tick_cars_.cars.push_back(c);
        }
    }
}

// ghost.h: the best lap's car at the current lap's time. A race car's parts as RenderVehicle draws an intact one: the
// panels at their file frames on the body, the wheels as recorded
void View::ghost_draws(b3gfx::Device& dev, const Frame& f, const float eye[3], std::vector<b3gfx::DrawItem>& out) {
    if (!ghost || ghost_file < 0 || std::size_t(ghost_file) >= cars.size() || !f.time_attack || f.lap_index < 0 || !f.cam.valid) return;
    ghost::At at;
    if (!ghost::locate(*ghost, f.lap_time, at)) return;
    const ghost::Sample& s0 = ghost->samples[at.i];
    const ghost::Sample& s1 = ghost->samples[std::min(at.i + 1, ghost->samples.size() - 1)];
    Vehicle g;
    g.kind = VehicleKind::kRaceCar;
    g.main = lerp(s0.main, s1.main, at.u);
    g.body = lerp(s0.body, s1.body, at.u);
    // within a few metres of the camera the ghost fades out (the chase camera never sits inside it)
    const float dx = g.main.r[3][0] - f.cam.m.r[3][0], dy = g.main.r[3][1] - f.cam.m.r[3][1], dz = g.main.r[3][2] - f.cam.m.r[3][2];
    const float fade = ghost::kFade * std::clamp((std::sqrt(dx * dx + dy * dy + dz * dz) - 2.0f) / 4.0f, 0.0f, 1.0f);
    if (!(fade > 0.0f)) return;
    const int lod = car_lod >= 0 ? car_lod : game_lod(f.cam, g);
    b3view::CarModel* cm = car_model(dev, ghost_file, ghost->paint, lod);
    if (!cm) return;
    b3view::CarPose p;
    p.main = row(g.main);
    p.body = row(g.body);
    p.parts = true;
    p.nbit = std::min(cm->npanel, 7);
    for (int k = 0; k < p.nbit; ++k) p.bit[k] = b3view::row_mul(cm->panel_frame[k], p.body);   // the file frame x the body
    p.nwheel = std::min(ghost->nwheel, 6);
    for (int k = 0; k < p.nwheel; ++k) {
        p.wheel[k] = row(lerp(s0.wheel[k], s1.wheel[k], at.u));
        p.wheel_speed[k] = s0.wheel_speed + (s1.wheel_speed - s0.wheel_speed) * at.u;
    }
    b3view::car_shading_scales(false, 0.0f, false, 0.0f, p.shininess, p.lighting);
    const Vehicle* light = nullptr;
    float best = 1e30f;
    for (const auto& v : f.vehicles) {
        if (v.kind != VehicleKind::kRaceCar || v.sh_count < 9) continue;
        if (v.id == kPlayerRaceCar) { light = &v; break; }
        float d2 = 0;
        for (int k = 0; k < 3; ++k) d2 += (v.main.r[3][k] - g.main.r[3][k]) * (v.main.r[3][k] - g.main.r[3][k]);
        if (d2 < best) { best = d2; light = &v; }
    }
    if (light) std::memcpy(p.sh, light->sh, sizeof p.sh);
    static const bool debug = std::getenv("B3GHOST_DEBUG") != nullptr;
    if (debug) {   // B3GHOST_DEBUG=1: where the ghost is drawn against the player's car (the time sync's check)
        const Vehicle* pl = nullptr;
        for (const auto& v : f.vehicles) if (v.id == kPlayerRaceCar && v.kind == VehicleKind::kRaceCar) pl = &v;
        float d2 = 0;
        for (int k = 0; k < 3 && pl; ++k) d2 += (pl->main.r[3][k] - g.main.r[3][k]) * (pl->main.r[3][k] - g.main.r[3][k]);
        std::printf("[b3ghost] drawn at lap time %.3f (tick %zu): ghost (%.2f, %.2f, %.2f), player (%.2f, %.2f, %.2f): %.3f m apart, fade %.2f\n",
                    double(f.lap_time), f.tick, double(g.main.r[3][0]), double(g.main.r[3][1]), double(g.main.r[3][2]),
                    pl ? double(pl->main.r[3][0]) : 0.0, pl ? double(pl->main.r[3][1]) : 0.0, pl ? double(pl->main.r[3][2]) : 0.0,
                    pl ? std::sqrt(double(d2)) : -1.0, double(fade));
    }
    const std::size_t first = out.size();
    b3view::add_car_draws(*cm, car_globals, p, eye, f.cam.lod_pos, out, &car_pool);
    apply_car_reflections(out, first, 1.0f);
    for (std::size_t k = first; k < out.size(); ++k) {
        b3gfx::CarParams& c = b3view::CarParamsPool::mut(out[k]);
        c.fade = std::min(c.fade, fade);
    }
}

// Crash-mode game data: CB3GameData::Draw 0x14E8C0 draws pickups and ramps only with a stage logic (D_0051BA88 +0x1B4),
// each pickup unless taken (+0x8), each ramp unless D_00665EA1 [C asm]
void View::crash_draws(const Frame& f, std::vector<b3gfx::DrawItem>& out) const {
    const CrashState& c = f.crash;
    // the start / finish lines and split checkpoints, first in CB3GameData::Draw [C matched 0x14E8C0]
    if (finish_lines && c.valid && c.finish_known)
        for (const auto& l : c.finish) b3view::add_finish_line(crash_scene, l.pos, l.dir, l.half_h, l.half_w, l.texture, l.rgba, out);
    if (!crash_objects) return;
    const auto& stages = crash_scene.stages;
    const int st = c.valid ? stage_by_id(stages, c.stage) : fallback_stage;
    if (st < 0 || std::size_t(st) >= stages.size() || (c.valid && !c.logic)) return;
    if (!c.valid) {   // an older capture: the stage's file content, facing the drawn camera
        b3view::add_crash_stage(crash_scene, st, f.cam.m.r[0], out);
        return;
    }
    // the pickups face player 1's camera manager camera: GtMath's ConvertToMatrix right row of its quaternion
    float right[3];
    quat_right(c.cam_quat, right);
    for (const auto& p : c.pickups) if (!p.taken) b3view::add_crash_pickup(crash_scene, p.pos, p.type, right, out);
    const auto& ramps = crash_scene.ramps[std::size_t(st)];
    if (!c.ramps_off && c.ramps.size() == ramps.size()) out.insert(out.end(), ramps.begin(), ramps.end());
}

// The game camera as a reverse-Z view-projection: eye = pos, forward = at, up = up (right points to screen left in the
// game's frame, so right-handed look-at gives the game's picture unmirrored)
void game_view_proj(const Camera& c, float aspect, float out[16]) {
    float v[16], p[16];
    b3gfx::mat4_look(c.m.r[3], c.m.r[2], c.m.r[1], v);
    b3gfx::mat4_perspective_reverse_z(2.0f * std::atan(c.half_h), aspect, std::max(0.05f, c.znear), p);
    b3gfx::mat4_mul(p, v, out);
}

}  // namespace b3replay

namespace b3replay {

// fe2: one GLOBE event's B3Im3d batches (globe_batches) as 2D-stage items with depth.
namespace {
void globe_items_ref(bool hud_wide, const HudGlobe& g, const std::function<b3gfx::TextureId(std::uint64_t)>& tex, float fw, float fh,
                     int out_w, int out_h, int width, int height, std::vector<b3gfx::Vertex>& vs, std::vector<std::uint32_t>& is,
                     std::vector<b3gfx::DrawItem>& items) {
    constexpr float kGlobeDepth = 1.0e-3f;
    const float sx = 2.0f * fw / float(width), sy = 2.0f * fh / float(height);
    const float hx = out_w > 0 ? 1.0f / float(out_w) : 0.5f * sx, hy = out_h > 0 ? 1.0f / float(out_h) : 0.5f * sy;
    // The camera-space -> 2D map, as a screen matrix (rows 0..2 the basis, row 3 the translation; x / z, y / z in
    // 0..1).
    float V[4][4] = {};
    bool zero = true;
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) zero = zero && g.view[r][c] == 0.0f;
    if (!zero) std::memcpy(V, g.view, sizeof V);
    else if (g.k[0] > 0 && g.k[1] > 0) {
        V[0][0] = -0.5f / g.k[0];
        V[1][1] = -0.5f / g.k[1];
        V[2][0] = 0.5f;
        V[2][1] = 0.5f;
        V[2][2] = 1.0f;
    } else return;
    // camera space -> clip: rows over (p0, p1, p2, 1)
    const float R[4][4] = {{sx * float(width), 0, -fw + hx, 0}, {0, -sy * float(height), fh - hy, 0}, {0, 0, 0, kGlobeDepth}, {0, 0, 1, 0}};
    float strip_model[16];
    for (int r = 0; r < 4; ++r) {
        for (int i = 0; i < 3; ++i) strip_model[i * 4 + r] = R[r][0] * V[i][0] + R[r][1] * V[i][1] + R[r][2] * V[i][2];
        strip_model[12 + r] = R[r][0] * V[3][0] + R[r][1] * V[3][1] + R[r][2] * V[3][2] + R[r][3];
    }
    const float line_model[16] = {sx, 0, 0, 0, 0, -sy, 0, 0, 0, 0, 1, 0, -fw + hx, fh - hy, 0, 1};
    auto rgba = [](const std::uint8_t c[4]) {
        return std::uint32_t(c[0]) | std::uint32_t(c[1]) << 8 | std::uint32_t(c[2]) << 16 | std::uint32_t(c[3]) << 24;
    };
    std::vector<GlobeBatch> batches = globe_batches(g);
    const std::size_t merged_from = items.size();   // only the globe's own items merge
    // the wide layout (hud_wide, a display choice [G]): the globe is not clipped at the 4:3 box, so DrawInvisiblePolys'
    // top and bottom bands (its first two strips, at the window's edges x = +-half_w) reach the output's edges too
    if (hud_wide && fw < 1.0f && batches.size() >= 2)
        for (int k = 0; k < 2; ++k) for (GlobeVertex& v : batches[std::size_t(k)].v) v.pos[0] /= fw;
    for (const GlobeBatch& b : batches) {
        b3gfx::DrawItem it;
        it.overlay = true;
        it.overlay_ztest = true;
        it.overlay_zwrite = b.zwrite;
        it.shading = b3gfx::Shading::kTrack;
        it.track_type = 0;
        it.gs_alpha = 0x44;                     // B3Im3d's ALPHA_1 (blend by As)
        it.textured = b.texture >= 0;
        it.texture = b3gfx::kNone;
        if (b.texture >= 0) {
            it.texture = g.tex_key[b.texture] ? tex(g.tex_key[b.texture]) : b3gfx::kNone;
            if (it.texture == b3gfx::kNone) continue;
            it.repeat_u = it.repeat_v = true;   // CLAMP_1 0 = REPEAT (B3Im3d) [L]; the surface's u runs past 1
        }
        it.first_index = std::uint32_t(is.size());
        if (b.kind == GlobeBatch::kStrip) {
            std::memcpy(it.model, strip_model, sizeof it.model);
            const std::uint32_t base = std::uint32_t(vs.size());
            for (const GlobeVertex& gv : b.v) {
                b3gfx::Vertex v{};
                std::memcpy(v.pos, gv.pos, sizeof v.pos);
                v.uv[0] = gv.uv[0];
                v.uv[1] = gv.uv[1];
                v.rgba = rgba(gv.rgba);
                vs.push_back(v);
            }
            for (std::uint32_t k = 0; k + 2 < std::uint32_t(b.v.size()); ++k) { is.push_back(base + k); is.push_back(base + k + 1); is.push_back(base + k + 2); }
        } else {
            std::memcpy(it.model, line_model, sizeof it.model);
            for (std::size_t k = 0; k + 1 < b.v.size(); k += 2) {
                float X[2], Y[2], D[2];
                bool ok = true;
                for (int e = 0; e < 2; ++e) {
                    const float* w = b.v[k + std::size_t(e)].pos;
                    float p[3];
                    for (int j = 0; j < 3; ++j) p[j] = w[0] * V[0][j] + w[1] * V[1][j] + w[2] * V[2][j] + V[3][j];
                    if (!(p[2] > 1e-6f)) { ok = false; break; }
                    X[e] = float(width) * p[0] / p[2];
                    Y[e] = float(height) * p[1] / p[2];
                    D[e] = kGlobeDepth / p[2];
                }
                if (!ok) continue;
                float nx = Y[0] - Y[1], ny = X[1] - X[0];
                const float l = std::sqrt(nx * nx + ny * ny);
                if (!(l > 0)) continue;
                nx *= 0.5f / l;
                ny *= 0.5f / l;
                const std::uint32_t base = std::uint32_t(vs.size());
                for (int q = 0; q < 4; ++q) {
                    const int e = q >> 1;
                    const float side = (q & 1) ? 1.0f : -1.0f;
                    b3gfx::Vertex v{};
                    v.pos[0] = X[e] + side * nx;
                    v.pos[1] = Y[e] + side * ny;
                    v.pos[2] = D[e];
                    v.rgba = rgba(b.v[k + std::size_t(e)].rgba);
                    vs.push_back(v);
                }
                for (std::uint32_t t : {0u, 1u, 2u, 1u, 3u, 2u}) is.push_back(base + t);
            }
        }
        it.index_count = std::uint32_t(is.size()) - it.first_index;
        if (!it.index_count) continue;
        // consecutive batches of one state share a draw (the meridians, the surface's 65 strips): their indices follow
        // each other, and within one state their order does not change the picture (lines: no Z write, alpha 0x80)
        if (!items.empty() && merged_from <= items.size() - 1) {
            b3gfx::DrawItem& p = items.back();
            if (p.texture == it.texture && p.textured == it.textured && p.overlay_zwrite == it.overlay_zwrite &&
                std::memcmp(p.model, it.model, sizeof it.model) == 0 && p.first_index + p.index_count == it.first_index) {
                p.index_count += it.index_count;
                continue;
            }
        }
        items.push_back(it);
    }
}
}  // namespace

// Switch B3NATIVE_GLOBE_TABLE (read once; default 0: globe_items_ref above, unchanged): =1 globe_items_fast below over
// globe_batches(g, true)
//   - vs / is grown once a call to an upper bound
//   - a strip's vertices written in place
//   - a line endpoint projected once: the last projected position's bits are kept with its X, Y
namespace {

void globe_grow_v(std::vector<b3gfx::Vertex>& v, std::size_t need) {
    if (need > v.capacity()) v.reserve(std::max(need, 2 * v.capacity()));
}
void globe_grow_i(std::vector<std::uint32_t>& v, std::size_t need) {
    if (need > v.capacity()) v.reserve(std::max(need, 2 * v.capacity()));
}

void globe_items_fast(bool hud_wide, const HudGlobe& g, const std::function<b3gfx::TextureId(std::uint64_t)>& tex, float fw, float fh,
                      int out_w, int out_h, int width, int height, std::vector<b3gfx::Vertex>& vs, std::vector<std::uint32_t>& is,
                      std::vector<b3gfx::DrawItem>& items) {
    // ---- as globe_items_ref ----
    constexpr float kGlobeDepth = 1.0e-3f;
    const float sx = 2.0f * fw / float(width), sy = 2.0f * fh / float(height);
    const float hx = out_w > 0 ? 1.0f / float(out_w) : 0.5f * sx, hy = out_h > 0 ? 1.0f / float(out_h) : 0.5f * sy;
    float V[4][4] = {};
    bool zero = true;
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) zero = zero && g.view[r][c] == 0.0f;
    if (!zero) std::memcpy(V, g.view, sizeof V);
    else if (g.k[0] > 0 && g.k[1] > 0) {
        V[0][0] = -0.5f / g.k[0];
        V[1][1] = -0.5f / g.k[1];
        V[2][0] = 0.5f;
        V[2][1] = 0.5f;
        V[2][2] = 1.0f;
    } else return;
    const float R[4][4] = {{sx * float(width), 0, -fw + hx, 0}, {0, -sy * float(height), fh - hy, 0}, {0, 0, 0, kGlobeDepth}, {0, 0, 1, 0}};
    float strip_model[16];
    for (int r = 0; r < 4; ++r) {
        for (int i = 0; i < 3; ++i) strip_model[i * 4 + r] = R[r][0] * V[i][0] + R[r][1] * V[i][1] + R[r][2] * V[i][2];
        strip_model[12 + r] = R[r][0] * V[3][0] + R[r][1] * V[3][1] + R[r][2] * V[3][2] + R[r][3];
    }
    const float line_model[16] = {sx, 0, 0, 0, 0, -sy, 0, 0, 0, 0, 1, 0, -fw + hx, fh - hy, 0, 1};
    auto rgba = [](const std::uint8_t c[4]) {
        return std::uint32_t(c[0]) | std::uint32_t(c[1]) << 8 | std::uint32_t(c[2]) << 16 | std::uint32_t(c[3]) << 24;
    };
    std::vector<GlobeBatch> batches = globe_batches(g, true);
    const std::size_t merged_from = items.size();
    if (hud_wide && fw < 1.0f && batches.size() >= 2)
        for (int k = 0; k < 2; ++k) for (GlobeVertex& v : batches[std::size_t(k)].v) v.pos[0] /= fw;
    // ---- the growth, once: an upper bound (batches skipped for their texture and failed lines counted too) ----
    std::size_t nv = 0, ni = 0;
    for (const GlobeBatch& b : batches) {
        const std::size_t n = b.v.size();
        if (b.kind == GlobeBatch::kStrip) {
            nv += n;
            ni += n > 2 ? 3 * (n - 2) : 0;
        } else {
            nv += (n / 2) * 4;
            ni += (n / 2) * 6;
        }
    }
    globe_grow_v(vs, vs.size() + nv);
    globe_grow_i(is, is.size() + ni);
    // the last projected line endpoint: its position's bits, its projection (or its failed p.z test)
    std::uint32_t mk[3] = {0, 0, 0};
    bool mhave = false, mok = false;
    float mX = 0, mY = 0, mD = 0;
    for (const GlobeBatch& b : batches) {
        b3gfx::DrawItem it;
        it.overlay = true;
        it.overlay_ztest = true;
        it.overlay_zwrite = b.zwrite;
        it.shading = b3gfx::Shading::kTrack;
        it.track_type = 0;
        it.gs_alpha = 0x44;
        it.textured = b.texture >= 0;
        it.texture = b3gfx::kNone;
        if (b.texture >= 0) {
            it.texture = g.tex_key[b.texture] ? tex(g.tex_key[b.texture]) : b3gfx::kNone;
            if (it.texture == b3gfx::kNone) continue;
            it.repeat_u = it.repeat_v = true;
        }
        it.first_index = std::uint32_t(is.size());
        if (b.kind == GlobeBatch::kStrip) {
            std::memcpy(it.model, strip_model, sizeof it.model);
            const std::size_t vbase = vs.size();
            const std::uint32_t base = std::uint32_t(vbase);
            const std::size_t n = b.v.size();
            vs.resize(vbase + n);
            b3gfx::Vertex* const out = vs.data() + vbase;
            for (std::size_t k = 0; k < n; ++k) {
                const GlobeVertex& gv = b.v[k];
                b3gfx::Vertex& v = out[k];
                std::memcpy(v.pos, gv.pos, sizeof v.pos);
                v.uv[0] = gv.uv[0];
                v.uv[1] = gv.uv[1];
                v.rgba = rgba(gv.rgba);
            }
            const std::uint32_t tris = n > 2 ? std::uint32_t(n - 2) : 0u;
            const std::size_t ibase = is.size();
            is.resize(ibase + 3 * std::size_t(tris));
            std::uint32_t* const ip = is.data() + ibase;
            for (std::uint32_t k = 0; k < tris; ++k) {
                ip[3 * k] = base + k;
                ip[3 * k + 1] = base + k + 1;
                ip[3 * k + 2] = base + k + 2;
            }
        } else {
            std::memcpy(it.model, line_model, sizeof it.model);
            for (std::size_t k = 0; k + 1 < b.v.size(); k += 2) {
                float X[2], Y[2], D[2];
                bool ok = true;
                for (int e = 0; e < 2; ++e) {
                    const float* w = b.v[k + std::size_t(e)].pos;
                    std::uint32_t kb[3];
                    std::memcpy(kb, w, sizeof kb);
                    if (!(mhave && kb[0] == mk[0] && kb[1] == mk[1] && kb[2] == mk[2])) {
                        float p[3];
                        for (int j = 0; j < 3; ++j) p[j] = w[0] * V[0][j] + w[1] * V[1][j] + w[2] * V[2][j] + V[3][j];
                        mok = p[2] > 1e-6f;
                        if (mok) {
                            mX = float(width) * p[0] / p[2];
                            mY = float(height) * p[1] / p[2];
                            mD = kGlobeDepth / p[2];
                        }
                        mk[0] = kb[0];
                        mk[1] = kb[1];
                        mk[2] = kb[2];
                        mhave = true;
                    }
                    if (!mok) { ok = false; break; }
                    X[e] = mX;
                    Y[e] = mY;
                    D[e] = mD;
                }
                if (!ok) continue;
                float nx = Y[0] - Y[1], ny = X[1] - X[0];
                const float l = std::sqrt(nx * nx + ny * ny);
                if (!(l > 0)) continue;
                nx *= 0.5f / l;
                ny *= 0.5f / l;
                const std::uint32_t base = std::uint32_t(vs.size());
                for (int q = 0; q < 4; ++q) {
                    const int e = q >> 1;
                    const float side = (q & 1) ? 1.0f : -1.0f;
                    b3gfx::Vertex v{};
                    v.pos[0] = X[e] + side * nx;
                    v.pos[1] = Y[e] + side * ny;
                    v.pos[2] = D[e];
                    v.rgba = rgba(b.v[k + std::size_t(e)].rgba);
                    vs.push_back(v);
                }
                for (std::uint32_t t : {0u, 1u, 2u, 1u, 3u, 2u}) is.push_back(base + t);
            }
        }
        it.index_count = std::uint32_t(is.size()) - it.first_index;
        if (!it.index_count) continue;
        if (!items.empty() && merged_from <= items.size() - 1) {
            b3gfx::DrawItem& p = items.back();
            if (p.texture == it.texture && p.textured == it.textured && p.overlay_zwrite == it.overlay_zwrite &&
                std::memcmp(p.model, it.model, sizeof it.model) == 0 && p.first_index + p.index_count == it.first_index) {
                p.index_count += it.index_count;
                continue;
            }
        }
        items.push_back(it);
    }
}

std::atomic<std::uint64_t> g_globe_check_builds{0}, g_globe_check_bad{0};

// B3_GLOBE_CHECK: the call's appended vertices / indices / items (from v0 / i0 / n0) against the reference's
void globe_check(bool hud_wide, const HudGlobe& g, const std::function<b3gfx::TextureId(std::uint64_t)>& tex, float fw, float fh,
                 int out_w, int out_h, int width, int height, const std::vector<b3gfx::Vertex>& vs, const std::vector<std::uint32_t>& is,
                 const std::vector<b3gfx::DrawItem>& items, std::size_t v0, std::size_t i0, std::size_t n0) {
    thread_local std::vector<b3gfx::Vertex> rv;   // (check only: kept by the thread)
    thread_local std::vector<std::uint32_t> ri;
    thread_local std::vector<b3gfx::DrawItem> rit;
    rv.clear();
    ri.clear();
    rit.clear();
    // the batches alone: globe.cpp's table against the plain point()
    std::size_t bad_b = 0;
    {
        const std::vector<GlobeBatch> a = globe_batches(g, true), r = globe_batches(g, false);
        if (a.size() != r.size()) bad_b = std::max(a.size(), r.size());
        for (std::size_t k = 0; bad_b == 0 && k < a.size(); ++k) {
            const GlobeBatch &x = a[k], &y = r[k];
            bool same = x.kind == y.kind && x.texture == y.texture && x.zwrite == y.zwrite && x.cull == y.cull &&
                        x.antialias == y.antialias && x.v.size() == y.v.size();
            for (std::size_t j = 0; same && j < x.v.size(); ++j) {
                const GlobeVertex &p = x.v[j], &q = y.v[j];
                same = std::memcmp(p.pos, q.pos, sizeof p.pos) == 0 && std::memcmp(p.uv, q.uv, sizeof p.uv) == 0 &&
                       std::memcmp(p.rgba, q.rgba, sizeof p.rgba) == 0;
            }
            if (!same) ++bad_b;
        }
    }
    globe_items_ref(hud_wide, g, tex, fw, fh, out_w, out_h, width, height, rv, ri, rit);
    const std::size_t nv = vs.size() - v0, ni = is.size() - i0, nt = items.size() - n0;
    std::size_t bad_v = nv == rv.size() ? 0 : std::max(nv, rv.size());
    for (std::size_t k = 0; bad_v == 0 && k < nv; ++k)
        if (std::memcmp(&vs[v0 + k], &rv[k], sizeof(b3gfx::Vertex)) != 0) bad_v = k + 1;
    std::size_t bad_i = ni == ri.size() ? 0 : std::max(ni, ri.size());
    for (std::size_t k = 0; bad_i == 0 && k < ni; ++k)
        if (is[i0 + k] != ri[k] + std::uint32_t(v0)) bad_i = k + 1;
    std::size_t bad_t = nt == rit.size() ? 0 : std::max(nt, rit.size());
    for (std::size_t k = 0; bad_t == 0 && k < nt; ++k) {
        const b3gfx::DrawItem &a = items[n0 + k], &b = rit[k];
        const bool same = a.overlay == b.overlay && a.overlay_ztest == b.overlay_ztest && a.overlay_zwrite == b.overlay_zwrite &&
                          a.shading == b.shading && a.track_type == b.track_type && a.gs_alpha == b.gs_alpha &&
                          a.textured == b.textured && a.texture == b.texture && a.repeat_u == b.repeat_u && a.repeat_v == b.repeat_v &&
                          a.first_index == b.first_index + std::uint32_t(i0) && a.index_count == b.index_count &&
                          std::memcmp(a.model, b.model, sizeof a.model) == 0;
        if (!same) bad_t = k + 1;
    }
    const bool differ = bad_b || bad_v || bad_i || bad_t;
    const std::uint64_t n = g_globe_check_builds.fetch_add(1, std::memory_order_relaxed) + 1;
    const std::uint64_t d = differ ? g_globe_check_bad.fetch_add(1, std::memory_order_relaxed) + 1
                                   : g_globe_check_bad.load(std::memory_order_relaxed);
    if (differ && d <= 20)
        std::printf("[b3replay] GLOBE_TABLE check: build %llu differs (batches %zu differ, first vertex %zu, first index %zu, "
                    "first item %zu; table %zu vertices / %zu indices / %zu items, reference %zu / %zu / %zu)\n",
                    static_cast<unsigned long long>(n), bad_b, bad_v, bad_i, bad_t, nv, ni, nt, rv.size(), ri.size(), rit.size());
    if (((n & (n - 1)) == 0 && n <= 4096) || n % 4096 == 0)   // 1, 2, 4 .. 4096, then every 4096 (8192 too)
        std::printf("[b3replay] GLOBE_TABLE check: %llu builds, %llu differ (last: %zu vertices, %zu indices, %zu items)\n",
                    static_cast<unsigned long long>(n), static_cast<unsigned long long>(d), nv, ni, nt);
}

}  // namespace

// MENU-30 G6 (B3NATIVE_GLOBE_FUSE=1, default 0). globe_items_fast's items with globe.cpp's globe_walk instead of
// globe_batches(g, true)
//   - the wide layout's pos[0] /= fw on the first two batches
//   - a line endpoint's projection kept per grid point for the call (stamp table) instead of the last endpoint only
//   - line vertices / indices written through pointers into a resize to the batch's bound
//   - vs / is grown once a call to the globe's largest output (13,182 vertices, 26,538 indices) as globe_grow_*.
namespace {

constexpr std::size_t kGlobeMaxVertices = 12 + 33 * 112 + 17 * 16 + 17 * 256 + 65 * 66 + 16 * 34 + 16;
constexpr std::size_t kGlobeMaxIndices = 3 * 6 + 33 * 168 + 17 * 24 + 17 * 384 + 65 * 192 + 16 * 96 + 4 * 6;

class GlobeFuseSink final : public GlobeSink {
public:
    GlobeFuseSink(bool hud_wide, float fw, const HudGlobe& g, const std::function<b3gfx::TextureId(std::uint64_t)>& tex, int width,
                  int height, std::vector<b3gfx::Vertex>& vs, std::vector<std::uint32_t>& is, std::vector<b3gfx::DrawItem>& items)
        : hud_wide_(hud_wide), fw_(fw), g_(g), tex_(tex), width_(width), height_(height), vs_(vs), is_(is), items_(items),
          merged_from_(items.size()) {}

    float V[4][4] = {};
    float strip_model[16] = {};
    float line_model[16] = {};
    float* proj = nullptr;            // X, Y, D per grid point
    std::uint32_t* proj_stamp = nullptr;
    std::uint8_t* proj_ok = nullptr;
    std::uint32_t stamp = 0;

    void batch(GlobeBatch::Kind kind, int texture, bool zwrite, GlobeVertex* v, const int* grid, std::size_t n) override {
        constexpr float kGlobeDepth = 1.0e-3f;
        const std::size_t bi = nb_++;
        if (hud_wide_ && fw_ < 1.0f && bi < 2)
            for (std::size_t k = 0; k < n; ++k) v[k].pos[0] /= fw_;
        b3gfx::DrawItem it;
        it.overlay = true;
        it.overlay_ztest = true;
        it.overlay_zwrite = zwrite;
        it.shading = b3gfx::Shading::kTrack;
        it.track_type = 0;
        it.gs_alpha = 0x44;
        it.textured = texture >= 0;
        it.texture = b3gfx::kNone;
        if (texture >= 0) {
            it.texture = g_.tex_key[texture] ? tex_(g_.tex_key[texture]) : b3gfx::kNone;
            if (it.texture == b3gfx::kNone) return;
            it.repeat_u = it.repeat_v = true;
        }
        it.first_index = std::uint32_t(is_.size());
        if (kind == GlobeBatch::kStrip) {
            std::memcpy(it.model, strip_model, sizeof it.model);
            const std::size_t vbase = vs_.size();
            const std::uint32_t base = std::uint32_t(vbase);
            vs_.resize(vbase + n);
            b3gfx::Vertex* const out = vs_.data() + vbase;
            for (std::size_t k = 0; k < n; ++k) {
                const GlobeVertex& gv = v[k];
                b3gfx::Vertex& o = out[k];
                std::memcpy(o.pos, gv.pos, sizeof o.pos);
                o.uv[0] = gv.uv[0];
                o.uv[1] = gv.uv[1];
                o.rgba = rgba(gv.rgba);
            }
            const std::uint32_t tris = n > 2 ? std::uint32_t(n - 2) : 0u;
            const std::size_t ibase = is_.size();
            is_.resize(ibase + 3 * std::size_t(tris));
            std::uint32_t* const ip = is_.data() + ibase;
            for (std::uint32_t k = 0; k < tris; ++k) {
                ip[3 * k] = base + k;
                ip[3 * k + 1] = base + k + 1;
                ip[3 * k + 2] = base + k + 2;
            }
        } else {
            std::memcpy(it.model, line_model, sizeof it.model);
            const std::size_t segs = n / 2;
            const std::size_t vbase = vs_.size(), ibase = is_.size();
            vs_.resize(vbase + 4 * segs);
            is_.resize(ibase + 6 * segs);
            b3gfx::Vertex* const vo = vs_.data() + vbase;
            std::uint32_t* const io = is_.data() + ibase;
            std::size_t nvo = 0, nio = 0;
            for (std::size_t k = 0; k + 1 < n; k += 2) {
                float X[2], Y[2], D[2];
                bool ok = true;
                for (int e = 0; e < 2; ++e) {
                    const std::size_t gi = std::size_t(grid[k + std::size_t(e)]);
                    float* const pj = proj + 3 * gi;
                    if (proj_stamp[gi] != stamp) {
                        const float* w = v[k + std::size_t(e)].pos;
                        float p[3];
                        for (int j = 0; j < 3; ++j) p[j] = w[0] * V[0][j] + w[1] * V[1][j] + w[2] * V[2][j] + V[3][j];
                        const bool pok = p[2] > 1e-6f;
                        if (pok) {
                            pj[0] = float(width_) * p[0] / p[2];
                            pj[1] = float(height_) * p[1] / p[2];
                            pj[2] = kGlobeDepth / p[2];
                        }
                        proj_ok[gi] = pok ? 1 : 0;
                        proj_stamp[gi] = stamp;
                    }
                    if (!proj_ok[gi]) { ok = false; break; }
                    X[e] = pj[0];
                    Y[e] = pj[1];
                    D[e] = pj[2];
                }
                if (!ok) continue;
                float nx = Y[0] - Y[1], ny = X[1] - X[0];
                const float l = std::sqrt(nx * nx + ny * ny);
                if (!(l > 0)) continue;
                nx *= 0.5f / l;
                ny *= 0.5f / l;
                const std::uint32_t base = std::uint32_t(vbase + nvo);
                for (int q = 0; q < 4; ++q) {
                    const int e = q >> 1;
                    const float side = (q & 1) ? 1.0f : -1.0f;
                    b3gfx::Vertex t{};
                    t.pos[0] = X[e] + side * nx;
                    t.pos[1] = Y[e] + side * ny;
                    t.pos[2] = D[e];
                    t.rgba = rgba(v[k + std::size_t(e)].rgba);
                    vo[nvo++] = t;
                }
                for (std::uint32_t t : {0u, 1u, 2u, 1u, 3u, 2u}) io[nio++] = base + t;
            }
            vs_.resize(vbase + nvo);
            is_.resize(ibase + nio);
        }
        it.index_count = std::uint32_t(is_.size()) - it.first_index;
        if (!it.index_count) return;
        if (!items_.empty() && merged_from_ <= items_.size() - 1) {
            b3gfx::DrawItem& p = items_.back();
            if (p.texture == it.texture && p.textured == it.textured && p.overlay_zwrite == it.overlay_zwrite &&
                std::memcmp(p.model, it.model, sizeof it.model) == 0 && p.first_index + p.index_count == it.first_index) {
                p.index_count += it.index_count;
                return;
            }
        }
        items_.push_back(it);
    }

private:
    static std::uint32_t rgba(const std::uint8_t c[4]) {
        return std::uint32_t(c[0]) | std::uint32_t(c[1]) << 8 | std::uint32_t(c[2]) << 16 | std::uint32_t(c[3]) << 24;
    }
    bool hud_wide_;
    float fw_;
    const HudGlobe& g_;
    const std::function<b3gfx::TextureId(std::uint64_t)>& tex_;
    int width_, height_;
    std::vector<b3gfx::Vertex>& vs_;
    std::vector<std::uint32_t>& is_;
    std::vector<b3gfx::DrawItem>& items_;
    std::size_t merged_from_;
    std::size_t nb_ = 0;
};

void globe_items_fuse(bool hud_wide, const HudGlobe& g, const std::function<b3gfx::TextureId(std::uint64_t)>& tex, float fw, float fh,
                      int out_w, int out_h, int width, int height, std::vector<b3gfx::Vertex>& vs, std::vector<std::uint32_t>& is,
                      std::vector<b3gfx::DrawItem>& items) {
    // ---- as globe_items_ref ----
    constexpr float kGlobeDepth = 1.0e-3f;
    const float sx = 2.0f * fw / float(width), sy = 2.0f * fh / float(height);
    const float hx = out_w > 0 ? 1.0f / float(out_w) : 0.5f * sx, hy = out_h > 0 ? 1.0f / float(out_h) : 0.5f * sy;
    GlobeFuseSink sink(hud_wide, fw, g, tex, width, height, vs, is, items);
    float (&V)[4][4] = sink.V;
    bool zero = true;
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) zero = zero && g.view[r][c] == 0.0f;
    if (!zero) std::memcpy(V, g.view, sizeof V);
    else if (g.k[0] > 0 && g.k[1] > 0) {
        V[0][0] = -0.5f / g.k[0];
        V[1][1] = -0.5f / g.k[1];
        V[2][0] = 0.5f;
        V[2][1] = 0.5f;
        V[2][2] = 1.0f;
    } else return;
    const float R[4][4] = {{sx * float(width), 0, -fw + hx, 0}, {0, -sy * float(height), fh - hy, 0}, {0, 0, 0, kGlobeDepth}, {0, 0, 1, 0}};
    float* const strip_model = sink.strip_model;
    for (int r = 0; r < 4; ++r) {
        for (int i = 0; i < 3; ++i) strip_model[i * 4 + r] = R[r][0] * V[i][0] + R[r][1] * V[i][1] + R[r][2] * V[i][2];
        strip_model[12 + r] = R[r][0] * V[3][0] + R[r][1] * V[3][1] + R[r][2] * V[3][2] + R[r][3];
    }
    const float line_model[16] = {sx, 0, 0, 0, 0, -sy, 0, 0, 0, 0, 1, 0, -fw + hx, fh - hy, 0, 1};
    std::memcpy(sink.line_model, line_model, sizeof line_model);
    // the per-grid-point projection table (heap once a thread, stamped per call)
    constexpr std::size_t kN = 33 * 65;
    thread_local std::vector<float> pj;
    thread_local std::vector<std::uint32_t> pjs;
    thread_local std::vector<std::uint8_t> pjok;
    thread_local std::uint32_t pj_stamp = 0;
    if (pjs.size() != kN) {
        pj.assign(kN * 3, 0.0f);
        pjs.assign(kN, 0u);
        pjok.assign(kN, 0u);
        pj_stamp = 0;
    }
    if (++pj_stamp == 0) {   // wrapped: every entry stale
        std::fill(pjs.begin(), pjs.end(), 0u);
        pj_stamp = 1;
    }
    sink.proj = pj.data();
    sink.proj_stamp = pjs.data();
    sink.proj_ok = pjok.data();
    sink.stamp = pj_stamp;
    globe_grow_v(vs, vs.size() + kGlobeMaxVertices);
    globe_grow_i(is, is.size() + kGlobeMaxIndices);
    globe_walk(g, sink);
}

std::atomic<std::uint64_t> g_globe_fuse_builds{0}, g_globe_fuse_bad{0};

// B3_GLOBE_FUSE_CHECK: the call's appended vertices / indices / items (from v0 / i0 / n0) against globe_items_fast's
void globe_fuse_check(bool hud_wide, const HudGlobe& g, const std::function<b3gfx::TextureId(std::uint64_t)>& tex, float fw, float fh,
                      int out_w, int out_h, int width, int height, const std::vector<b3gfx::Vertex>& vs,
                      const std::vector<std::uint32_t>& is, const std::vector<b3gfx::DrawItem>& items, std::size_t v0, std::size_t i0,
                      std::size_t n0) {
    thread_local std::vector<b3gfx::Vertex> rv;   // (check only: kept by the thread)
    thread_local std::vector<std::uint32_t> ri;
    thread_local std::vector<b3gfx::DrawItem> rit;
    rv.clear();
    ri.clear();
    rit.clear();
    globe_items_fast(hud_wide, g, tex, fw, fh, out_w, out_h, width, height, rv, ri, rit);
    const std::size_t nv = vs.size() - v0, ni = is.size() - i0, nt = items.size() - n0;
    std::size_t bad_v = nv == rv.size() ? 0 : std::max(nv, rv.size());
    for (std::size_t k = 0; bad_v == 0 && k < nv; ++k)
        if (std::memcmp(&vs[v0 + k], &rv[k], sizeof(b3gfx::Vertex)) != 0) bad_v = k + 1;
    std::size_t bad_i = ni == ri.size() ? 0 : std::max(ni, ri.size());
    for (std::size_t k = 0; bad_i == 0 && k < ni; ++k)
        if (is[i0 + k] != ri[k] + std::uint32_t(v0)) bad_i = k + 1;
    std::size_t bad_t = nt == rit.size() ? 0 : std::max(nt, rit.size());
    for (std::size_t k = 0; bad_t == 0 && k < nt; ++k) {
        const b3gfx::DrawItem &a = items[n0 + k], &b = rit[k];
        const bool same = a.overlay == b.overlay && a.overlay_ztest == b.overlay_ztest && a.overlay_zwrite == b.overlay_zwrite &&
                          a.shading == b.shading && a.track_type == b.track_type && a.gs_alpha == b.gs_alpha &&
                          a.textured == b.textured && a.texture == b.texture && a.repeat_u == b.repeat_u && a.repeat_v == b.repeat_v &&
                          a.first_index == b.first_index + std::uint32_t(i0) && a.index_count == b.index_count &&
                          std::memcmp(a.model, b.model, sizeof a.model) == 0;
        if (!same) bad_t = k + 1;
    }
    const bool differ = bad_v || bad_i || bad_t;
    const std::uint64_t n = g_globe_fuse_builds.fetch_add(1, std::memory_order_relaxed) + 1;
    const std::uint64_t d = differ ? g_globe_fuse_bad.fetch_add(1, std::memory_order_relaxed) + 1
                                   : g_globe_fuse_bad.load(std::memory_order_relaxed);
    if (differ && d <= 20)
        std::printf("[b3replay] MENU-30 G6 GLOBE_FUSE check: build %llu differs (first vertex %zu, first index %zu, first item %zu; "
                    "fused %zu vertices / %zu indices / %zu items, current %zu / %zu / %zu)\n",
                    static_cast<unsigned long long>(n), bad_v, bad_i, bad_t, nv, ni, nt, rv.size(), ri.size(), rit.size());
    if (((n & (n - 1)) == 0 && n <= 4096) || n % 4096 == 0)
        std::printf("[b3replay] MENU-30 G6 GLOBE_FUSE check: %llu builds, %llu differ (last: %zu vertices, %zu indices, %zu items)\n",
                    static_cast<unsigned long long>(n), static_cast<unsigned long long>(d), nv, ni, nt);
}

}  // namespace

void View::globe_items(const HudGlobe& g, const std::function<b3gfx::TextureId(std::uint64_t)>& tex, float fw, float fh, int out_w, int out_h,
                       int width, int height, std::vector<b3gfx::Vertex>& vs, std::vector<std::uint32_t>& is,
                       std::vector<b3gfx::DrawItem>& items) const {
    static const bool table = [] {
        const char* e = std::getenv("B3NATIVE_GLOBE_TABLE");
        const bool on = e && e[0] == '1' && !e[1];
        const char* c = std::getenv("B3_GLOBE_CHECK");
        if (on) std::printf("[b3replay] MENU-30 G4: B3NATIVE_GLOBE_TABLE=1 (globe table + one-pass items)%s\n",
                            c && c[0] == '1' && !c[1] ? ", B3_GLOBE_CHECK=1" : "");
        return on;
    }();
    static const bool check = [] { const char* e = std::getenv("B3_GLOBE_CHECK"); return e && e[0] == '1' && !e[1]; }();
    // B3NATIVE_GLOBE_FUSE=1 (default 0) the fused path above, before GLOBE_TABLE's choice (B3_GLOBE_FUSE_CHECK=1:
    // against globe_items_fast every call)
    static const bool fuse = [] {
        const char* e = std::getenv("B3NATIVE_GLOBE_FUSE");
        const bool on = e && e[0] == '1' && !e[1];
        const char* c = std::getenv("B3_GLOBE_FUSE_CHECK");
        if (on) std::printf("[b3replay] MENU-30 G6: B3NATIVE_GLOBE_FUSE=1 (globe batches written straight into the items)%s\n",
                            c && c[0] == '1' && !c[1] ? ", B3_GLOBE_FUSE_CHECK=1" : "");
        return on;
    }();
    static const bool fuse_check = [] { const char* e = std::getenv("B3_GLOBE_FUSE_CHECK"); return e && e[0] == '1' && !e[1]; }();
    if (fuse) {
        const std::size_t v0 = vs.size(), i0 = is.size(), n0 = items.size();
        globe_items_fuse(hud_wide, g, tex, fw, fh, out_w, out_h, width, height, vs, is, items);
        if (fuse_check) globe_fuse_check(hud_wide, g, tex, fw, fh, out_w, out_h, width, height, vs, is, items, v0, i0, n0);
        return;
    }
    if (!table) {
        globe_items_ref(hud_wide, g, tex, fw, fh, out_w, out_h, width, height, vs, is, items);
        return;
    }
    const std::size_t v0 = vs.size(), i0 = is.size(), n0 = items.size();
    globe_items_fast(hud_wide, g, tex, fw, fh, out_w, out_h, width, height, vs, is, items);
    if (check) globe_check(hud_wide, g, tex, fw, fh, out_w, out_h, width, height, vs, is, items, v0, i0, n0);
}

// fe3: how much a texture changes from one texel column to the next over the columns [u0, u1) and rows [v0, v1) it
// samples (normalised): the 99th percentile of the largest channel change.
static float hud_texture_roughness(const HudTexture& t, float u0, float u1, float v0, float v1, float* mean_out = nullptr) {
    if (!t.ok || t.img_w <= 0 || t.img_h <= 0 || t.rgba.size() < std::size_t(t.img_w) * std::size_t(t.img_h) * 4) return 1e9f;
    auto col = [&](float u, bool end) { const float x = u * float(t.img_w); return std::clamp(int(end ? std::ceil(x - 0.01f) - 1 : std::floor(x + 0.01f)), 0, t.img_w - 1); };
    auto row = [&](float v, bool end) { const float y = v * float(t.img_h); return std::clamp(int(end ? std::ceil(y - 0.01f) - 1 : std::floor(y + 0.01f)), 0, t.img_h - 1); };
    const int c0 = col(std::min(u0, u1), false), c1 = std::max(c0, col(std::max(u0, u1), true));
    const int r0 = row(std::min(v0, v1), false), r1 = std::max(r0, row(std::max(v0, v1), true));
    const int sx = t.w > 0 && t.img_w > t.w ? std::max(1, t.img_w / t.w) : 1, sy = t.h > 0 && t.img_h > t.h ? std::max(1, t.img_h / t.h) : 1;
    std::uint32_t hist[256] = {};
    std::size_t n = 0;
    double sum = 0.0;
    for (int y = r0; y <= r1; y += sy)
        for (int x = c0 + sx; x <= c1; x += sx) {
            const std::uint8_t* a = t.rgba.data() + 4 * (std::size_t(y) * std::size_t(t.img_w) + std::size_t(x - sx));
            const std::uint8_t* b = a + 4 * std::size_t(sx);
            int m = 0;
            for (int k = 0; k < 4; ++k) m = std::max(m, std::abs(int(b[k]) - int(a[k])));
            ++hist[m];
            sum += m;
            ++n;
        }
    if (mean_out) *mean_out = n ? float(sum / double(n)) : 0.0f;
    if (n == 0) return 0.0f;
    // the 99th percentile of the largest channel change between neighbouring columns
    std::size_t acc = 0;
    for (int m = 0; m < 256; ++m) { acc += hist[m]; if (acc * 100 >= n * 99) return float(m); }
    return 255.0f;
}
// CB3StylisedText2dObject::_RenderNormal (the race's stylised message texts, "Get Ready!" ...) [decomp names]
constexpr std::uint32_t kStylisedTextRender = 0x003CFE40U;
// fe3: the side fill's brightness at the backdrop's edge and at the window's edge (x the backdrop's vertex colour)
constexpr float kFillInner = 0.8f, kFillOuter = 0.35f, kFillDepth = 96.0f;

// a HUD texture on the device: its picture (rgba, img_w x img_h), made over by `make` when given (rgba, w, h -> the
// pixels, their ow x oh)
using HudMake = std::function<std::vector<std::uint8_t>(const std::uint8_t*, int, int, int&, int&)>;
static b3gfx::TextureId hud_tex_upload(b3gfx::Device& dev, const HudTexture& t, const HudMake& make = {}) {
    std::vector<std::uint8_t> keep[2];
    const auto level = [&](const std::uint8_t* px, int w, int h, std::vector<std::uint8_t>& k) {
        if (!make) return b3gfx::TextureLevel{w, h, px};
        int ow = w, oh = h;
        k = make(px, w, h, ow, oh);
        return b3gfx::TextureLevel{ow, oh, k.data()};
    };
    const b3gfx::TextureLevel hd = level(t.rgba.data(), t.img_w, t.img_h, keep[0]);
    std::vector<b3gfx::TextureLevel> original;
    if (!t.original.empty() && t.original.size() == std::size_t(t.w) * std::size_t(t.h) * 4)
        original.push_back(level(t.original.data(), t.w, t.h, keep[1]));
    return dev.create_texture_hd({hd}, original);
}

// B3NATIVE_FILL_FAST, default 1; 0 = the box loop before: fill_blur's 8 x 8 box sums row by row.
static bool fill_fast() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_FILL_FAST"); return !(e && *e == '0'); }();
    return on;
}
static void fill_box_old(const std::uint8_t* rgba, int w, int h, int ow, int oh, std::vector<float>& a) {
    for (int y = 0; y < oh; ++y)
        for (int x = 0; x < ow; ++x) {
            const int x0 = x * w / ow, x1 = std::max(x0 + 1, (x + 1) * w / ow), y0 = y * h / oh, y1 = std::max(y0 + 1, (y + 1) * h / oh);
            // integer sums (exact, as the float sums of these few bytes were), converted once
            std::uint32_t acc[4] = {0, 0, 0, 0};
            for (int yy = y0; yy < y1; ++yy) {
                const std::uint8_t* row = rgba + 4 * (std::size_t(yy) * std::size_t(w) + std::size_t(x0));
                for (int xx = x0; xx < x1; ++xx, row += 4)
                    for (int k = 0; k < 4; ++k) acc[k] += row[k];
            }
            const float n = float((x1 - x0) * (y1 - y0));
            for (int k = 0; k < 4; ++k) a[4 * (std::size_t(y) * std::size_t(ow) + std::size_t(x)) + std::size_t(k)] = float(acc[k]) / n;
        }
}
static void fill_box_fast(const std::uint8_t* rgba, int w, int h, int ow, int oh, std::vector<float>& a) {
    const std::size_t nw = static_cast<std::size_t>(ow);
    std::vector<int> bx0(nw), bx1(nw);
    int run = 1;
    for (int x = 0; x < ow; ++x) {
        bx0[std::size_t(x)] = x * w / ow;
        bx1[std::size_t(x)] = std::max(bx0[std::size_t(x)] + 1, (x + 1) * w / ow);
        run = std::max(run, bx1[std::size_t(x)] - bx0[std::size_t(x)]);
    }
    std::vector<std::uint32_t> lo(nw), hi(nw), acc(nw * 4);
    for (int y = 0; y < oh; ++y) {
        const int y0 = y * h / oh, y1 = std::max(y0 + 1, (y + 1) * h / oh);
        std::fill(acc.begin(), acc.end(), 0u);
        // the lanes summed over the whole band when a box fits a lane, else row by row (a row's run fits when run <=
        // 257)
        const int rows = run * (y1 - y0) <= 257 ? (y1 - y0) : (run <= 257 ? 1 : 0);
        if (rows == 0) {   // boxes wider than 257 pixels: byte sums (never at the movies' sizes)
            for (int x = 0; x < ow; ++x) {
                std::uint32_t* s = &acc[4 * std::size_t(x)];
                for (int yy = y0; yy < y1; ++yy) {
                    const std::uint8_t* row = rgba + 4 * (std::size_t(yy) * std::size_t(w) + std::size_t(bx0[std::size_t(x)]));
                    for (int xx = bx0[std::size_t(x)]; xx < bx1[std::size_t(x)]; ++xx, row += 4)
                        for (int k = 0; k < 4; ++k) s[k] += row[k];
                }
            }
        } else {
            int yy = y0;
            while (yy < y1) {
                const int ye = std::min(y1, yy + rows);
                std::fill(lo.begin(), lo.end(), 0u);
                std::fill(hi.begin(), hi.end(), 0u);
                for (; yy < ye; ++yy) {
                    const std::uint8_t* row = rgba + 4 * std::size_t(yy) * std::size_t(w);
                    for (int x = 0; x < ow; ++x) {
                        std::uint32_t l = 0, g = 0;
                        const std::uint8_t* p = row + 4 * std::size_t(bx0[std::size_t(x)]);
                        for (int xx = bx0[std::size_t(x)]; xx < bx1[std::size_t(x)]; ++xx, p += 4) {
                            std::uint32_t v;
                            std::memcpy(&v, p, 4);   // (little-endian: byte 0 = R in bits 0-7, as on the Vita and the PC)
                            l += v & 0x00FF00FFu;          // R (bits 0-15), B (16-31)
                            g += (v >> 8) & 0x00FF00FFu;   // G, A
                        }
                        lo[std::size_t(x)] += l;
                        hi[std::size_t(x)] += g;
                    }
                }
                for (int x = 0; x < ow; ++x) {
                    std::uint32_t* s = &acc[4 * std::size_t(x)];
                    s[0] += lo[std::size_t(x)] & 0xFFFFu;
                    s[1] += hi[std::size_t(x)] & 0xFFFFu;
                    s[2] += lo[std::size_t(x)] >> 16;
                    s[3] += hi[std::size_t(x)] >> 16;
                }
            }
        }
        for (int x = 0; x < ow; ++x) {
            const float n = float((bx1[std::size_t(x)] - bx0[std::size_t(x)]) * (y1 - y0));
            for (int k = 0; k < 4; ++k)
                a[4 * (std::size_t(y) * nw + std::size_t(x)) + std::size_t(k)] = float(acc[4 * std::size_t(x) + std::size_t(k)]) / n;
        }
    }
}

// the same texels either way
static void movie_texture(b3gfx::Device& dev, b3gfx::TextureId& id, const HudPicture& p) {
    // B3NATIVE_MOVIE_GPUCSC: the worker's planes, converted by the device (on the GPU; else on the CPU)
    if (p.ext && p.ext->planes()) {
        if (p.ext->planes_w() != p.w || p.ext->planes_h() != p.h) return;
        if (p.ext->gpu_ready()) dev.update_texture_yuv(id, p.w, p.h, p.ext->data(), p.ext);
        else {   // (not cleaned: the GPU may not see the bytes; the same conversion here)
            std::vector<std::uint8_t> rgba(std::size_t(p.w) * std::size_t(p.h) * 4u);
            b3host::movie_csc_ref(p.ext->data(), p.w, p.h, rgba.data());
            dev.update_texture(id, p.w, p.h, rgba.data());
        }
        return;
    }
    if (p.ext && p.ext->gpu_ready() && p.ext->size() >= std::size_t(p.w) * std::size_t(p.h) * 4u)
        dev.update_texture_ref(id, p.w, p.h, p.ext->data(), p.ext, 0xFF);
    else
        dev.update_texture(id, p.w, p.h, p.px());
}

// fe3: a small, soft copy of an image for the side fill: an 8 x 8 box average, then two [1 2 1] passes each way
static std::vector<std::uint8_t> fill_blur_float(const std::uint8_t* rgba, int w, int h, int& ow, int& oh);
// B3NATIVE_FILL_INT, default 1; 0: the float code always: sizes that are multiples of 8 (every movie, most stills)
// through b3host/movie_fill.h's integer form, which is exact there (the header says why)
static bool fill_int() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_FILL_INT"); return !(e && *e == '0'); }();
    return on;
}
static bool fill_check() {
    static const bool on = [] { const char* e = std::getenv("B3_FILL_CHECK"); return e && *e && *e != '0'; }();
    return on;
}
static void fill_check_note(bool same, const char* what) {
    static std::atomic<std::uint64_t> n_checked{0}, n_differ{0};
    const std::uint64_t k = ++n_checked, d = same ? n_differ.load() : ++n_differ;
    if (!same || k % 300 == 0) {
        std::printf("[b3live] FE-8 fill check (B3_FILL_CHECK): %llu side fills compared with the float code (last: %s), %llu differ%s\n",
                    (unsigned long long)k, what, (unsigned long long)d, same ? "" : " (this one)");
        std::fflush(stdout);
    }
}
static std::vector<std::uint8_t> fill_blur(const std::uint8_t* rgba, int w, int h, int& ow, int& oh) {
    if (fill_int() && b3host::movie_fill::exact_int(w, h)) {
        ow = w / 8;
        oh = h / 8;
        std::vector<std::uint8_t> out(std::size_t(ow) * std::size_t(oh) * 4u);
        b3host::movie_fill::make(rgba, w, h, out.data());
        if (fill_check()) {
            int fw = 0, fh = 0;
            const std::vector<std::uint8_t> f = fill_blur_float(rgba, w, h, fw, fh);
            fill_check_note(fw == ow && fh == oh && f == out, "integer");
        }
        return out;
    }
    return fill_blur_float(rgba, w, h, ow, oh);
}
// a movie picture's side fill texture: the worker's (B3NATIVE_MOVIE_FILL: made with the picture, after its image) when
// it is there, referenced in place with the image when that is cleaned (B3NATIVE_MOVIE_ZEROCOPY)
static const std::uint8_t* movie_fill_of(const HudPicture& p, int& bw, int& bh) {
    if (!p.ext || !p.ext->fill_ready() || !b3host::movie_fill::exact_int(p.w, p.h) || p.ext->fill_w() != p.w / 8 ||
        p.ext->fill_h() != p.h / 8 || p.ext->size() != std::size_t(p.w) * std::size_t(p.h) * 4u)
        return nullptr;
    bw = p.ext->fill_w();
    bh = p.ext->fill_h();
    return p.ext->fill_data();
}
static void movie_fill_texture(b3gfx::Device& dev, b3gfx::TextureId& id, const HudPicture& p) {
    int bw = 0, bh = 0;
    if (const std::uint8_t* f = movie_fill_of(p, bw, bh)) {
        if (fill_check()) {
            int fw = 0, fh = 0;
            const std::vector<std::uint8_t> r = fill_blur_float(p.px(), p.w, p.h, fw, fh);
            fill_check_note(fw == bw && fh == bh && std::memcmp(r.data(), f, r.size()) == 0, "the movie worker's");
        }
        if (p.ext->gpu_ready()) dev.update_texture_ref(id, bw, bh, f, p.ext, p.ext->fill_amin());
        else dev.update_texture(id, bw, bh, f);
        return;
    }
    const std::vector<std::uint8_t> px = fill_blur(p.px(), p.w, p.h, bw, bh);
    dev.update_texture(id, bw, bh, px.data());
}
static std::vector<std::uint8_t> fill_blur_float(const std::uint8_t* rgba, int w, int h, int& ow, int& oh) {
    ow = std::max(4, w / 8);
    oh = std::max(4, h / 8);
    std::vector<float> a(std::size_t(ow) * std::size_t(oh) * 4, 0.0f), b(a.size());
    if (fill_fast()) {
        fill_box_fast(rgba, w, h, ow, oh, a);
        static const bool check = [] { const char* e = std::getenv("B3_FILL_CHECK"); return e && *e && *e != '0'; }();
        if (check) {   // the old loop's sums, compared bit for bit
            static std::atomic<std::uint64_t> n_checked{0}, n_differ{0};
            std::vector<float> c(a.size(), 0.0f);
            fill_box_old(rgba, w, h, ow, oh, c);
            const bool same = std::memcmp(a.data(), c.data(), a.size() * sizeof(float)) == 0;
            const std::uint64_t k = ++n_checked, d = same ? n_differ.load() : ++n_differ;
            if (!same || k % 300 == 0) {
                std::printf("[b3live] FE-4 fill check (B3_FILL_CHECK): %llu blurs compared (last %dx%d), %llu differ%s\n", (unsigned long long)k, w,
                            h, (unsigned long long)d, same ? "" : " (this one)");
                std::fflush(stdout);
            }
        }
    } else {
        fill_box_old(rgba, w, h, ow, oh, a);
    }
    for (int pass = 0; pass < 4; ++pass) {
        const bool horiz = (pass & 1) == 0;
        for (int y = 0; y < oh; ++y)
            for (int x = 0; x < ow; ++x) {
                const int xm = horiz ? std::max(0, x - 1) : x, xp = horiz ? std::min(ow - 1, x + 1) : x;
                const int ym = horiz ? y : std::max(0, y - 1), yp = horiz ? y : std::min(oh - 1, y + 1);
                for (int k = 0; k < 4; ++k)
                    b[4 * (std::size_t(y) * std::size_t(ow) + std::size_t(x)) + std::size_t(k)] =
                        0.25f * a[4 * (std::size_t(ym) * std::size_t(ow) + std::size_t(xm)) + std::size_t(k)] +
                        0.5f * a[4 * (std::size_t(y) * std::size_t(ow) + std::size_t(x)) + std::size_t(k)] +
                        0.25f * a[4 * (std::size_t(yp) * std::size_t(ow) + std::size_t(xp)) + std::size_t(k)];
            }
        std::swap(a, b);
    }
    std::vector<std::uint8_t> out(a.size());
    for (std::size_t i = 0; i < a.size(); ++i) out[i] = std::uint8_t(std::clamp(a[i] + 0.5f, 0.0f, 255.0f));
    return out;
}

// a11y.h: what SCREEN FLASHES looks at in one 2D draw (its screen share, how light it draws, its blend)
a11y::FlashDraw View::hud_flash_draw(const HudFrame& hud, const HudDraw& d, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                                     std::string* name) {
    a11y::FlashDraw fd;
    float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
    float vmax = 0, vmin = 0, amax = 0;
    for (const HudVertex& hv : d.tri) {
        x0 = std::min(x0, hv.x); x1 = std::max(x1, hv.x); y0 = std::min(y0, hv.y); y1 = std::max(y1, hv.y);
        const std::uint8_t* vc = d.tfx_decal && d.texture != 0 ? nullptr : hv.rgba;   // DECAL: the texture as it is
        vmax += vc ? float(std::max({vc[0], vc[1], vc[2]})) : 128.0f;
        vmin += vc ? float(std::min({vc[0], vc[1], vc[2]})) : 128.0f;
        amax = std::max(amax, vc ? float(vc[3]) : 128.0f);
    }
    if (!d.tri.empty()) { vmax /= float(d.tri.size()); vmin /= float(d.tri.size()); }
    const float right = float(hud.width), bottom = float(hud.height);
    x0 = std::max({x0, 0.0f, float(d.scissor[0])}); x1 = std::min({x1, right, float(d.scissor[2] + 1)});
    y0 = std::max({y0, 0.0f, float(d.scissor[1])}); y1 = std::min({y1, bottom, float(d.scissor[3] + 1)});
    fd.coverage = x1 > x0 && y1 > y0 && right > 0 && bottom > 0 ? (x1 - x0) * (y1 - y0) / (right * bottom) : 0.0f;
    float tlight = 1.0f;
    if (d.texture != 0) {
        const auto t = textures.find(d.texture);
        if (t != textures.end()) {
            if (name) *name = t->second->name;
            auto lt = hud_texture_light.find(d.texture);
            if (lt == hud_texture_light.end()) {   // its mean colour (the brightest channel), by coverage
                double sum = 0, wsum = 0;
                const std::vector<std::uint8_t>& px = t->second->rgba;
                for (std::size_t k = 0; k + 3 < px.size(); k += 4) {
                    const double w = double(px[k + 3]) / 255.0;
                    sum += w * double(std::max({px[k], px[k + 1], px[k + 2]}));
                    wsum += w;
                }
                lt = hud_texture_light.emplace(d.texture, wsum > 0 ? float(sum / wsum / 128.0) : 0.0f).first;
            }
            tlight = lt->second;
        }
    }
    fd.light = std::min(1.0f, vmax / 128.0f * tlight);   // Cv = Ct Cf >> 7 (untextured: Cf; 0x80 = the 2D's white)
    fd.white = std::min(1.0f, vmin / 128.0f * tlight);
    fd.alpha = amax / 128.0f;
    fd.gs_alpha = d.alpha;
    fd.blend = d.abe;
    fd.textured = d.texture != 0;
    return fd;
}

namespace {
// B3NATIVE_HUD_FASTLOOP=2, the default: WP-U's fast loop per draw kind (textured / shifted / pieces as template
// arguments: no per-vertex tests of them)
struct HudFastIn {
    const HudVertex* tv;
    std::size_t n;
    bool vertexwise, decal;
    float ext, right, height, dlo, dhi, shift;
    int side;
    float sx, sy, fw, fh;
    std::size_t per;
    std::uint32_t vbase;
};
template <bool kTex, bool kShift, bool kPieces>
static void hud_fast2(const HudFastIn& p, b3gfx::Vertex* const out, std::uint32_t* const oi, ScreenBox* const pcb) {
    const HudVertex* const tv = p.tv;
    const std::size_t n = p.n;
    const bool vertexwise = p.vertexwise;
    const float ext = p.ext, right = p.right, height = p.height, shift = p.shift;
    const int side = p.side;
    const float sx = p.sx, sy = p.sy, fw = p.fw, fh = p.fh;
    const std::size_t per = p.per;
    const std::uint32_t vbase = p.vbase;
    const bool decal = p.decal;
    const float dx0 = side != 0 ? float(side) * ext : shift;   // (the loop's first value of dx)
    // untextured: lo / hi are the draw's (dlo / dhi) for every vertex
    const bool utl = std::fabs(p.dlo) < 0.5f, utr = std::fabs(p.dhi - right) < 0.5f;
    std::size_t piece = 0, in_piece = 0;
    ScreenBox box;
    if (kPieces && n) box = pcb[0];
    for (std::size_t t0 = 0; t0 < n; t0 += 3) {
        const std::size_t te = t0 + 3 < n ? t0 + 3 : n;
        // the triangle's shift (the plain loop's ext > 0 textured case, made at its first vertex)
        bool tri_ok = false, tl = false, tr = false;
        float tdx = dx0;
        if (kShift && kTex) {
            tri_ok = true;
            for (std::size_t k = t0; k < te; ++k) tri_ok = tri_ok && !std::isnan(tv[k].x);
            if (tri_ok) {
                float lo = tv[t0].x, hi = tv[t0].x;
                for (std::size_t k = t0 + 1; k < te; ++k) {
                    lo = std::min(lo, tv[k].x);
                    hi = std::max(hi, tv[k].x);
                }
                tl = std::fabs(lo) < 0.5f;
                tr = std::fabs(hi - right) < 0.5f;
                if (!(tl && tr)) tdx = tl ? -ext : tr ? ext : dx0;
            }
        }
        for (std::size_t vi = t0; vi < te; ++vi) {
            const HudVertex& hv = tv[vi];
            float px = hv.x, py = hv.y;
            if (kShift) {
                float dx = dx0;
                if (kTex) {
                    bool l = tl, r = tr;
                    if (!tri_ok) {   // a NaN x in the triangle: the plain loop's per-vertex extent
                        float lo = hv.x, hi = hv.x;
                        for (std::size_t k = t0; k < te; ++k) { lo = std::min(lo, tv[k].x); hi = std::max(hi, tv[k].x); }
                        l = std::fabs(lo) < 0.5f;
                        r = std::fabs(hi - right) < 0.5f;
                    }
                    if (vertexwise)
                        dx = std::fabs(hv.x) < 0.5f ? -ext : std::fabs(hv.x - right) < 0.5f ? ext : shift;
                    else if (l && r) dx = hv.x < 0.5f * right ? -ext : ext;
                    else if (tri_ok) dx = tdx;
                    else if (l) dx = -ext;
                    else if (r) dx = ext;
                } else {
                    if (vertexwise)
                        dx = std::fabs(hv.x) < 0.5f ? -ext : std::fabs(hv.x - right) < 0.5f ? ext : shift;
                    else if (utl || utr) {
                        if (std::fabs(hv.x) < 0.5f) dx = -ext;
                        else if (std::fabs(hv.x - right) < 0.5f) dx = ext;
                        else if (side == 0) dx = (2.0f * hv.x / right - 1.0f) * ext;
                    }
                }
                px = hv.x + dx;
            }
            if (kPieces) {
                box.add(0.5f * (sx * px + 1.0f - fw), 0.5f * (sy * py + 1.0f - fh));
                if (++in_piece == per) {
                    pcb[piece] = box;
                    in_piece = 0;
                    ++piece;
                    if (vi + 1 < n) box = pcb[piece];
                }
            }
            if (!kTex) {
                if (std::fabs(hv.x) < 0.01f) px -= 1.0f;
                else if (std::fabs(hv.x - right) < 0.01f) px += 1.0f;
                if (std::fabs(hv.y) < 0.01f) py -= 1.0f;
                else if (std::fabs(hv.y - height) < 0.01f) py += 1.0f;
            }
            std::uint32_t rgba;
            if (decal) rgba = 0x80808080u;
            else {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                std::memcpy(&rgba, hv.rgba, 4);   // (c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24 on a little-endian CPU)
#else
                rgba = std::uint32_t(hv.rgba[0]) | std::uint32_t(hv.rgba[1]) << 8 | std::uint32_t(hv.rgba[2]) << 16 | std::uint32_t(hv.rgba[3]) << 24;
#endif
            }
            b3gfx::Vertex& o = out[vi];
            o.pos[0] = px;
            o.pos[1] = py;
            o.uv[0] = hv.u;
            o.uv[1] = hv.v;
            o.rgba = rgba;
            oi[vi] = vbase + std::uint32_t(vi);
        }
    }
    if (kPieces && in_piece != 0) pcb[piece] = box;
}

// B3NATIVE_HUD_FAST3=1: hud_fast2's float tests made on the floats' bits in the integer pipeline.
//   - a < b as hb_lt: false when either is NaN; else the order of the sign-magnitude bits made two's complement with -0
//     thread's flush-to-zero for compares on (the Vita's FPSCR.FZ: 0x83000000 at start; x86's MXCSR.DAZ) a denormal's
//     key is 0 too, as the VFP compares it (hb_fz, read once a draw);
//   - fabs(x) < c (c = 0.5, 0.01) as (bits & 0x7fffffff) < bits(c) (NaN's bits are above every finite c's);
//   - fabs(x - right) < c as lo <= x <= hi on the bits (hb_near)
//   - a menu-mouse piece's screen box: hud_fast2 adds 0.5 (s p + 1 - f) for each of its vertices (s > 0)
inline std::uint32_t hb_bits(float f) { std::uint32_t b; std::memcpy(&b, &f, 4); return b; }
inline float hb_float(std::uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }
inline bool hb_nan(std::uint32_t b) { return (b & 0x7fffffffu) > 0x7f800000u; }
// the thread's compares treat denormal inputs as zero (ARM FPSCR.FZ, x86 MXCSR.DAZ)
inline bool hb_fz() {
#if defined(__arm__)
    std::uint32_t s;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(s));
    return ((s >> 24) & 1u) != 0;
#elif defined(__aarch64__)
    std::uint64_t s;
    __asm__ volatile("mrs %0, fpcr" : "=r"(s));
    return ((s >> 24) & 1u) != 0;
#elif defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
    return ((__builtin_ia32_stmxcsr() >> 6) & 1u) != 0;
#else
    return false;
#endif
}
// a float's order key (non-NaN): +-0 (and with `fz` every denormal) 0
inline std::int32_t hb_key(std::uint32_t b, bool fz) {
    std::int32_t k = std::int32_t(b & 0x7fffffffu);
    if (fz && (b & 0x7f800000u) == 0) k = 0;
    return (b & 0x80000000u) ? -k : k;
}
inline bool hb_lt(std::uint32_t a, std::uint32_t b, bool fz) { return !hb_nan(a) && !hb_nan(b) && hb_key(a, fz) < hb_key(b, fz); }
inline bool hb_abs_lt(std::uint32_t x, std::uint32_t c) { return (x & 0x7fffffffu) < c; }   // fabs(x) < c (c's bits, c > 0 finite)
// fabs(x - r) < c: the keys of the least / greatest float strictly inside (r - c, r + c); ok false: the rule does not
// hold
struct HbNear {
    std::int32_t lo = 1, hi = 0;
    bool ok = false;
    HbNear(float r, float c) {
        if (!(r >= 1.0f && r < 4194304.0f && r == float(std::int32_t(r)) && c > 0.0f && c <= 0.5f)) return;
        const double a = double(r) - double(c), b = double(r) + double(c);
        if (double(r) - a != double(c) || b - double(r) != double(c)) return;   // (r -+ c not exact in double)
        float l = float(a), h = float(b);
        if (double(l) <= a) l = std::nextafter(l, HUGE_VALF);
        if (double(h) >= b) h = std::nextafter(h, -HUGE_VALF);
        lo = hb_key(hb_bits(l), false);   // (normal floats near r: the same key with flush-to-zero)
        hi = hb_key(hb_bits(h), false);
        ok = true;
    }
};
inline bool hb_near(std::uint32_t x, const HbNear& z, bool fz) { return !hb_nan(x) && hb_key(x, fz) >= z.lo && hb_key(x, fz) <= z.hi; }
struct HbBox {   // a piece's least / greatest p and q (bits; none: n false)
    std::uint32_t px0 = 0, px1 = 0, py0 = 0, py1 = 0;
    bool nx = false, ny = false;
    void add(std::uint32_t x, std::uint32_t y, bool fz) {
        if (!hb_nan(x)) {
            if (!nx) { px0 = px1 = x; nx = true; }
            else { if (hb_lt(x, px0, fz)) px0 = x; if (hb_lt(px1, x, fz)) px1 = x; }
        }
        if (!hb_nan(y)) {
            if (!ny) { py0 = py1 = y; ny = true; }
            else { if (hb_lt(y, py0, fz)) py0 = y; if (hb_lt(py1, y, fz)) py1 = y; }
        }
    }
};
// the piece's box merged into `b` as hud_fast2's ScreenBox::add calls leave it
inline void hb_merge(ScreenBox& b, const HbBox& h, float sx, float sy, float fw, float fh, bool fz) {
    if (h.nx) {
        const std::uint32_t lo = hb_bits(0.5f * (sx * hb_float(h.px0) + 1.0f - fw)), hi = hb_bits(0.5f * (sx * hb_float(h.px1) + 1.0f - fw));
        if (hb_lt(lo, hb_bits(b.x0), fz)) b.x0 = hb_float(lo);
        if (hb_lt(hb_bits(b.x1), hi, fz)) b.x1 = hb_float(hi);
    }
    if (h.ny) {
        const std::uint32_t lo = hb_bits(0.5f * (sy * hb_float(h.py0) + 1.0f - fh)), hi = hb_bits(0.5f * (sy * hb_float(h.py1) + 1.0f - fh));
        if (hb_lt(lo, hb_bits(b.y0), fz)) b.y0 = hb_float(lo);
        if (hb_lt(hb_bits(b.y1), hi, fz)) b.y1 = hb_float(hi);
    }
}
template <bool kTex, bool kShift, bool kPieces>
static void hud_fast3(const HudFastIn& p, b3gfx::Vertex* const out, std::uint32_t* const oi, ScreenBox* const pcb) {
    const HudVertex* const tv = p.tv;
    const std::size_t n = p.n;
    const bool vertexwise = p.vertexwise;
    const float ext = p.ext, right = p.right, height = p.height, shift = p.shift;
    const int side = p.side;
    const float sx = p.sx, sy = p.sy, fw = p.fw, fh = p.fh;
    const std::size_t per = p.per;
    const std::uint32_t vbase = p.vbase;
    const bool decal = p.decal;
    const float dx0 = side != 0 ? float(side) * ext : shift;   // (the loop's first value of dx)
    const std::uint32_t c05 = hb_bits(0.5f), c001 = hb_bits(0.01f);
    const HbNear r05(right, 0.5f), r001(right, 0.01f), h001(height, 0.01f);   // (the caller checked .ok: hud_fast3_ok)
    const std::uint32_t half = hb_bits(0.5f * right);
    const bool fz = hb_fz();
    // untextured: lo / hi are the draw's (dlo / dhi) for every vertex
    const bool utl = hb_abs_lt(hb_bits(p.dlo), c05), utr = hb_near(hb_bits(p.dhi), r05, fz);
    std::size_t piece = 0, in_piece = 0;
    HbBox hb;
    for (std::size_t t0 = 0; t0 < n; t0 += 3) {
        const std::size_t te = t0 + 3 < n ? t0 + 3 : n;
        // the triangle's shift (the plain loop's ext > 0 textured case, made at its first vertex)
        bool tri_ok = false, tl = false, tr = false;
        float tdx = dx0;
        if (kShift && kTex) {
            tri_ok = true;
            for (std::size_t k = t0; k < te; ++k) tri_ok = tri_ok && !hb_nan(hb_bits(tv[k].x));
            if (tri_ok) {
                std::uint32_t lo = hb_bits(tv[t0].x), hi = lo;
                for (std::size_t k = t0 + 1; k < te; ++k) {
                    const std::uint32_t x = hb_bits(tv[k].x);
                    if (hb_lt(x, lo, fz)) lo = x;   // std::min(lo, x)
                    if (hb_lt(hi, x, fz)) hi = x;   // std::max(hi, x)
                }
                tl = hb_abs_lt(lo, c05);
                tr = hb_near(hi, r05, fz);
                if (!(tl && tr)) tdx = tl ? -ext : tr ? ext : dx0;
            }
        }
        for (std::size_t vi = t0; vi < te; ++vi) {
            const HudVertex& hv = tv[vi];
            const std::uint32_t xb = hb_bits(hv.x), yb = hb_bits(hv.y);
            float px = hv.x, py = hv.y;
            if (kShift) {
                float dx = dx0;
                if (kTex) {
                    bool l = tl, r = tr;
                    if (!tri_ok) {   // a NaN x in the triangle: the plain loop's per-vertex extent
                        std::uint32_t lo = xb, hi = xb;
                        for (std::size_t k = t0; k < te; ++k) {
                            const std::uint32_t x = hb_bits(tv[k].x);
                            if (hb_lt(x, lo, fz)) lo = x;
                            if (hb_lt(hi, x, fz)) hi = x;
                        }
                        l = hb_abs_lt(lo, c05);
                        r = hb_near(hi, r05, fz);
                    }
                    if (vertexwise)
                        dx = hb_abs_lt(xb, c05) ? -ext : hb_near(xb, r05, fz) ? ext : shift;
                    else if (l && r) dx = hb_lt(xb, half, fz) ? -ext : ext;
                    else if (tri_ok) dx = tdx;
                    else if (l) dx = -ext;
                    else if (r) dx = ext;
                } else {
                    if (vertexwise)
                        dx = hb_abs_lt(xb, c05) ? -ext : hb_near(xb, r05, fz) ? ext : shift;
                    else if (utl || utr) {
                        if (hb_abs_lt(xb, c05)) dx = -ext;
                        else if (hb_near(xb, r05, fz)) dx = ext;
                        else if (side == 0) dx = (2.0f * hv.x / right - 1.0f) * ext;
                    }
                }
                px = hv.x + dx;
            }
            if (kPieces) {
                hb.add(kShift ? hb_bits(px) : xb, yb, fz);
                if (++in_piece == per) {
                    hb_merge(pcb[piece], hb, sx, sy, fw, fh, fz);
                    hb = HbBox{};
                    in_piece = 0;
                    ++piece;
                }
            }
            if (!kTex) {
                if (hb_abs_lt(xb, c001)) px -= 1.0f;
                else if (hb_near(xb, r001, fz)) px += 1.0f;
                if (hb_abs_lt(yb, c001)) py -= 1.0f;
                else if (hb_near(yb, h001, fz)) py += 1.0f;
            }
            std::uint32_t rgba;
            if (decal) rgba = 0x80808080u;
            else {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                std::memcpy(&rgba, hv.rgba, 4);   // (c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24 on a little-endian CPU)
#else
                rgba = std::uint32_t(hv.rgba[0]) | std::uint32_t(hv.rgba[1]) << 8 | std::uint32_t(hv.rgba[2]) << 16 | std::uint32_t(hv.rgba[3]) << 24;
#endif
            }
            b3gfx::Vertex& o = out[vi];
            o.pos[0] = px;
            o.pos[1] = py;
            o.uv[0] = hv.u;
            o.uv[1] = hv.v;
            o.rgba = rgba;
            oi[vi] = vbase + std::uint32_t(vi);
        }
    }
    if (kPieces && in_piece != 0) hb_merge(pcb[piece], hb, sx, sy, fw, fh, fz);
}
// hud_fast3's rules hold for this draw (else hud_fast2): hb_near's for its right / height, and the piece map's (s > 0
// and every factor finite, so the map of a number is a number and never -0)
inline bool hud_fast3_ok(const HudFastIn& p) {
    return HbNear(p.right, 0.5f).ok && HbNear(p.right, 0.01f).ok && HbNear(p.height, 0.01f).ok && p.sx > 0.0f && p.sy > 0.0f &&
           std::isfinite(p.sx) && std::isfinite(p.sy) && p.fw >= 0x1p-100f && p.fh >= 0x1p-100f && std::isfinite(p.fw) && std::isfinite(p.fh) &&
           p.per > 0;
}
std::atomic<std::uint64_t> g_hf3_draws{0}, g_hf3_ext{0};   // draws through hud_fast3, extent passes on the bits
std::atomic<std::uint64_t> g_hf3_ext_checked{0}, g_hf3_ext_bad{0};   // extent passes compared with the float pass
}  // namespace
namespace {
}  // namespace

bool View::hud_stale(const std::shared_ptr<const HudFrame>& hud, float aspect, int out_h, int out_w, bool frontend) const {
    return hud_built != hud || hud_aspect != aspect || hud_built_wide != hud_wide || hud_built_sharp != hud_sharp || hud_built_h != out_h ||
           hud_built_w != out_w || hud_built_frontend != frontend || hud_built_fe_layout != fe_layout || hud_built_movie_fill != movie_fill ||
           hud_built_prompt != prompt_device || !(hud_built_prompt_keys == prompt_keys) || hud_built_filter != hud_colour_filter ||
           hud_built_flashes != reduce_flashes || hud_built_fonts != hud_fonts || hud_built_size != hud_size || hud_built_series != series_glyphs;
}

// view.h hud_cache_: the retained HUD / menu 2D
namespace {
int hud_cache_mode() {   // B3NATIVE_HUD_CACHE: 0 off (default), 1 on, 2 the counting probe
    static const int m = [] { const char* e = std::getenv("B3NATIVE_HUD_CACHE"); return e && *e >= '0' && *e <= '2' ? *e - '0' : 0; }();
    return m;
}
bool hud_cache_check() {   // B3_HUD_CACHE_CHECK=1: every cached build built again in full and compared
    static const bool c = [] { const char* e = std::getenv("B3_HUD_CACHE_CHECK"); return e && *e && *e != '0'; }();
    return c;
}
static_assert(sizeof(HudVertex) == 24, "HudVertex: no padding (compared with memcmp)");
bool hud_same_bytes(const void* a, const void* b, std::size_t n) { return std::memcmp(a, b, n) == 0; }
// every field hud_rebuild may read of a draw, the vertices byte for byte
bool hud_draw_equal(const HudDraw& a, const HudDraw& b) {
    if (a.tri.size() != b.tri.size() || a.texture != b.texture || a.alpha != b.alpha || a.fix != b.fix || a.abe != b.abe ||
        a.alpha_only != b.alpha_only || a.rgb_masked != b.rgb_masked || a.linear != b.linear || a.tfx_decal != b.tfx_decal || a.tcc != b.tcc ||
        a.wms != b.wms || a.wmt != b.wmt || !hud_same_bytes(a.scissor, b.scissor, sizeof a.scissor) || a.fbp != b.fbp || a.fbw != b.fbw ||
        a.object != b.object || a.marker != b.marker || a.video != b.video || a.pass_ox != b.pass_ox || a.pass_oy != b.pass_oy)
        return false;
    return a.tri.empty() || hud_same_bytes(a.tri.data(), b.tri.data(), a.tri.size() * sizeof(HudVertex));
}
// the rest of a frame hud_rebuild and its helpers read (the draws compared per draw; no movies or globes: never whole)
bool hud_frame_rest_equal(const HudFrame& a, const HudFrame& b) {
    if (&a == &b) return true;
    if (a.width != b.width || a.height != b.height || a.split != b.split || !hud_same_bytes(a.hud_rect, b.hud_rect, sizeof a.hud_rect) ||
        a.draws.size() != b.draws.size() || a.objects.size() != b.objects.size() || a.components.size() != b.components.size() ||
        !a.videos.empty() || !b.videos.empty() || !a.globes.empty() || !b.globes.empty() || !a.blurs2d.empty() || !b.blurs2d.empty())
        return false;
    for (std::size_t i = 0; i < a.objects.size(); ++i) {
        const HudObject &x = a.objects[i], &y = b.objects[i];
        if (x.pc != y.pc || x.addr != y.addr || !hud_same_bytes(x.frames, y.frames, sizeof x.frames) || !hud_same_bytes(x.pos, y.pos, sizeof x.pos) ||
            !hud_same_bytes(x.size, y.size, sizeof x.size) || x.component != y.component || x.ticker_text != y.ticker_text ||
            !hud_same_bytes(&x.ticker_scroll, &y.ticker_scroll, sizeof x.ticker_scroll) || !hud_same_bytes(&x.ticker_extent, &y.ticker_extent, sizeof x.ticker_extent) ||
            !hud_same_bytes(&x.ticker_gap, &y.ticker_gap, sizeof x.ticker_gap) || !hud_same_bytes(x.ticker_recip, y.ticker_recip, sizeof x.ticker_recip) ||
            x.ticker_font != y.ticker_font || x.ticker_port != y.ticker_port)
            return false;
    }
    for (std::size_t i = 0; i < a.components.size(); ++i) {
        const HudComponent &x = a.components[i], &y = b.components[i];
        if (x.addr != y.addr || x.vtable != y.vtable || x.frame != y.frame || x.flags != y.flags || x.align != y.align || x.player != y.player ||
            x.hud != y.hud || x.root != y.root || !hud_same_bytes(&x.fx, &y.fx, sizeof x.fx) || !hud_same_bytes(&x.fy, &y.fy, sizeof x.fy))
            return false;
    }
    return true;
}
}  // namespace

bool View::HudCacheParams::operator==(const HudCacheParams& o) const {
    return hud_same_bytes(&aspect, &o.aspect, sizeof aspect) && hud_same_bytes(&small_font, &o.small_font, sizeof small_font) && out_h == o.out_h &&
           out_w == o.out_w && fe_layout == o.fe_layout && filter == o.filter && size == o.size && atlas_for == o.atlas_for && atlas_w == o.atlas_w &&
           atlas_h == o.atlas_h && tex_filter == o.tex_filter && frontend == o.frontend && wide == o.wide && sharp == o.sharp &&
           movie_fill == o.movie_fill && flashes == o.flashes && series == o.series && globe == o.globe && movies == o.movies &&
           split_pass == o.split_pass && fe_prep == o.fe_prep && prompt == o.prompt && atlas_device == o.atlas_device && keys == o.keys &&
           atlas_keys == o.atlas_keys && fonts == o.fonts && ptex == o.ptex && ptex_filtered == o.ptex_filtered;
}

View::HudCacheParams View::hud_cache_params(float aspect, int out_h, int out_w, bool frontend, const HostFonts* fonts) const {
    HudCacheParams p;
    p.aspect = aspect;
    p.small_font = small_font_level;
    p.out_h = out_h;
    p.out_w = out_w;
    p.fe_layout = fe_layout;
    p.filter = hud_colour_filter;
    p.size = hud_size;
    p.atlas_for = prompt_atlas.built_for();
    p.atlas_w = prompt_atlas.width();
    p.atlas_h = prompt_atlas.height();
    p.tex_filter = prompt_tex_filter;
    p.frontend = frontend;
    p.wide = hud_wide;
    p.sharp = hud_sharp;
    p.movie_fill = movie_fill;
    p.flashes = reduce_flashes;
    p.series = series_glyphs;
    p.globe = show_globe;
    p.movies = show_movies;
    p.split_pass = hud_split_pass_;
    p.fe_prep = fe_prep;
    p.prompt = prompt_device;
    p.atlas_device = prompt_atlas.device();
    p.keys = prompt_keys;
    p.atlas_keys = prompt_atlas.keys();
    p.fonts = fonts;
    p.ptex = prompt_tex;
    p.ptex_filtered = prompt_tex_filtered;
    return p;
}

void View::hud_cache_drop() {
    std::lock_guard<std::mutex> lk(hud_cache_mu_);
    hud_cache_.frame.reset();
    hud_cache_.fonts.reset();
    hud_cache_.slots.clear();
    hud_cache_.next.clear();
    hud_cache_.vs.clear();
    hud_cache_.whole_ok = false;
    hud_cache_.textures.clear();
    hud_cache_.items.clear();
}

void View::hud_built_mark(const std::shared_ptr<const HudFrame>& hud, float aspect, int out_h, int out_w, bool frontend) {
    hud_built = hud;
    hud_aspect = aspect;
    hud_built_wide = hud_wide;
    hud_built_sharp = hud_sharp;
    hud_built_h = out_h;
    hud_built_w = out_w;
    hud_built_frontend = frontend;
    hud_built_fe_layout = fe_layout;
    hud_built_movie_fill = movie_fill;
    hud_built_prompt = prompt_device;
    hud_built_prompt_keys = prompt_keys;
    hud_built_fonts = hud_fonts;
    hud_built_filter = hud_colour_filter;
    hud_built_flashes = reduce_flashes;
    hud_built_size = hud_size;
    hud_built_series = series_glyphs;
}

void View::hud_cache_note(bool frontend) {
    HudCacheStats& s = hud_cache_stats_;
    const std::uint64_t n = s.builds[0] + s.builds[1];
    if (n == 0 || (n % 300 != 0 && n != 60)) return;
    (void)frontend;
    auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    auto pc = [](std::uint64_t a, std::uint64_t b) { return b ? 100.0 * double(a) / double(b) : 0.0; };
    for (int k = 0; k < 2; ++k) {
        if (s.builds[k] == 0) continue;
        const double b = double(s.builds[k]);
        std::printf("[b3live] WP-2 HUD cache (B3NATIVE_HUD_CACHE %d) %s: %llu builds (%.3f ms thread CPU each), %.1f draws a build, equal to the "
                    "last build's %.1f%%; extent passes kept %llu; vertex runs %llu, kept %llu (%.1f%%), vertices kept %.1f%% of %.1f a build; "
                    "anchor votes kept %llu; whole builds equal %llu (%.1f%%), taken whole %llu, every draw equal but not whole (a movie, globe or "
                    "side fill) %llu; cache taken by another build %llu\n",
                    hud_cache_mode(), k ? "front end" : "race", u(s.builds[k]), double(s.cpu_ns[k]) * 1e-6 / b, double(s.draws[k]) / b,
                    pc(s.draws_equal[k], s.draws[k]), u(s.ext_hits[k]), u(s.vx_runs[k]), u(s.vx_hits[k]), pc(s.vx_hits[k], s.vx_runs[k]),
                    pc(s.verts_hit[k], s.verts[k]), double(s.verts[k]) / b, u(s.vote_hits[k]), u(s.whole_equal[k]), pc(s.whole_equal[k], s.builds[k]),
                    u(s.whole_taken[k]), u(s.whole_blocked[k]), u(hud_cache_busy_.load()));
    }
    if (s.checks)
        std::printf("[b3live] WP-2 HUD cache check (B3_HUD_CACHE_CHECK): %llu cached builds built again in full and compared, %llu differ\n", u(s.checks),
                    u(s.check_bad));
    std::fflush(stdout);
}

// hud_list's rebuild (r9B: its own function; dev null on the tick-prep worker: see view.h hud_prep). through the
// retained cache (B3NATIVE_HUD_CACHE)
void View::hud_rebuild(b3gfx::Device* devp, const std::shared_ptr<const HudFrame>& hud, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                       float aspect, int out_h, int out_w, bool frontend, HudSpec* spec) {
    const int mode = hud_cache_mode();
    if (mode == 0) {
        hud_rebuild_body(devp, hud, textures, aspect, out_h, out_w, frontend, spec, nullptr);
        return;
    }
    std::unique_lock<std::mutex> lk(hud_cache_mu_, std::try_to_lock);
    if (!lk.owns_lock()) {   // another build holds the cache: this one in full, the cache untouched
        hud_cache_busy_.fetch_add(1, std::memory_order_relaxed);
        hud_rebuild_body(devp, hud, textures, aspect, out_h, out_w, frontend, spec, nullptr);
        return;
    }
    const std::uint64_t c0 = hud_thread_cpu_ns();
    HudCacheRun run;
    run.use = mode == 1;
    hud_rebuild_body(devp, hud, textures, aspect, out_h, out_w, frontend, spec, &run);
    if (run.stored) hud_cache_stats_.cpu_ns[frontend ? 1 : 0] += hud_thread_cpu_ns() - c0;
    if (run.stored && mode == 1 && hud_cache_check()) {   // B3_HUD_CACHE_CHECK: the same build in full, compared
        const std::vector<b3gfx::DrawItem> items = spec ? spec->items : hud_items;
        const std::vector<b3gfx::Vertex> vs = spec ? spec->vs : hud_vs;
        const std::vector<std::uint32_t> is = spec ? spec->is : hud_is;
        const std::vector<int> marker = spec ? spec->marker : hud_item_marker, draw = spec ? spec->draw : hud_item_draw;
        const std::vector<std::vector<ScreenBox>> pieces = spec ? spec->pieces : hud_draw_pieces;
        HudCacheRun full;
        full.use = false;
        full.count = false;
        hud_rebuild_body(devp, hud, textures, aspect, out_h, out_w, frontend, spec, &full);
        if (full.stored) {
            const std::vector<b3gfx::DrawItem>& items2 = spec ? spec->items : hud_items;
            const std::vector<b3gfx::Vertex>& vs2 = spec ? spec->vs : hud_vs;
            const std::vector<std::uint32_t>& is2 = spec ? spec->is : hud_is;
            const std::vector<int>& marker2 = spec ? spec->marker : hud_item_marker;
            const std::vector<int>& draw2 = spec ? spec->draw : hud_item_draw;
            const std::vector<std::vector<ScreenBox>>& pieces2 = spec ? spec->pieces : hud_draw_pieces;
            bool same = items.size() == items2.size() && vs.size() == vs2.size() && is.size() == is2.size() && marker == marker2 && draw == draw2 &&
                        pieces.size() == pieces2.size();
            if (same && !vs.empty()) same = std::memcmp(vs.data(), vs2.data(), vs.size() * sizeof(b3gfx::Vertex)) == 0;
            if (same && !is.empty()) same = std::memcmp(is.data(), is2.data(), is.size() * sizeof(std::uint32_t)) == 0;
            for (std::size_t k = 0; same && k < items.size(); ++k) same = items_same(items[k], items2[k]);
            for (std::size_t k = 0; same && k < pieces.size(); ++k)
                same = pieces[k].size() == pieces2[k].size() &&
                       (pieces[k].empty() || std::memcmp(pieces[k].data(), pieces2[k].data(), pieces[k].size() * sizeof(ScreenBox)) == 0);
            HudCacheStats& s = hud_cache_stats_;
            ++s.checks;
            if (!same) ++s.check_bad;
            if (!same && s.check_bad <= 5)
                std::printf("[b3live] WP-2 HUD cache check: a cached build differs (%s, %s; cached %zu items %zu vertices, full %zu / %zu)\n",
                            frontend ? "front end" : "race", run.whole ? "taken whole" : "per draw", items.size(), vs.size(), items2.size(), vs2.size());
        }
    }
    if (run.stored && run.count) hud_cache_note(frontend);
}

void View::hud_rebuild_body(b3gfx::Device* devp, const std::shared_ptr<const HudFrame>& hud,
                            const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, float aspect, int out_h, int out_w,
                            bool frontend, HudSpec* spec, HudCacheRun* run) {
    // with `spec` the build's outputs are the spare set's (these names shadow the members for the whole build)
    std::vector<b3gfx::DrawItem>& hud_items = spec ? spec->items : this->hud_items;
    std::vector<int>& hud_item_marker = spec ? spec->marker : this->hud_item_marker;
    std::vector<int>& hud_item_draw = spec ? spec->draw : this->hud_item_draw;
    std::vector<std::vector<ScreenBox>>& hud_draw_pieces = spec ? spec->pieces : this->hud_draw_pieces;
    std::shared_ptr<const HudFrame>& hud_pieces_frame = spec ? spec->pieces_frame : this->hud_pieces_frame;
    std::vector<b3gfx::Vertex>& hud_vs = spec ? spec->vs : this->hud_vs;
    std::vector<std::uint32_t>& hud_is = spec ? spec->is : this->hud_is;
    std::vector<std::array<float, 16>>& hud_item_model = spec ? spec->model : this->hud_item_model;
    std::vector<std::uint32_t>& hud_item_count = spec ? spec->count : this->hud_item_count;
    int& hud_defer_fail_ = spec ? spec->defer_fail : this->hud_defer_fail_;
    std::vector<HudTexJob>& tex_jobs = spec ? spec->tex_jobs : this->hud_tex_jobs_;   // the uploads a build without the device leaves
    if (!devp) tex_jobs.clear();
    if (!spec) hud_upload_swapped_ = false;   // the live set built again (uploaded as built)
    // (the fonts as taken when the job was handed over: the render thread may set the member meanwhile)
    const std::shared_ptr<const HostFonts>& hud_fonts = spec ? spec->fonts : this->hud_fonts;
    if (spec) spec->ok = false;
    else hud_built = nullptr;   // r9B: set again at the end (a rebuild left early is not a build)
    static const bool sect_on = [] { const char* e = std::getenv("B3NATIVE_HUD_SECT"); return !(e && *e == '0'); }();
    std::uint64_t sect_t[5] = {}, sect_c[5] = {}, sect_part[8] = {};   // sect_c thread CPU, sect_part the draws' parts
    if (sect_on) { sect_t[0] = b3perf::now_ns(); sect_c[0] = hud_thread_cpu_ns(); }
    hud_defer_fail_ = 0;
    hud_items.clear();
    hud_item_marker.clear();
    hud_item_draw.clear();
    // one item per draw at most besides the globes / side fills (reserve: capacity only, no content change)
    hud_items.reserve(hud->draws.size() + 8);
    hud_item_marker.reserve(hud->draws.size() + 8);
    hud_item_draw.reserve(hud->draws.size() + 8);
    // . natperf R2: n empty vectors as assign(n, {}) gave, each keeping its capacity from the last build (no allocation
    // per piece list per tick)
    hud_draw_pieces.resize(hud->draws.size());
    for (std::vector<ScreenBox>& pc : hud_draw_pieces) pc.clear();
    hud_pieces_frame = hud;
    // the 4:3 box: fractions of the output it covers
    const float fw = std::min(1.0f, (4.0f / 3.0f) / aspect), fh = std::min(1.0f, aspect / (4.0f / 3.0f));
    // the button prompts' atlas for the device in use, at the 2D's pixel scale
    const bool prompts = prompts_substituted(prompt_device, prompt_keys);   // also the PlayStation with moved buttons
    const bool series = series_glyphs && frontend;   // the car series' L1 / R1 glyphs (the PlayStation's too)
    if (prompts || series) {
        const int px_h = std::max(1, int(std::lround(float(out_h > 0 ? out_h : hud->height) * fh)));
        if (prompt_tex == b3gfx::kNone || prompt_atlas.device() != prompt_device || !(prompt_atlas.keys() == prompt_keys) ||
            prompt_atlas.built_for() != px_h) {
            if (!devp) { hud_defer_fail_ = 1; return; }   // r9B: the device is needed: left to the render thread
            prompt_atlas.build(prompt_device, prompt_keys, px_h);
            devp->update_texture(prompt_tex, prompt_atlas.width(), prompt_atlas.height(), prompt_atlas.rgba().data());
            prompt_tex_filter = 0;   // the filtered copy is made again
            if (std::getenv("B3_PROMPT_TRACE"))
                std::fprintf(stderr, "prompts: atlas %d x %d for %s at %d lines\n", prompt_atlas.width(), prompt_atlas.height(),
                             prompt_device_name(prompt_device), px_h);
        }
    }
    // view.h hud_cache_: the draws equal to the last stored build's same draw, and a whole build copied when every
    // input is equal (the prompts' atlas above made first: the state it leaves is part of the key)
    HudCache& hc = hud_cache_;
    HudCacheStats& hcs = hud_cache_stats_;
    const int fe_i = frontend ? 1 : 0;
    const bool cache_out = run && hud_cache_mode() == 1;   // the outputs kept for hits (the probe only compares)
    const bool cache_use = run && run->use;
    const bool cache_count = run && run->count;
    std::vector<std::uint8_t> req;   // per draw: equal to hc.frame's draw of the same index (its slot then valid)
    if (run) {
        const HudFrame* pf = hc.frame.get();
        req.assign(hud->draws.size(), 0);
        std::size_t equal = 0;
        if (pf && pf->width == hud->width && pf->height == hud->height) {
            const std::size_t n = std::min(hud->draws.size(), std::min(pf->draws.size(), hc.slots.size()));
            for (std::size_t di = 0; di < n; ++di) {
                req[di] = pf == hud.get() || hud_draw_equal(hud->draws[di], pf->draws[di]);
                equal += req[di];
            }
        }
        hc.next.resize(hud->draws.size());
        for (HudCacheSlot& s : hc.next) { s.vote_ok = s.ext_ok = s.vx_ok = false; s.pieces.clear(); }
        if (cache_count) {
            ++hcs.builds[fe_i];
            hcs.draws[fe_i] += hud->draws.size();
            hcs.draws_equal[fe_i] += equal;
        }
        const bool all_equal = pf && equal == hud->draws.size() && pf->draws.size() == hud->draws.size();
        bool whole = all_equal && hc.whole_ok && textures.size() == hc.textures.size() && hud_frame_rest_equal(*hud, *pf) &&
                     hud_cache_params(aspect, out_h, out_w, frontend, hud_fonts.get()) == hc.params;
        if (whole) {
            auto t = textures.begin();
            for (const auto& [key, tex] : hc.textures) {
                if (t->first != key || t->second != tex) { whole = false; break; }
                ++t;
            }
        }
        if (cache_count) {
            if (whole) ++hcs.whole_equal[fe_i];
            else if (all_equal && (!hud->videos.empty() || !hud->globes.empty() || !hc.whole_ok)) ++hcs.whole_blocked[fe_i];
        }
        if (whole && cache_use) {   // the last build's outputs, as it left them before its upload
            hud_items = hc.items;
            hud_item_marker = hc.marker;
            hud_item_draw = hc.draw;
            hud_draw_pieces.resize(hc.pieces.size());
            for (std::size_t k = 0; k < hc.pieces.size(); ++k) hud_draw_pieces[k] = hc.pieces[k];
            hud_pieces_frame = hud;
            hud_vs = hc.vs;
            hud_is = hc.is;
            hc.frame = hud;   // (the same content: the newer frame kept)
            run->whole = true;
            run->stored = true;
            if (cache_count) ++hcs.whole_taken[fe_i];
            if (spec) {   // (hud_rebuild's end, as below)
            } else if (devp == nullptr) {
                hud_upload_pending_ = true;
            } else {
                hud_upload(*devp);
            }
            hud_item_model.resize(hud_items.size());
            hud_item_count.resize(hud_items.size());
            for (std::size_t k = 0; k < hud_items.size(); ++k) {
                std::memcpy(hud_item_model[k].data(), hud_items[k].model, sizeof hud_items[k].model);
                hud_item_count[k] = hud_items[k].index_count;
            }
            if (sect_on) {
                for (int k = 1; k < 5; ++k) { sect_t[k] = b3perf::now_ns(); sect_c[k] = hud_thread_cpu_ns(); }
                hud_sect_note(sect_t, sect_c, sect_part, hud->draws.size(), hud_vs.size(), hud_items.size());
            }
            if (spec) {
                spec->ok = true;
                return;
            }
            hud_built_mark(hud, aspect, out_h, out_w, frontend);
            return;
        }
    }
    // wide layout: the extra half width beyond the box, in 2D units (0: the 4:3 layout)
    const float ext = hud_wide && fw < 1.0f ? (1.0f / fw - 1.0f) * 0.5f * float(hud->width) : 0.0f;
    const float right = float(hud->width);
    // B3NATIVE_HUD_FAST3=1, default 0; hud_fast3 above: the extent pass and the vertex loop's float tests on the bits
    static const bool hud_fast3_on = [] {
        const char* e = std::getenv("B3NATIVE_HUD_FAST3");
        const bool v = e && *e == '1';
        if (v) std::printf("[b3live] RCPU-2 B3NATIVE_HUD_FAST3 1: the HUD build's extent pass and vertex loop test the floats' bits\n");
        return v;
    }();
    const HbNear ext_r05(right, 0.5f);
    static const bool hud_fast3_check = [] { const char* e = std::getenv("B3_HUD_LOOP_CHECK"); return e && *e && std::atoi(e) > 0; }();
    // the EA TRAX "now playing" panel (texture "EATrax", 2D x 26..426 at the bottom left) goes with the window's left
    // edge in race frames
    const bool lay_fe = frontend;
    // a one-entry memo by texture key (the answer depends on d.texture alone, and `textures` does not change during the
    // build); asked for every draw here and again in trax_group
    std::uint64_t eatrax_key = 0;
    bool eatrax_known = false, eatrax_last = false;
    auto eatrax = [&](const HudDraw& d) {
        if (eatrax_known && eatrax_key == d.texture) return eatrax_last;
        const auto t = d.texture != 0 ? textures.find(d.texture) : textures.end();
        eatrax_last = t != textures.end() && t->second->name == "EATrax";
        eatrax_key = d.texture;
        eatrax_known = true;
        return eatrax_last;
    };
    // the panel's song text (glyph draws of the HUD's shared text object, not the EATrax texture) stayed at its 4:3
    // place in a race.
    float trax_box[4] = {1e30f, 1e30f, -1e30f, -1e30f};
    for (const HudDraw& d : hud->draws)
        if (eatrax(d))
            for (const HudVertex& v : d.tri) {
                trax_box[0] = std::min(trax_box[0], v.x); trax_box[1] = std::min(trax_box[1], v.y);
                trax_box[2] = std::max(trax_box[2], v.x); trax_box[3] = std::max(trax_box[3], v.y);
            }
    auto trax_group = [&](const HudDraw& d) {
        if (eatrax(d)) return true;
        if (trax_box[0] > trax_box[2] || d.tri.empty()) return false;
        for (const HudVertex& v : d.tri)
            if (v.x < trax_box[0] - 2.0f || v.x > trax_box[2] + 2.0f || v.y < trax_box[1] - 2.0f || v.y > trax_box[3] + 2.0f) return false;
        return true;
    };
    std::vector<float> overlay_shift;
    std::vector<bool> overlay_vertexwise;
    if (!frontend && ext > 0 && hud_overlay_panels(*hud)) overlay_shift = hud_overlay_shifts(*hud, right, ext, &overlay_vertexwise);
    if (sect_on) { sect_t[1] = b3perf::now_ns(); sect_c[1] = hud_thread_cpu_ns(); }
    // output pixels per 2D pixel (vertical): the fonts' coverage edges are sharpened from 2x up (hud_sharp)
    const float mag = float(out_h) * fh / float(hud->height);
    const float sx = 2.0f * fw / float(hud->width), sy = 2.0f * fh / float(hud->height);
    // the members, emptied (capacity kept); the total vertex count of the draws reserved up front
    std::vector<b3gfx::Vertex>& vs = hud_vs;
    std::vector<std::uint32_t>& is = hud_is;
    vs.clear();
    is.clear();
    {
        std::size_t nv = 0;
        for (const HudDraw& d : hud->draws) nv += d.tri.size();
        vs.reserve(nv);
        is.reserve(nv);
    }
    static const bool dbg_on = std::getenv("B3HUD_DEBUG") != nullptr;   // read once (set before the renderer starts)
    // B3HUD_DEBUG_EVERY=<n> (default 0 = every build): the lines for every n-th build only, each after a "hud debug
    // build" header
    static const long dbg_every = [] { const char* e = std::getenv("B3HUD_DEBUG_EVERY"); return e && *e ? std::atol(e) : 0L; }();
    static std::atomic<std::uint64_t> dbg_builds{0};
    const std::uint64_t dbg_k = dbg_on ? dbg_builds.fetch_add(1) : 0;
    const bool dbg = dbg_on && (dbg_every <= 1 || dbg_k % std::uint64_t(dbg_every) == 0);
    if (dbg && dbg_every > 1)
        std::fprintf(stderr, "hud debug build %llu: frontend %d, %zu draws, %zu objects, %zu videos\n", (unsigned long long)dbg_k, int(frontend),
                     hud->draws.size(), hud->objects.size(), hud->videos.size());
    if (dbg && std::getenv("B3HUD_DEBUG_OBJECTS")) {   // each object event: pc, address, space, its draws
        std::vector<int> nd(hud->objects.size(), 0);
        for (const HudDraw& d : hud->draws) if (d.object >= 0 && std::size_t(d.object) < nd.size()) ++nd[std::size_t(d.object)];
        for (std::size_t i = 0; i < hud->objects.size(); ++i) {
            const HudObject& o = hud->objects[i];
            std::fprintf(stderr, "hud object %zu pc %08x addr %08x pos %.1f,%.1f size %.1f,%.1f draws %d\n", i, o.pc, o.addr,
                         double(o.pos[0]), double(o.pos[1]), double(o.size[0]), double(o.size[1]), nd[i]);
            for (const HudDraw& d : hud->draws) {
                if (d.object != int(i) || d.tri.empty()) continue;
                float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
                for (const auto& v : d.tri) { x0 = std::min(x0, v.x); x1 = std::max(x1, v.x); y0 = std::min(y0, v.y); y1 = std::max(y1, v.y); }
                const auto t = textures.find(d.texture);
                std::fprintf(stderr, "    draw %zu tris tex %s box %.1f,%.1f-%.1f,%.1f rgba %02x%02x%02x%02x alpha %02X abe %d fbp %u aonly %d rgbmask %d tcc %d decal %d\n",
                             d.tri.size() / 3, t != textures.end() ? t->second->name.c_str() : "-", x0, y0, x1, y1, d.tri[0].rgba[0], d.tri[0].rgba[1],
                             d.tri[0].rgba[2], d.tri[0].rgba[3], d.alpha, d.abe, d.fbp, d.alpha_only, d.rgb_masked, d.tcc, d.tfx_decal);
            }
        }
    }
    if (dbg)
        for (const HudComponent& c : hud->components)
            std::fprintf(stderr, "hud component %08x frame %08x root %08x align %d player %d hud %d\n", c.addr, c.frame, c.root, c.align, c.player, c.hud);
    // wide layout: each object's anchor, -1 left / +1 right / 0 none: the side its textured edge pieces touch (a
    // triangle exactly at one edge of the 4:3 box; one at both edges stretches and does not vote), if they agree.
    std::map<int, int> anchor;   // object (or -2 - draw index) -> side
    if (ext > 0 && !lay_fe) {
        std::map<int, int> votes;   // bit 0 left, bit 1 right
        for (std::size_t di = 0; di < hud->draws.size(); ++di) {
            const HudDraw& d = hud->draws[di];
            if (d.texture == 0) continue;
            // a draw inside a clip region narrower than the raster does not vote (it does not move with the anchor
            // either)
            if (hud_in_clip_region(d, right)) continue;
            const int key = d.object >= 0 ? d.object : -2 - int(di);
            // the draw's votes as the last build's same draw gave them (or-ed in once: the same map as one per
            // triangle)
            if (run && req[di] && hc.slots[di].vote_ok) {
                if (cache_count) ++hcs.vote_hits[fe_i];
                if (cache_use) {
                    const std::uint8_t bits = hc.slots[di].vote_bits;
                    if (bits) votes[key] |= bits;
                    hc.next[di].vote_ok = true;
                    hc.next[di].vote_bits = bits;
                    continue;
                }
            }
            int bits = 0;
            for (std::size_t t0 = 0; t0 + 2 < d.tri.size(); t0 += 3) {
                float lo = d.tri[t0].x, hi = lo;
                for (std::size_t k = t0 + 1; k < t0 + 3; ++k) { lo = std::min(lo, d.tri[k].x); hi = std::max(hi, d.tri[k].x); }
                const bool tl = std::fabs(lo) < 0.5f, tr = std::fabs(hi - right) < 0.5f;
                if (tl != tr) bits |= tl ? 1 : 2;
            }
            if (bits) votes[key] |= bits;
            if (run) {
                hc.next[di].vote_ok = true;
                hc.next[di].vote_bits = std::uint8_t(bits);
            }
        }
        for (const auto& [key, b] : votes) anchor[key] = b == 1 ? -1 : b == 2 ? 1 : 0;
    }
    // fe3: the front end's panel layout, decided per element class for the whole frame
    const bool panels = lay_fe && ext > 0 && fe_layout == 2;
    HudFrontendPlan plan;
    if (panels) {
        auto roughness = [&](const HudDraw& d) {
            const auto t = textures.find(d.texture);
            if (t == textures.end()) return 1e9f;
            float u0 = 1e30f, u1 = -1e30f, v0 = 1e30f, v1 = -1e30f;
            for (const HudVertex& hv : d.tri) { u0 = std::min(u0, hv.u); u1 = std::max(u1, hv.u); v0 = std::min(v0, hv.v); v1 = std::max(v1, hv.v); }
            const std::uint64_t key = d.texture * 1000003ULL ^ std::uint64_t(std::lround(u0 * 4096.0f)) * 31ULL ^ std::uint64_t(std::lround(u1 * 4096.0f)) * 131071ULL ^
                                      std::uint64_t(std::lround(v0 * 4096.0f)) * 524287ULL ^ std::uint64_t(std::lround(v1 * 4096.0f)) * 8191ULL;
            auto c = roughness_cache.find(key);
            if (c == roughness_cache.end()) {
                float mean = 0.0f;
                const float rough = hud_texture_roughness(*t->second, u0, u1, v0, v1, &mean);
                if (dbg) std::fprintf(stderr, "fe3 texture %s u %.3f..%.3f v %.3f..%.3f roughness p99 %.0f mean %.2f\n", t->second->name.c_str(), double(u0), double(u1), double(v0), double(v1), double(rough), double(mean));
                c = roughness_cache.emplace(key, rough).first;
            }
            return c->second;
        };
        auto tv_static = [&](const HudDraw& d) {
            const auto t = textures.find(d.texture);
            return t != textures.end() && t->second->name == "Camchange";   // the game's TV static [C texture name]
        };
        plan = hud_frontend_plan(*hud, right, ext, roughness, tv_static);
    }
    // fe2: the World Tour globe's B3Im3d batches at their place among the draws
    std::size_t next_globe = 0, next_blur = 0;
    auto place_globes = [&](std::size_t upto) {
        // FX-1: the map's zoom blur as a marker item at its place (b3gfx.h kHudBlur2dTest)
        for (; next_blur < hud->blurs2d.size() && hud->blurs2d[next_blur].draw_index <= upto; ++next_blur) {
            const HudBlur2d& b = hud->blurs2d[next_blur];
            static const bool map_blur = [] { const char* e = std::getenv("B3VITA_GXM_MAPBLUR"); return e && *e == '1'; }();
            static int seen_said = 0;   // (the first few BLUR2D events, as the capture recorded them)
            if (seen_said < 3 && ++seen_said)
                std::printf("[b3live] FX-1 map blur: BLUR2D at draw %zu of %zu: space %.3f %.3f %.3f %.3f colour %.3f %.3f, data %.4f %.4f %.4f %.4f "
                            "%.3f %.3f (%d), centre %.3f %.3f, on %d; B3VITA_GXM_MAPBLUR %d, blur shown %d\n", b.draw_index, hud->draws.size(),
                            double(b.space[0]), double(b.space[1]), double(b.space[2]), double(b.space[3]), double(b.space[4]), double(b.space[5]),
                            double(b.data[0]), double(b.data[1]), double(b.data[2]), double(b.data[3]), double(b.data[4]), double(b.data[5]),
                            int(b.has_data), double(b.centre[0]), double(b.centre[1]), int(b.on), int(map_blur), int(show_blur));
            if (!b.has_data) continue;   // (a capture without the data block: the params unknown)
            if (!show_blur || !map_blur) continue;
            if (blur_mask == b3gfx::kNone && blur2d_mask == b3gfx::kNone && !blur2d_mask_tried) {
                if (!devp) { hud_defer_fail_ = 2; return; }   // (made on the render thread, as the globe's textures)
                blur2d_mask_tried = 1;
                std::vector<std::uint8_t> txd;
                b3asset::GsMemory gm;
                b3asset::DecodedRaster r;
                if (b3asset::read_file(game + "/DATA/GLOBAL.TXD", txd) &&
                    b3asset::find_txd_raster(b3asset::Bytes{txd.data(), txd.size()}, "radialblurmask", gm, r) && !r.levels.empty()) {
                    std::vector<b3gfx::TextureLevel> lv;
                    for (const auto& l : r.levels) lv.push_back({l.w, l.h, l.rgba.data()});
                    blur2d_mask = devp->create_texture(lv);
                }
                std::printf("[b3live] FX-1 map blur: the radialblurmask for the front end %s\n", blur2d_mask != b3gfx::kNone ? "made" : "NOT FOUND (no map blur)");
            }
            const b3gfx::TextureId mask = blur_mask != b3gfx::kNone ? blur_mask : blur2d_mask;
            if (mask == b3gfx::kNone) continue;
            b3gfx::DrawItem m;
            m.overlay = true;
            m.shading = b3gfx::Shading::kTrack;
            m.index_count = 0;
            m.gs_test = b3gfx::kHudBlur2dTest;
            m.texture = mask;
            m.tint[0] = b.data[4];
            m.tint[1] = b.data[5];
            m.tint[2] = 1.0f;
            m.tint[3] = b.on ? 1.0f : 0.0f;
            for (int k = 0; k < 4; ++k) m.model[k] = b.data[k];
            m.model[4] = b.centre[0];
            m.model[5] = b.centre[1];
            hud_items.push_back(m);
            hud_item_marker.resize(hud_items.size(), -1);
        }
        for (; next_globe < hud->globes.size() && hud->globes[next_globe].draw_index <= upto; ++next_globe) {
            if (!show_globe) continue;
            auto tex = [&](std::uint64_t key) {
                auto tt = hud_textures.find(key);
                if (tt == hud_textures.end()) {
                    if (!devp) { hud_defer_fail_ = 2; return b3gfx::TextureId(b3gfx::kNone); }   // r9B (no entry made)
                    const auto t = textures.find(key);
                    b3gfx::TextureId id = b3gfx::kNone;
                    if (t != textures.end() && t->second->ok)
                        id = hud_tex_make(*devp, key, *t->second);   // (create_texture with hud_tex_prep off)
                    tt = hud_textures.emplace(key, id).first;
                }
                return tt->second;
            };
            globe_items(hud->globes[next_globe], tex, fw, fh, out_w, out_h, hud->width, hud->height, vs, is, hud_items);
            hud_item_marker.resize(hud_items.size(), -1);
        }
    };
    HudDraw prompt_draw;   // a button draw redrawn from the prompts' atlas (prompt_substitute)
    // a11y.h: HUD COLOUR FILTER's matrix (off: nothing below changes a colour) and SCREEN FLASHES Reduced
    const a11y::ColourFilter colour_filter = a11y::colour_filter(hud_colour_filter);
    const bool filter_on = colour_filter != a11y::ColourFilter::kOff;
    const a11y::Matrix3 filter_m = a11y::daltonize_matrix(colour_filter);
    // SCREEN FLASHES Reduced: the TV static's frames 2..5 drawn from its first frame (no 15 Hz flicker; a11y.h)
    std::uint64_t static_first = 0;
    if (reduce_flashes)
        for (const auto& [key, t] : textures)
            if (t && t->name == a11y::kStaticFirstFrame) { static_first = key; break; }
    bool static_logged = false;
    const auto still_static = [&](std::uint64_t key) {
        if (!reduce_flashes || static_first == 0) return key;
        const auto t = textures.find(key);
        if (t == textures.end() || !a11y::static_frame(t->second->name)) return key;
        if (!static_logged && ++static_stills <= 5) std::printf("[a11y] TV static: %s drawn as %s (still)\n", t->second->name.c_str(), a11y::kStaticFirstFrame);
        static_logged = true;
        return static_first;
    };
    if (filter_on && (prompts || series) && prompt_tex != b3gfx::kNone && prompt_tex_filter != hud_colour_filter && !prompt_atlas.rgba().empty()) {
        std::vector<std::uint8_t> px = prompt_atlas.rgba();
        a11y::remap_pixels(filter_m, px.data(), px.size() / 4);
        if (!devp) { hud_defer_fail_ = 3; return; }   // r9B: the device is needed: left to the render thread
        devp->update_texture(prompt_tex_filtered, prompt_atlas.width(), prompt_atlas.height(), px.data());
        prompt_tex_filter = hud_colour_filter;
    }
    // the title's "Press START button to continue" with START drawn as the device's Start button (prompts.h
    // title_start_swap)
    std::map<std::size_t, HudDraw> title_text, title_glyph;
    // B3NATIVE_HUD_FONT_INDEX, default 1: font_quad_chars through the font's glyph index (prompts.h; the same
    // characters), the indices made once a build per font asked
    static const bool font_index_on = [] { const char* e = std::getenv("B3NATIVE_HUD_FONT_INDEX"); return !(e && *e == '0'); }();
    static const bool font_check = [] { const char* e = std::getenv("B3_HUD_FONT_CHECK"); return e && *e && *e != '0'; }();
    std::vector<std::pair<const HostFont*, FontGlyphIndex>> font_ix;
    const auto quad_chars = [&](const HostFont& f, const HudTexture& t, const std::vector<HudVertex>& tri) {
        if (!font_index_on) return font_quad_chars(f, t, tri);
        const FontGlyphIndex* ix = nullptr;
        for (const auto& [fp, x] : font_ix) if (fp == &f) ix = &x;
        if (!ix) { font_ix.emplace_back(&f, font_glyph_index(f)); ix = &font_ix.back().second; }
        std::u16string chars = font_quad_chars(f, t, tri, *ix);
        if (font_check) {
            static std::atomic<std::uint64_t> checked{0}, bad{0};
            const bool differ = chars != font_quad_chars(f, t, tri);
            if (differ) ++bad;
            const std::uint64_t n = ++checked;
            if (n % 2000 == 0 || (differ && bad.load() <= 5)) {
                std::printf("[b3live] WP-U font chars check (B3_HUD_FONT_CHECK): %llu draws compared, %llu differ\n", (unsigned long long)n,
                            (unsigned long long)bad.load());
                std::fflush(stdout);
            }
        }
        return chars;
    };
    // (title_start_swap's own first test before the characters are asked: it draws nothing then, whatever they are)
    const bool title_swap_can = !((prompt_atlas.device() == PromptDevice::kPlayStation && !prompt_atlas.keys().pad_moved(PadButton::kStart)) ||
                                  prompt_atlas.width() <= 0);
    if (prompts && hud_fonts && prompt_tex != b3gfx::kNone && (title_swap_can || !font_index_on || font_check))
        for (std::size_t di = 0; di < hud->draws.size(); ++di) {
            const HudDraw& d = hud->draws[di];
            if (d.texture == 0 || d.video >= 0 || d.tri.size() < 6 * 26) continue;   // 26: the line's letters
            const auto t = textures.find(d.texture);
            if (t == textures.end() || !t->second) continue;
            for (const HostFont& f : hud_fonts->fonts) {
                if (f.raster != t->second->raster) continue;
                std::vector<HudVertex> text, glyph;
                if (title_start_swap(d.tri, quad_chars(f, *t->second, d.tri), prompt_atlas, text, glyph)) {
                    HudDraw& td = title_text[di];
                    td = d;
                    td.tri = std::move(text);
                    HudDraw& gd = title_glyph[di];
                    gd = d;
                    gd.tri = std::move(glyph);
                    gd.wms = gd.wmt = 1;   // clamp
                    gd.linear = true;
                    gd.tfx_decal = false;
                    gd.tcc = true;
                    if (std::getenv("B3_PROMPT_TRACE"))
                        std::fprintf(stderr, "prompts: draw %zu (%s): the title's START drawn as %s's Start\n", di, t->second->name.c_str(),
                                     prompt_device_name(prompt_device));
                }
                break;
            }
        }
    // prompts.h series_glyphs: with CAR SERIES ON L1 / R1 on, the device's L1 / R1 beside the car pages' series arrows:
    // one more item right after each arrow's draw (title_glyph's steps), from the prompts' atlas
    if (series && prompt_tex != b3gfx::kNone) {
        std::vector<std::size_t> at;
        std::vector<const std::vector<HudVertex>*> arrows;
        for (std::size_t di = 0; di < hud->draws.size(); ++di) {
            const HudDraw& d = hud->draws[di];
            if (d.texture == 0 || d.video >= 0 || d.tri.size() < 6 || title_glyph.count(di)) continue;
            const auto t = textures.find(d.texture);
            if (t == textures.end() || !t->second || t->second->name != kSeriesArrowTexture) continue;
            at.push_back(di);
            arrows.push_back(&d.tri);
        }
        std::vector<std::vector<HudVertex>> glyphs;
        if (!arrows.empty() && b3replay::series_glyphs(arrows, prompt_atlas, glyphs)) {
            for (std::size_t k = 0; k < at.size(); ++k) {
                if (glyphs[k].empty()) continue;
                HudDraw& gd = title_glyph[at[k]];
                gd = hud->draws[at[k]];
                gd.tri = std::move(glyphs[k]);
                gd.wms = gd.wmt = 1;   // clamp
                gd.linear = true;
                gd.tfx_decal = false;
                gd.tcc = true;
            }
            if (series_glyph_frames++ == 0)
                std::printf("[prompts] car series: %s's L1 / R1 drawn beside the series arrows\n", prompt_device_name(prompt_device));
        }
    }
    // menu-font: the ticker (CB3ScrollingText2dObject) lays out only the words inside its clip region (16..624), so in
    // the panel layout, whose bar runs to the window's edges
    std::map<std::size_t, HudDraw> ticker_draw;
    static const bool ticker_43 = std::getenv("B3_TICKER_43") != nullptr;
    if (panels && hud_fonts && !ticker_43)
        for (std::size_t di = 0; di < hud->draws.size(); ++di) {
            const HudDraw& d = hud->draws[di];
            if (d.texture == 0 || d.video >= 0 || d.tri.empty() || d.object < 0 || std::size_t(d.object) >= hud->objects.size()) continue;
            const HudObject& o = hud->objects[std::size_t(d.object)];
            if (o.ticker_font == 0 || !hud_in_clip_region(d, right)) continue;
            const auto t = textures.find(d.texture);
            if (t == textures.end() || !t->second || t->second->raster != o.ticker_font || t->second->w <= 0 || t->second->h <= 0) continue;
            bool first = true;
            for (const auto& [k, td] : ticker_draw) first = first && td.object != d.object;
            HudDraw& td = ticker_draw[di];
            td = d;
            td.tri.clear();
            if (!first) continue;
            const HostFont* f = nullptr;
            for (const HostFont& hf : hud_fonts->fonts) if (hf.raster == o.ticker_font) f = &hf;
            static const bool check = std::getenv("B3_TICKER_CHECK") != nullptr;
            if (check && f) {   // the layout at ext 0 against the game's own draw(s) of the object
                std::vector<HudVertex> mine, game;
                hud_ticker_layout(o, *f, float(t->second->tw) / float(t->second->w), float(t->second->th) / float(t->second->h), 0.0f,
                                  d.tri[0].rgba, d.tri[0].z, mine);
                game = d.tri;
                const auto solid = [](std::vector<HudVertex>& v) {   // the triangles with an area (strip joins dropped)
                    std::vector<HudVertex> o2;
                    for (std::size_t k = 0; k + 2 < v.size(); k += 3) {
                        const float ar = (v[k + 1].x - v[k].x) * (v[k + 2].y - v[k].y) - (v[k + 2].x - v[k].x) * (v[k + 1].y - v[k].y);
                        if (std::fabs(ar) > 1e-4f) o2.insert(o2.end(), v.begin() + std::ptrdiff_t(k), v.begin() + std::ptrdiff_t(k + 3));
                    }
                    v.swap(o2);
                };
                solid(mine);
                solid(game);
                float dx = 0, duv = 0;
                for (std::size_t k = 0; k < std::min(mine.size(), game.size()); ++k) {
                    dx = std::max({dx, std::fabs(mine[k].x - game[k].x), std::fabs(mine[k].y - game[k].y)});
                    duv = std::max({duv, std::fabs(mine[k].u - game[k].u), std::fabs(mine[k].v - game[k].v)});
                }
                std::fprintf(stderr, "ticker check: scroll %.3f: %zu vertices laid out, %zu drawn; max |dxy| %.4f |duv| %.6f\n",
                             double(o.ticker_scroll), mine.size(), game.size(), double(dx), double(duv));
            }
            if (!f || !hud_ticker_layout(o, *f, float(t->second->tw) / float(t->second->w), float(t->second->th) / float(t->second->h), ext,
                                         d.tri[0].rgba, d.tri[0].z, td.tri)) {
                ticker_draw.erase(di);   // no record: the game's draw as it is
                continue;
            }
            td.scissor[0] = int(std::lround(float(d.scissor[0]) - ext));
            td.scissor[2] = int(std::lround(float(d.scissor[2]) + ext));
        }
    // accessibility, HUD SIZE; a11y.h: the race HUD's components scaled about their EHUDAlign anchors. Per draw: its
    // group or -1 (drawn as the game has it).
    std::vector<int> size_group;
    std::vector<a11y::Part> size_parts;
    const float size_want = a11y::hud_size_scale(hud_size);
    if (size_want > 1.0f && !frontend && !hud->split && !hud_overlay_panels(*hud)) {
        const int nc = int(hud->components.size());
        size_group.assign(hud->draws.size(), -1);
        size_parts.assign(std::size_t(nc) + 1, a11y::Part{});   // the components, then the EA TRAX panel, then the free texts
        std::vector<float> group_shift(size_parts.size(), 0.0f);
        std::map<int, int> text_group;   // object -> group (free stylised texts)
        for (std::size_t di = 0; di < hud->draws.size(); ++di) {
            const HudDraw& d = hud->draws[di];
            if (d.tri.empty() || (d.rgb_masked && !d.alpha_only) || int(d.fbw) * 64 != hud->width) continue;
            if (d.scissor[2] < d.scissor[0] || d.scissor[3] < d.scissor[1] || d.marker >= 0 || d.video >= 0) continue;
            a11y::Box b, inner;   // inner: without the vertices on a 4:3 edge (they stay at the window's edge)
            bool edge = false;
            for (const HudVertex& hv : d.tri) {
                b.add(hv.x, hv.y);
                const bool at_edge = std::fabs(hv.x) < 0.5f || std::fabs(hv.x - right) < 0.5f;
                edge = edge || at_edge;
                if (!at_edge) inner.add(hv.x, hv.y);
            }
            // (as the draw loop: wholly outside its PS2 scissor, nothing drawn)
            if (b.x1 <= float(d.scissor[0]) || b.x0 >= float(d.scissor[2] + 1) || b.y1 <= float(d.scissor[1]) || b.y0 >= float(d.scissor[3] + 1)) continue;
            // bands and fills across the screen (both 4:3 edges, or most of its width) stay
            if (b.x1 - b.x0 > 0.75f * right || (b.x0 < 0.5f && b.x1 > right - 0.5f)) continue;
            int g = -1;
            float shift = 0.0f;
            if (trax_group(d)) {
                if (edge || (di < overlay_vertexwise.size() && overlay_vertexwise[di])) continue;
                g = nc;
                shift = ext > 0 ? -ext : 0.0f;
            } else {
                if (di < overlay_shift.size() && overlay_shift[di] != 0.0f) continue;   // the pause menu's panels (menus stay)
                if (d.object < 0 || std::size_t(d.object) >= hud->objects.size()) continue;
                const HudObject& ob = hud->objects[std::size_t(d.object)];
                const int c = ob.component;
                if ((c < 0 || c >= nc) && ob.pc == kStylisedTextRender && !edge) {   // a free message text: its own group
                    auto [tg, fresh] = text_group.emplace(d.object, int(size_parts.size()));
                    if (fresh) { size_parts.emplace_back(); group_shift.push_back(0.0f); }
                    if (ext > 0) {   // (it moves with no anchor in the wide layout, unless its object has a side)
                        const auto a = anchor.find(d.object);
                        if (a != anchor.end() && a->second != 0 && !hud_in_clip_region(d, right)) continue;
                    }
                    g = tg->second;
                    size_group[di] = g;
                    b.x0 = std::max(b.x0, float(d.scissor[0]));
                    b.x1 = std::min(b.x1, float(d.scissor[2] + 1));
                    b.y0 = std::max(b.y0, float(d.scissor[1]));
                    b.y1 = std::min(b.y1, float(d.scissor[3] + 1));
                    size_parts[std::size_t(g)].box.add(b);
                    continue;
                }
                if (c < 0 || c >= nc || hud->components[std::size_t(c)].align < 0 || hud->components[std::size_t(c)].align > 8) continue;
                // align 8 (absolute): the race's messages (TAKEDOWN, TAILGATING, AFTERTOUCH ...; the markers over cars
                // are left out above): scaled about their own centre
                const bool absolute = hud->components[std::size_t(c)].align == 8;
                if (ext > 0 && !absolute) shift = (2.0f * hud->components[std::size_t(c)].fx - 1.0f) * ext;
                // the shift the draw loop gives it: its object's side anchor (the wide layout's edge pieces: the POS /
                // LAP panels' bars) or its component's; a draw that does not move with its component stays
                float moved = shift;
                if (ext > 0 && !hud_in_clip_region(d, right)) {
                    const auto a = anchor.find(d.object);
                    if (a != anchor.end() && a->second != 0) moved = float(a->second) * ext;
                }
                if (std::fabs(moved - shift) > 0.5f) continue;
                // an edge piece (a panel's bar laid to the 4:3 edge) only in a side / corner component (textured: an
                // untextured edge fill stretches in proportion in the wide layout)
                if (edge && (absolute || hud->components[std::size_t(c)].fx == 0.5f || d.texture == 0)) continue;
                g = c;
            }
            // its box where it lands, inside its scissor (an edge piece: its inner part, x)
            if (edge && !inner.empty()) { b.x0 = inner.x0; b.x1 = inner.x1; }
            b.x0 = std::max(b.x0, float(d.scissor[0])) + shift;
            b.x1 = std::min(b.x1, float(d.scissor[2] + 1)) + shift;
            b.y0 = std::max(b.y0, float(d.scissor[1]));
            b.y1 = std::min(b.y1, float(d.scissor[3] + 1));
            size_group[di] = g;
            size_parts[std::size_t(g)].box.add(b);
            group_shift[std::size_t(g)] = shift;
        }
        a11y::Box rect;   // the HUD rect (CB3HUD +0x48 / +0x50), else the raster
        if (hud->hud_rect[2] > hud->hud_rect[0] && hud->hud_rect[3] > hud->hud_rect[1]) {
            rect.add(hud->hud_rect[0], hud->hud_rect[1]);
            rect.add(hud->hud_rect[2], hud->hud_rect[3]);
        } else {
            rect.add(0, 0);
            rect.add(right, float(hud->height));
        }
        a11y::Box bounds;   // the visible 2D area: the window (the 4:3 box when the layout is 4:3)
        bounds.add(-ext, 0.0f);
        bounds.add(right + ext, float(hud->height));
        for (std::size_t g = 0; g < size_parts.size(); ++g) {
            a11y::Part& p = size_parts[g];
            if (p.box.empty()) continue;
            if ((g < std::size_t(nc) && hud->components[g].align == 8) || g > std::size_t(nc)) {   // a message: its own centre
                p.pivot.x = 0.5f * (p.box.x0 + p.box.x1);
                p.pivot.y = 0.5f * (p.box.y0 + p.box.y1);
                p.message = true;
            } else if (g < std::size_t(nc)) {   // its anchor in the HUD rect (kept inside the window: the race HUD's
                                                // bottom anchors lie below the raster, y 458 of 448)
                const HudComponent& hc = hud->components[g];
                p.pivot = a11y::anchor_pivot(hc.fx, hc.fy, rect, group_shift[g]);
                p.pivot.x = std::clamp(p.pivot.x, bounds.x0, bounds.x1);
                p.pivot.y = std::clamp(p.pivot.y, bounds.y0, bounds.y1);
                p.message = hc.fx == 0.5f && hc.fy == 0.5f;
            } else {   // the EA TRAX panel: its own bottom-left corner (it sits at the window's left edge); a passing
                       // popup, it gives way to the steady HUD (the speedometer in its row)
                p.pivot.x = p.box.x0;
                p.pivot.y = p.box.y1;
                p.message = true;
            }
            p.scale = a11y::fit_scale(p.box, p.pivot, size_want, bounds);
        }
        a11y::resolve_overlaps(size_parts, 2.0f);
        static const bool size_trace = std::getenv("B3_HUD_SIZE_TRACE") != nullptr;   // read once
        if (size_trace)
            for (std::size_t g = 0; g < size_parts.size(); ++g) {
                const a11y::Part& p = size_parts[g];
                if (p.box.empty()) continue;
                const HudComponent* hc = g < std::size_t(nc) ? &hud->components[g] : nullptr;
                std::fprintf(stderr, "hud size: %s %08x align %d (%.1f, %.1f) box %.1f,%.1f-%.1f,%.1f pivot %.1f,%.1f scale %.3f of %.3f%s\n",
                             hc ? "component" : g == std::size_t(nc) ? "EA TRAX" : "text", hc ? hc->addr : 0U, hc ? hc->align : -1, hc ? double(hc->fx) : 0.0,
                             hc ? double(hc->fy) : 0.0, double(p.box.x0), double(p.box.y0), double(p.box.x1), double(p.box.y1),
                             double(p.pivot.x), double(p.pivot.y), double(p.scale), double(size_want), p.message ? " (message)" : "");
            }
    }
    // the draws in order, a title glyph's step right after its text's
    std::vector<std::pair<std::size_t, bool>> steps;
    steps.reserve(hud->draws.size() + title_glyph.size());
    for (std::size_t di = 0; di < hud->draws.size(); ++di) {
        steps.emplace_back(di, false);
        if (title_glyph.count(di)) steps.emplace_back(di, true);
    }
    // a one-entry memo in front of hud_textures (the plain path below): an entry's id never changes once made (entries
    // are only added, by emplace, during the build), so the last key's id is the id find gives
    std::uint64_t tex_memo_key = 0;
    b3gfx::TextureId tex_memo_id = b3gfx::kNone;
    bool tex_memo = false;
    if (sect_on) { sect_t[2] = b3perf::now_ns(); sect_c[2] = hud_thread_cpu_ns(); }
    std::uint64_t part_mark = sect_t[2];   // the draws' parts (wall): the time since the mark goes to part_at's part
    int part_at = 0;
    std::uint64_t part_max = 0;   // B3_HUD_SECT_EVERY: the longest single part, its part and draw
    int part_max_at = -1;
    std::size_t part_di = 0, part_max_di = 0;
    const auto part_to = [&](int next) {
        const std::uint64_t now = b3perf::now_ns();
        sect_part[part_at] += now - part_mark;
        if (now - part_mark > part_max) { part_max = now - part_mark; part_max_at = part_at; part_max_di = part_di; }
        part_mark = now;
        part_at = next;
    };
    for (const auto& [di, glyph_step] : steps) {
        if (sect_on) part_to(0);
        part_di = di;
        place_globes(di);
        if (hud_defer_fail_) return;   // r9B: a globe texture not made yet
        const HudDraw* dp = &hud->draws[di];
        bool prompt_sub = false;
        if (glyph_step) {
            dp = &title_glyph[di];
            prompt_sub = true;   // its UVs point into the prompts' atlas
        } else if (const auto tt = title_text.find(di); tt != title_text.end()) {
            dp = &tt->second;
        } else if (const auto tk = ticker_draw.find(di); tk != ticker_draw.end()) {
            dp = &tk->second;   // menu-font: the ticker laid out over the wide strip
        } else if (prompts && dp->texture != 0 && dp->video < 0) {
            const auto t = textures.find(dp->texture);
            if (t != textures.end() && prompt_texture(t->second->name)) {
                std::vector<HudVertex> tri;
                // the 2D's units in the 4:3 box (an x unit over a y unit: 448 / 480), so a round button stays round (0
                // in the split-screen own layout: split_hud places the 2D with its own scale)
                const float unit_aspect = hud_split_pass_ ? 0.0f : (4.0f / 3.0f) * float(hud->height) / float(hud->width);
                prompt_sub = prompt_substitute(t->second->name, t->second->w, t->second->h, dp->tri, prompt_atlas, tri, unit_aspect);
                if (prompt_sub) {
                    prompt_draw = *dp;
                    prompt_draw.tri = std::move(tri);
                    dp = &prompt_draw;
                } else if (std::getenv("B3_PROMPT_TRACE")) {
                    std::fprintf(stderr, "prompts: draw %zu of %s (%zu triangles) kept: not a known piece\n", di, t->second->name.c_str(), dp->tri.size() / 3);
                }
            }
        }
        const HudDraw& d = *dp;
        if (dbg) {
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            for (const auto& v : d.tri) { x0 = std::min(x0, v.x); x1 = std::max(x1, v.x); y0 = std::min(y0, v.y); y1 = std::max(y1, v.y); }
            const auto t = textures.find(d.texture);
            std::fprintf(stderr, "hud draw %zu: video %d decal %d tex %dx%d ok %d: %zu tris tex %016llx (%s) clamp %d%d lin %d tcc %d alpha %02X abe %d aonly %d rgbmask %d fbp %u fbw %u scissor %d,%d-%d,%d box %.1f,%.1f-%.1f,%.1f rgba %02x%02x%02x%02x uv %.3f,%.3f\n",
                         std::size_t(di), d.video, int(d.tfx_decal), t != textures.end() && t->second ? t->second->img_w : 0,
                         t != textures.end() && t->second ? t->second->img_h : 0, t != textures.end() && t->second ? int(t->second->ok) : -1,
                         d.tri.size() / 3, (unsigned long long)d.texture, t != textures.end() ? t->second->name.c_str() : "-", d.wms, d.wmt, d.linear, d.tcc, d.alpha, d.abe, d.alpha_only,
                         d.rgb_masked, d.fbp, d.fbw, d.scissor[0], d.scissor[1], d.scissor[2], d.scissor[3], x0, y0, x1, y1,
                         d.tri.empty() ? 0 : d.tri[0].rgba[0], d.tri.empty() ? 0 : d.tri[0].rgba[1], d.tri.empty() ? 0 : d.tri[0].rgba[2],
                         d.tri.empty() ? 0 : d.tri[0].rgba[3], d.tri.empty() ? 0.0 : double(d.tri[0].u), d.tri.empty() ? 0.0 : double(d.tri[0].v));
            if (std::getenv("B3HUD_DEBUG_V"))
                for (std::size_t vi = 0; vi < d.tri.size(); ++vi)
                    std::fprintf(stderr, "    v%zu %.2f,%.2f uv %.4f,%.4f rgba %02x%02x%02x%02x\n", vi, double(d.tri[vi].x), double(d.tri[vi].y), double(d.tri[vi].u),
                                 double(d.tri[vi].v), d.tri[vi].rgba[0], d.tri[vi].rgba[1], d.tri[vi].rgba[2], d.tri[vi].rgba[3]);
            if (d.object >= 0 && std::size_t(d.object) < hud->objects.size()) {
                const HudObject& o = hud->objects[std::size_t(d.object)];
                const HudComponent* hc = o.component >= 0 ? &hud->components[std::size_t(o.component)] : nullptr;
                std::fprintf(stderr, "  object %08x callback %08x component %08x align %d (%.2f, %.2f)\n", o.addr, o.pc,
                             hc ? hc->addr : 0U, hc ? hc->align : -1, hc ? double(hc->fx) : 0.0, hc ? double(hc->fy) : 0.0);
            }
        }
        if (d.tri.empty() || (d.rgb_masked && !d.alpha_only)) continue;
        if (int(d.fbw) * 64 != hud->width) continue;   // Gt2d's passes into small offscreen targets (effects) [L]
        // an empty GS scissor (SetClipRegion 0x217A20 writes x 0..-1, y -1..0 for a region off the raster [C]) draws
        // nothing
        if (d.scissor[2] < d.scissor[0] || d.scissor[3] < d.scissor[1]) continue;
        // the draw's x extent below (dlo / dhi) and its edge-piece test (fe3, below) come from this one pass over the
        // vertices
        float dlo = 1e30f, dhi = -1e30f;   // the draw's extent (one object's run of one state)
        bool edge_piece_any = false;
        // a draw as the frame has it (no substitute): its extent pass and its vertex run kept in the cache's slot
        HudCacheSlot* const cslot = run && !glyph_step && dp == &hud->draws[di] ? &hc.next[di] : nullptr;
        const HudCacheSlot* const pslot = cslot && req[di] ? &hc.slots[di] : nullptr;
        {   // a draw wholly outside its PS2 scissor drew nothing there [C GS]; the wide layout's widened scissor showed
            // it -- the pause menu's options parked left of the 4:3 screen before they slide in
            float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
            if (pslot && pslot->ext_ok && cache_count) ++hcs.ext_hits[fe_i];
            if (pslot && pslot->ext_ok && cache_use) {   // the same vertices: the same extent
                x0 = pslot->x0; x1 = pslot->x1; y0 = pslot->y0; y1 = pslot->y1;
                edge_piece_any = pslot->edge_any;
            } else if (hud_fast3_on && ext_r05.ok) {   // B3NATIVE_HUD_FAST3: the same tests on the bits
                std::uint32_t bx0 = hb_bits(x0), bx1 = hb_bits(x1), by0 = hb_bits(y0), by1 = hb_bits(y1);
                const std::uint32_t c05 = hb_bits(0.5f);
                const bool fz = hb_fz();
                for (const HudVertex& hv : d.tri) {
                    const std::uint32_t xb = hb_bits(hv.x), yb = hb_bits(hv.y);
                    if (hb_lt(xb, bx0, fz)) bx0 = xb;   // std::min(x0, hv.x)
                    if (hb_lt(bx1, xb, fz)) bx1 = xb;   // std::max(x1, hv.x)
                    if (hb_lt(yb, by0, fz)) by0 = yb;
                    if (hb_lt(by1, yb, fz)) by1 = yb;
                    edge_piece_any = edge_piece_any || hb_abs_lt(xb, c05) || hb_near(xb, ext_r05, fz);
                }
                x0 = hb_float(bx0); x1 = hb_float(bx1); y0 = hb_float(by0); y1 = hb_float(by1);
                g_hf3_ext.fetch_add(1, std::memory_order_relaxed);
                if (hud_fast3_check) {   // (B3_HUD_LOOP_CHECK: the float pass too, compared bit for bit)
                    float a0 = 1e30f, a1 = -1e30f, b0 = 1e30f, b1 = -1e30f;
                    bool ea = false;
                    for (const HudVertex& hv : d.tri) {
                        a0 = std::min(a0, hv.x); a1 = std::max(a1, hv.x);
                        b0 = std::min(b0, hv.y); b1 = std::max(b1, hv.y);
                        ea = ea || std::fabs(hv.x) < 0.5f || std::fabs(hv.x - right) < 0.5f;
                    }
                    g_hf3_ext_checked.fetch_add(1, std::memory_order_relaxed);
                    if (hb_bits(a0) != bx0 || hb_bits(a1) != bx1 || hb_bits(b0) != by0 || hb_bits(b1) != by1 || ea != edge_piece_any)
                        g_hf3_ext_bad.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                for (const HudVertex& hv : d.tri) {
                    x0 = std::min(x0, hv.x); x1 = std::max(x1, hv.x);
                    y0 = std::min(y0, hv.y); y1 = std::max(y1, hv.y);
                    edge_piece_any = edge_piece_any || std::fabs(hv.x) < 0.5f || std::fabs(hv.x - right) < 0.5f;
                }
            }
            if (cslot) {
                cslot->ext_ok = true;
                cslot->x0 = x0; cslot->x1 = x1; cslot->y0 = y0; cslot->y1 = y1;
                cslot->edge_any = edge_piece_any;
            }
            if (x1 <= float(d.scissor[0]) || x0 >= float(d.scissor[2] + 1) || y1 <= float(d.scissor[1]) ||
                y0 >= float(d.scissor[3] + 1))
                continue;
            dlo = x0;
            dhi = x1;
        }
        if (sect_on) part_to(3);
        b3gfx::DrawItem it;
        it.overlay = true;
        it.shading = b3gfx::Shading::kTrack;
        it.track_type = 0;
        it.textured = d.texture != 0;
        it.texture = b3gfx::kNone;
        if (d.video >= 0 && std::size_t(d.video) < hud->videos.size()) {
            if (!devp && !fe_prep) { hud_defer_fail_ = 4; return; }   // r9B: the device is needed: left to the render thread
            // a movie's tiles: its captured picture (a dynamic texture per guest picture buffer), else the placeholder
            // (no picture in the capture: a file captured without B3PORT_SCENE_MOVIE)
            const HudVideo& hv = hud->videos[std::size_t(d.video)];
            it.textured = true;
            if (!devp) {   // the worker: the slot's texture made already (hud_prefetch), its upload queued
                const bool pic = hv.picture && show_movies;
                const auto ti = pic ? movie_tex.find(hv.pic) : movie_tex.end();
                if (pic ? ti == movie_tex.end() || ti->second == b3gfx::kNone : movie_placeholder == b3gfx::kNone) { hud_defer_fail_ = 4; return; }
                if (pic) {
                    // what the texture holds when this draw would have been made: the build's last job for it, else
                    // movie_up
                    std::shared_ptr<const HudPicture> held;
                    bool queued = false;
                    for (auto j = tex_jobs.rbegin(); j != tex_jobs.rend(); ++j)
                        if (j->kind == 0 && j->key == hv.pic) { held = j->pic; queued = true; break; }
                    if (!queued) { const auto u = movie_up.find(hv.pic); if (u != movie_up.end()) held = u->second; }
                    if (held != hv.picture) {
                        HudTexJob job;
                        job.kind = 0;
                        job.key = hv.pic;
                        job.pic = hv.picture;
                        tex_jobs.push_back(std::move(job));
                    }
                    it.texture = ti->second;
                } else {
                    it.texture = movie_placeholder;
                    it.repeat_u = it.repeat_v = true;
                }
            } else if (hv.picture && show_movies) {
                b3gfx::TextureId& id = movie_tex.emplace(hv.pic, b3gfx::kNone).first->second;
                auto& up = movie_up[hv.pic];
                if (up != hv.picture || id == b3gfx::kNone) {
                    movie_texture(*devp, id, *hv.picture);
                    up = hv.picture;
                    ++movie_epoch_;   // a build made ahead before this no longer knows what the slot holds
                }
                it.texture = id;
            } else {
                if (movie_placeholder == b3gfx::kNone) {
                    // dark slate with diagonal stripes, every 16th texel: plainly not game art (2 x 2 repeats over a
                    // movie)
                    std::vector<std::uint8_t> px(64 * 64 * 4);
                    for (int y = 0; y < 64; ++y)
                        for (int x = 0; x < 64; ++x) {
                            const bool stripe = ((x + y) & 15) < 3;
                            std::uint8_t* q = px.data() + 4 * (y * 64 + x);
                            q[0] = stripe ? 70 : 34; q[1] = stripe ? 76 : 38; q[2] = stripe ? 92 : 50; q[3] = 255;
                        }
                    movie_placeholder = devp->create_texture({b3gfx::TextureLevel{64, 64, px.data()}});
                }
                it.texture = movie_placeholder;
                it.repeat_u = it.repeat_v = true;
            }
            if (it.texture == b3gfx::kNone) continue;
        } else if (prompt_sub) {
            it.texture = filter_on && prompt_tex_filter == hud_colour_filter ? prompt_tex_filtered : prompt_tex;   // our glyphs (the UVs point into the atlas)
            if (it.texture == b3gfx::kNone) continue;
        } else if (d.texture != 0 && filter_on) {   // HUD COLOUR FILTER's copy of the texture
            const std::uint64_t key = still_static(d.texture);
            auto tt = hud_textures_filtered.find({key, hud_colour_filter});
            if (tt == hud_textures_filtered.end()) {
                if (!devp) { hud_defer_fail_ = 5; return; }   // r9B: the device is needed: left to the render thread
                const auto t = textures.find(key);
                b3gfx::TextureId id = b3gfx::kNone;
                if (t != textures.end() && t->second->ok) {
                    std::vector<std::uint8_t> px = t->second->rgba;
                    a11y::remap_pixels(filter_m, px.data(), px.size() / 4);
                    id = devp->create_texture({b3gfx::TextureLevel{t->second->img_w, t->second->img_h, px.data()}});
                }
                tt = hud_textures_filtered.emplace(std::make_pair(key, hud_colour_filter), id).first;
            }
            it.texture = tt->second;
            if (it.texture == b3gfx::kNone) continue;
        } else if (d.texture != 0) {
            const std::uint64_t key = still_static(d.texture);   // (d.texture unless SCREEN FLASHES Reduced)
            if (tex_memo && tex_memo_key == key) {   // the id hud_textures holds for it
                it.texture = tex_memo_id;
            } else {
                auto tt = hud_textures.find(key);
                if (tt == hud_textures.end()) {
                    if (!devp) { hud_defer_fail_ = 6; return; }   // r9B: the device is needed: left to the render thread
                    const auto t = textures.find(key);
                    b3gfx::TextureId id = b3gfx::kNone;
                    if (t != textures.end() && t->second->ok) {
                        id = hud_tex_make(*devp, key, *t->second);   // (create_texture with hud_tex_prep off)
                        if (const char* dir = std::getenv("B3HUD_TEXDIR"))   // the decoded rasters as PNG
                            b3asset::write_png_rgba(std::string(dir) + "/" + t->second->name + "_" + std::to_string(t->second->palette) + ".png",
                                                    t->second->img_w, t->second->img_h, t->second->rgba.data());
                    }
                    tt = hud_textures.emplace(key, id).first;
                }
                it.texture = tt->second;
                tex_memo = true;
                tex_memo_key = key;
                tex_memo_id = tt->second;
            }
            if (it.texture == b3gfx::kNone) continue;   // a raster the capture could not decode
        }
        if (sect_on) part_to(4);
        it.gs_alpha = d.alpha;
        it.overlay_blend = d.abe;
        it.alpha_only = d.alpha_only;
        it.point_sample = !d.linear;
        if (hud_sharp && mag >= 2.0f && d.linear && d.texture != 0 && !glyph_step) {
            const auto t = textures.find(d.texture);
            const std::string& n = t != textures.end() ? t->second->name : std::string();
            it.sharp_alpha = n.size() >= 4 && n.compare(n.size() - 4, 4, "Font") == 0;   // GlobalFont, HeadFont, SmallFont
            // SmallFont's strokes are thinner than a texel in places, and a 0.5 cut broke them up (y, v, w, k at 2560 x
            // 1440)
            static const float env_level = [] { const char* e = std::getenv("B3_SMALLFONT_LEVEL"); return e ? float(std::atof(e)) : -1.0f; }();
            // menu-font: SmallFont is the menus' thin light font (128 x 128, 1-texel strokes, diagonals split over two
            // texels).
            if (n == "SmallFont")
                it.sharp_level = env_level > 0.0f ? env_level
                                                  : std::clamp(std::min(small_font_level, 1.0f - kSmallFontMinStrokePx / (2.0f * mag)), 0.1f, 0.5f);
        }
        // CLAMP_1 REPEAT (WMS / WMT 0; REGION_REPEAT 3 taken as repeat): the GS wraps at 2^TW, the GPU at the decoded
        // width, the same for the rasters that use it (BoostBits 64 x 64 [C])
        if (d.video < 0) {
            it.repeat_u = d.texture != 0 && (d.wms == 0 || d.wms == 3);
            it.repeat_v = d.texture != 0 && (d.wmt == 0 || d.wmt == 3);
        }
        // the component's anchor shift (wide layout): its frame's place in the HUD rect, fx 0 / 0.5 / 1
        float shift = 0;
        if (ext > 0 && d.object >= 0 && std::size_t(d.object) < hud->objects.size()) {
            const int c = hud->objects[std::size_t(d.object)].component;
            if (c >= 0 && hud->components[std::size_t(c)].align >= 0 && hud->components[std::size_t(c)].align < 8)
                shift = (2.0f * hud->components[std::size_t(c)].fx - 1.0f) * ext;
        }
        // trax_group(d) once per draw (it was asked up to 3 times: a pure function of d, the textures and trax_box,
        // none of which change during the build); asked only where it was (ext > 0)
        const bool in_trax = ext > 0 && trax_group(d);
        const bool trax = ext > 0 && !lay_fe && (in_trax || (di < overlay_shift.size() && overlay_shift[di] != 0.0f));
        if (trax) shift = in_trax ? -ext : overlay_shift[di];
        // the menus' EA TRAX panel goes to the window's bottom-left corner too, whole (not through the front end's band
        // / panel rules)
        const bool trax_fe = ext > 0 && lay_fe && in_trax;
        if (trax_fe) shift = -ext;
        // (dlo / dhi: from the scissor test's pass above, natperf R2) wide1: the front end's rules (hud_frontend_rule)
        const HudFrontendRule fe = panels ? plan.rule[di] : lay_fe && ext > 0 ? hud_frontend_rule(d, right) : HudFrontendRule{};
        const bool fe_extends = fe.extends();
        if (fe.tile) it.repeat_u = true;   // the garage's static tiles over the added width
        float sc0 = float(d.scissor[0]), sc2 = float(d.scissor[2] + 1);
        const bool clip_region = hud_in_clip_region(d, right);
        int side = 0;
        if (ext > 0 && !clip_region && !lay_fe) {
            const auto a = anchor.find(d.object >= 0 ? d.object : -2 - int(di));
            if (a != anchor.end() && !trax) side = a->second;
        }
        if (ext > 0 && (!lay_fe || fe_extends || trax_fe)) {   // the full-width scissor widens with the output
            sc0 = sc0 <= 0.0f ? -ext : sc0 + shift;
            sc2 = sc2 >= right ? right + ext : sc2 + shift;
            // fe3: a draw that moves whole with a side-aligned component (no edge piece, no object anchor) keeps the
            // PS2's clip on its far side, moved with it: what lay past the 4:3 edge was never on screen.
            const bool edge_piece = edge_piece_any;   // from the scissor test's pass (the same || over d.tri)
            if (!lay_fe && !clip_region && side == 0 && !edge_piece) {
                if (shift < 0.0f && sc2 > right + shift) sc2 = right + shift;
                if (shift > 0.0f && sc0 < shift) sc0 = shift;
            }
        }
        float sy0 = float(d.scissor[1]), sy1 = float(d.scissor[3] + 1);
        // a scaled draw's clip sides inside the window scale with it (a clip region, the far-side clip above); the
        // window's own edges stay
        const a11y::Part* size_part = di < size_group.size() && size_group[di] >= 0 ? &size_parts[std::size_t(size_group[di])] : nullptr;
        if (size_part && size_part->scale == 1.0f) size_part = nullptr;
        if (size_part) {
            const a11y::Pivot& pv = size_part->pivot;
            const float s = size_part->scale;
            if (sc0 > -ext + 0.5f) sc0 = std::max(-ext, a11y::scale_about(sc0, pv.x, s));
            if (sc2 < right + ext - 0.5f) sc2 = std::min(right + ext, a11y::scale_about(sc2, pv.x, s));
            if (sy0 > 0.5f) sy0 = std::max(0.0f, a11y::scale_about(sy0, pv.y, s));
            if (sy1 < float(hud->height) - 0.5f) sy1 = std::min(float(hud->height), a11y::scale_about(sy1, pv.y, s));
        }
        it.scissor[0] = (1.0f - fw) / 2 + fw * sc0 / float(hud->width);
        it.scissor[1] = (1.0f - fh) / 2 + fh * sy0 / float(hud->height);
        it.scissor[2] = (1.0f - fw) / 2 + fw * sc2 / float(hud->width);
        it.scissor[3] = (1.0f - fh) / 2 + fh * sy1 / float(hud->height);
        // column-major: x' = sx x - fw + 1 / out_w, y' = fh - sy y - 1 / out_h (clip space, y up)
        const float hx = out_w > 0 ? 1.0f / float(out_w) : 0.5f * sx, hy = out_h > 0 ? 1.0f / float(out_h) : 0.5f * sy;
        float m[16] = {sx, 0, 0, 0, 0, -sy, 0, 0, 0, 0, 1, 0, -fw + hx, fh - hy, 0.5f, 1};
        std::memcpy(it.model, m, sizeof m);
        it.first_index = std::uint32_t(is.size());
        // SCREEN FLASHES Reduced -- a full-screen bright fill's lift capped (a11y.h flash_cut)
        a11y::FlashCut flash;
        if (reduce_flashes && d.video < 0) {
            const a11y::FlashDraw fd = hud_flash_draw(*hud, d, textures);
            flash = a11y::flash_cut(fd);
            if (flash.factor < 1.0f && ++flash_cuts <= 20)
                std::printf("[a11y] screen flash capped: a white fill over %.0f%% of the screen, light %.2f, x %.2f%s\n",
                            double(fd.coverage) * 100.0, double(fd.light), double(flash.factor),
                            flash_cuts == 20 ? " (the rest not logged)" : "");
        }
        // a draw inside a clip region narrower than the raster (Gt2d's SetClipRegion: the car pages' list of thumbnail
        // cars, scissor 32..159) moves with that region (its component's shift, as sc0 / sc2 above)
        const std::size_t per = d.tri.size() % 6 == 0 ? 6 : 3;
        std::vector<ScreenBox>* pieces = glyph_step ? nullptr : &hud_draw_pieces[di];
        if (sect_on) part_to(1);
        // the plain loop as a lambda; hud_fast_vertices below is its race-HUD case without the per-vertex reloads and
        // the divide
        const auto plain_vertices = [&]() {
        std::size_t piece = 0, in_piece = 0;   // vi / per, vi % per
        // a textured triangle's x extent once per triangle (it was taken again for each of its vertices), only when its
        // vertices' x are all non-NaN
        std::size_t tri_t0 = std::size_t(-1);
        bool tri_ok = false;
        float tri_lo = 0.0f, tri_hi = 0.0f;
        for (std::size_t vi = 0; vi < d.tri.size(); ++vi) {
            const HudVertex& hv = d.tri[vi];
            b3gfx::Vertex v{};
            v.pos[0] = hv.x;
            v.uv[0] = hv.u;
            v.uv[1] = hv.v;
            if (trax_fe) {
                v.pos[0] = hv.x - ext;
            } else if (ext > 0 && lay_fe) {
                hud_frontend_vertex(d, fe, vi, right, ext, it.repeat_u || it.repeat_v, v.pos[0], v.uv[0], v.uv[1]);
            } else if (ext > 0) {
                // the edge pieces the game lays to the 4:3 box's edge (exactly at x 0 / 640) reach the output's edge
                const std::size_t t0 = vi - vi % 3;
                float lo = dlo, hi = dhi;
                if (d.texture != 0) {
                    if (t0 != tri_t0) {   // the triangle's extent, once
                        tri_t0 = t0;
                        tri_ok = true;
                        for (std::size_t k = t0; k < t0 + 3 && k < d.tri.size(); ++k) tri_ok = tri_ok && !std::isnan(d.tri[k].x);
                        if (tri_ok) {
                            tri_lo = tri_hi = d.tri[t0].x;
                            for (std::size_t k = t0 + 1; k < t0 + 3 && k < d.tri.size(); ++k) {
                                tri_lo = std::min(tri_lo, d.tri[k].x);
                                tri_hi = std::max(tri_hi, d.tri[k].x);
                            }
                        }
                    }
                    if (tri_ok) {
                        lo = tri_lo;
                        hi = tri_hi;
                    } else {
                        lo = hi = hv.x;
                        for (std::size_t k = t0; k < t0 + 3 && k < d.tri.size(); ++k) { lo = std::min(lo, d.tri[k].x); hi = std::max(hi, d.tri[k].x); }
                    }
                }
                const bool tl = std::fabs(lo) < 0.5f, tr = std::fabs(hi - right) < 0.5f;
                float dx = side != 0 ? float(side) * ext : shift;
                if (trax && di < overlay_vertexwise.size() && overlay_vertexwise[di])   // a moved row's selection bar
                    dx = std::fabs(hv.x) < 0.5f ? -ext : std::fabs(hv.x - right) < 0.5f ? ext : shift;
                else if (d.texture == 0 && (tl || tr)) {
                    if (std::fabs(hv.x) < 0.5f) dx = -ext;
                    else if (std::fabs(hv.x - right) < 0.5f) dx = ext;
                    else if (side == 0) dx = (2.0f * hv.x / right - 1.0f) * ext;
                }
                else if (tl && tr) dx = hv.x < 0.5f * right ? -ext : ext;
                else if (tl) dx = -ext;
                else if (tr) dx = ext;
                v.pos[0] = hv.x + dx;
            }
            v.pos[1] = hv.y;
            if (size_part) {   // about its component's anchor; a vertex on the 4:3 box's edge (a panel's bar laid to
                               // it) stays at the window's edge, the bar grows from there
                if (!(std::fabs(hv.x) < 0.5f || std::fabs(hv.x - right) < 0.5f))
                    v.pos[0] = a11y::scale_about(v.pos[0], size_part->pivot.x, size_part->scale);
                v.pos[1] = a11y::scale_about(v.pos[1], size_part->pivot.y, size_part->scale);
            }
            if (pieces) {   // where the vertex lands, in output fractions (x' / y' below, without the half pixel)
                std::vector<ScreenBox>& pc = *pieces;   // (piece == vi / per)
                if (pc.size() <= piece) pc.resize(piece + 1);
                pc[piece].add(0.5f * (sx * v.pos[0] + 1.0f - fw), 0.5f * (sy * v.pos[1] + 1.0f - fh));
            }
            if (++in_piece == per) { in_piece = 0; ++piece; }   // vi + 1 = piece x per + in_piece
            // an untextured vertex exactly on the raster's edge goes one 2D pixel past it (the scissor / the window
            // clips it)
            if (d.texture == 0) {
                if (std::fabs(hv.x) < 0.01f) v.pos[0] -= 1.0f;
                else if (std::fabs(hv.x - right) < 0.01f) v.pos[0] += 1.0f;
                if (std::fabs(hv.y) < 0.01f) v.pos[1] -= 1.0f;
                else if (std::fabs(hv.y - float(hud->height)) < 0.01f) v.pos[1] += 1.0f;
            }
            // TFX DECAL = MODULATE by 0x80 (Cv = Ct, Av = At)
            const std::uint8_t* c = hv.rgba;
            const std::uint8_t k[4] = {0x80, 0x80, 0x80, 0x80};
            if (d.tfx_decal && d.texture != 0) c = k;
            std::uint8_t faded[4];
            if (fe.fade) {   // fe3: the ticker fades out at its clip region's ends instead of ending in a hard cut
                const float lo = float(d.scissor[0]), hi = float(d.scissor[2] + 1);
                const float f = std::clamp((hv.x - lo) / kFeTickerFade, 0.0f, 1.0f) * std::clamp((hi - hv.x) / kFeTickerFade, 0.0f, 1.0f);
                std::memcpy(faded, c, 4);
                faded[3] = std::uint8_t(std::lround(float(c[3]) * f));
                c = faded;
            }
            v.rgba = std::uint32_t(c[0]) | std::uint32_t(c[1]) << 8 | std::uint32_t(c[2]) << 16 | std::uint32_t(c[3]) << 24;
            if (flash.factor < 1.0f) {   // SCREEN FLASHES Reduced
                const auto scaled = [&](std::uint32_t sh) { return std::uint32_t(std::lround(float(v.rgba >> sh & 0xFFu) * flash.factor)) << sh; };
                v.rgba = flash.scale_alpha ? (v.rgba & 0x00FFFFFFu) | scaled(24) : scaled(0) | scaled(8) | scaled(16) | (v.rgba & 0xFF000000u);
            }
            if (filter_on && d.video < 0) v.rgba = a11y::remap_rgba(filter_m, v.rgba);   // HUD COLOUR FILTER (not the movies)
            is.push_back(std::uint32_t(vs.size()));
            vs.push_back(v);
        }
        };
        // B3NATIVE_HUD_FASTLOOP, default 1: the plain loop's race-HUD case -- no EA TRAX menu panel, not the front
        // end's vertex rules, no HUD SIZE scale, no ticker fade, no flash cut
        static const int fast_loop_mode = [] { const char* e = std::getenv("B3NATIVE_HUD_FASTLOOP"); return e && *e >= '0' && *e <= '2' ? *e - '0' : 2; }();
        static const bool fast_loop_on = fast_loop_mode != 0;
        static const int loop_check = [] { const char* e = std::getenv("B3_HUD_LOOP_CHECK"); return e && *e ? std::atoi(e) : 0; }();
        const bool fast_ok = fast_loop_on && !trax_fe && !(ext > 0 && lay_fe) && size_part == nullptr && !fe.fade && !(flash.factor < 1.0f) && !filter_on;
        const auto fast_vertices = [&]() {
            const HudVertex* const tv = d.tri.data();
            const std::size_t n = d.tri.size();
            const bool textured = d.texture != 0;
            const bool shiftx = ext > 0;
            const bool vertexwise = trax && di < overlay_vertexwise.size() && overlay_vertexwise[di];
            const float ext_l = ext, right_l = right, height_l = float(hud->height), dlo_l = dlo, dhi_l = dhi, shift_l = shift;
            const int side_l = side;
            const float sx_l = sx, sy_l = sy, fw_l = fw, fh_l = fh;
            const bool decal = d.tfx_decal && textured;
            const std::size_t per_l = per;
            const std::size_t vbase = vs.size(), ibase = is.size();
            vs.resize(vbase + n);
            is.resize(ibase + n);
            b3gfx::Vertex* const out = vs.data() + vbase;
            std::uint32_t* const oi = is.data() + ibase;
            ScreenBox* pcb = nullptr;
            if (pieces) {
                const std::size_t np = (n + per_l - 1) / per_l;
                if (pieces->size() < np) pieces->resize(np);
                pcb = pieces->data();
            }
            if (fast_loop_mode == 2) {
                const HudFastIn in{tv, n, vertexwise, decal, ext_l, right_l, height_l, dlo_l, dhi_l, shift_l, side_l, sx_l, sy_l, fw_l, fh_l, per_l,
                                   std::uint32_t(vbase)};
                if (hud_fast3_on && hud_fast3_ok(in)) {   // B3NATIVE_HUD_FAST3
                    if (textured) {
                        if (shiftx) { if (pcb) hud_fast3<true, true, true>(in, out, oi, pcb); else hud_fast3<true, true, false>(in, out, oi, pcb); }
                        else { if (pcb) hud_fast3<true, false, true>(in, out, oi, pcb); else hud_fast3<true, false, false>(in, out, oi, pcb); }
                    } else {
                        if (shiftx) { if (pcb) hud_fast3<false, true, true>(in, out, oi, pcb); else hud_fast3<false, true, false>(in, out, oi, pcb); }
                        else { if (pcb) hud_fast3<false, false, true>(in, out, oi, pcb); else hud_fast3<false, false, false>(in, out, oi, pcb); }
                    }
                    g_hf3_draws.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                if (textured) {
                    if (shiftx) { if (pcb) hud_fast2<true, true, true>(in, out, oi, pcb); else hud_fast2<true, true, false>(in, out, oi, pcb); }
                    else { if (pcb) hud_fast2<true, false, true>(in, out, oi, pcb); else hud_fast2<true, false, false>(in, out, oi, pcb); }
                } else {
                    if (shiftx) { if (pcb) hud_fast2<false, true, true>(in, out, oi, pcb); else hud_fast2<false, true, false>(in, out, oi, pcb); }
                    else { if (pcb) hud_fast2<false, false, true>(in, out, oi, pcb); else hud_fast2<false, false, false>(in, out, oi, pcb); }
                }
                return;
            }
            static const std::uint8_t k80[4] = {0x80, 0x80, 0x80, 0x80};
            std::size_t piece = 0, in_piece = 0, t0 = 0, t_in = 0;
            std::size_t tri_t0 = std::size_t(-1);
            bool tri_ok = false;
            float tri_lo = 0.0f, tri_hi = 0.0f;
            for (std::size_t vi = 0; vi < n; ++vi) {
                const HudVertex& hv = tv[vi];
                b3gfx::Vertex v{};
                v.pos[0] = hv.x;
                v.uv[0] = hv.u;
                v.uv[1] = hv.v;
                if (shiftx) {   // (the plain loop's ext > 0 case; t0 == vi - vi % 3)
                    float lo = dlo_l, hi = dhi_l;
                    if (textured) {
                        if (t0 != tri_t0) {
                            tri_t0 = t0;
                            tri_ok = true;
                            for (std::size_t k = t0; k < t0 + 3 && k < n; ++k) tri_ok = tri_ok && !std::isnan(tv[k].x);
                            if (tri_ok) {
                                tri_lo = tri_hi = tv[t0].x;
                                for (std::size_t k = t0 + 1; k < t0 + 3 && k < n; ++k) {
                                    tri_lo = std::min(tri_lo, tv[k].x);
                                    tri_hi = std::max(tri_hi, tv[k].x);
                                }
                            }
                        }
                        if (tri_ok) {
                            lo = tri_lo;
                            hi = tri_hi;
                        } else {
                            lo = hi = hv.x;
                            for (std::size_t k = t0; k < t0 + 3 && k < n; ++k) { lo = std::min(lo, tv[k].x); hi = std::max(hi, tv[k].x); }
                        }
                    }
                    const bool tl = std::fabs(lo) < 0.5f, tr = std::fabs(hi - right_l) < 0.5f;
                    float dx = side_l != 0 ? float(side_l) * ext_l : shift_l;
                    if (vertexwise)
                        dx = std::fabs(hv.x) < 0.5f ? -ext_l : std::fabs(hv.x - right_l) < 0.5f ? ext_l : shift_l;
                    else if (!textured && (tl || tr)) {
                        if (std::fabs(hv.x) < 0.5f) dx = -ext_l;
                        else if (std::fabs(hv.x - right_l) < 0.5f) dx = ext_l;
                        else if (side_l == 0) dx = (2.0f * hv.x / right_l - 1.0f) * ext_l;
                    }
                    else if (tl && tr) dx = hv.x < 0.5f * right_l ? -ext_l : ext_l;
                    else if (tl) dx = -ext_l;
                    else if (tr) dx = ext_l;
                    v.pos[0] = hv.x + dx;
                }
                v.pos[1] = hv.y;
                if (pcb) pcb[piece].add(0.5f * (sx_l * v.pos[0] + 1.0f - fw_l), 0.5f * (sy_l * v.pos[1] + 1.0f - fh_l));
                if (++in_piece == per_l) { in_piece = 0; ++piece; }
                if (!textured) {
                    if (std::fabs(hv.x) < 0.01f) v.pos[0] -= 1.0f;
                    else if (std::fabs(hv.x - right_l) < 0.01f) v.pos[0] += 1.0f;
                    if (std::fabs(hv.y) < 0.01f) v.pos[1] -= 1.0f;
                    else if (std::fabs(hv.y - height_l) < 0.01f) v.pos[1] += 1.0f;
                }
                const std::uint8_t* c = decal ? k80 : hv.rgba;
                v.rgba = std::uint32_t(c[0]) | std::uint32_t(c[1]) << 8 | std::uint32_t(c[2]) << 16 | std::uint32_t(c[3]) << 24;
                oi[vi] = std::uint32_t(vbase + vi);
                out[vi] = v;
                if (++t_in == 3) { t_in = 0; t0 += 3; }
            }
        };
        // the vertex run as the last build made it for this draw, when every input of the loops is the same (the draw's
        // bytes: req; the rest: vctx). Its indices are the run's own (vbase + vi, as both loops write them).
        HudVxCtx vctx;
        bool vx_hit = false;
        const std::size_t vrun0 = vs.size();
        if (cslot) {
            std::memset(&vctx, 0, sizeof vctx);
            vctx.ext = ext; vctx.right = right; vctx.height = float(hud->height); vctx.dlo = dlo; vctx.dhi = dhi; vctx.shift = shift;
            vctx.sx = sx; vctx.sy = sy; vctx.fw = fw; vctx.fh = fh;
            if (size_part) { vctx.size_on = 1; vctx.pivot_x = size_part->pivot.x; vctx.pivot_y = size_part->pivot.y; vctx.scale = size_part->scale; }
            vctx.flash = flash.factor;
            vctx.flash_alpha = flash.scale_alpha;
            vctx.fe_move = fe.move; vctx.fe_end_x = fe.end_x; vctx.fe_end_dx = fe.end_dx; vctx.fe_lo = fe.stretch_lo; vctx.fe_hi = fe.stretch_hi;
            vctx.fe_dx = fe.stretch_dx; vctx.fe_dx_hi = fe.stretch_dx_hi;
            vctx.fe_span = fe.span; vctx.fe_fill = fe.fill; vctx.fe_tile = fe.tile; vctx.fe_fade = fe.fade;
            vctx.side = side;
            vctx.filter = hud_colour_filter;
            vctx.per = std::uint32_t(per);
            vctx.lay_fe = lay_fe; vctx.trax_fe = trax_fe; vctx.trax = trax;
            vctx.vertexwise = trax && di < overlay_vertexwise.size() && overlay_vertexwise[di];
            vctx.repeat = it.repeat_u || it.repeat_v;
            vctx.filter_on = filter_on;
            vctx.fast_ok = fast_ok;
            vctx.pieces = pieces != nullptr;
            const std::size_t n = d.tri.size();
            if (pslot && pslot->vx_ok && pslot->vn == n && std::memcmp(&pslot->ctx, &vctx, sizeof vctx) == 0) {
                if (cache_count) { ++hcs.vx_hits[fe_i]; hcs.verts_hit[fe_i] += n; }
                if (cache_use && std::size_t(pslot->voff) + n <= hc.vs.size() && pieces) {
                    vs.resize(vrun0 + n);
                    if (n) std::memcpy(vs.data() + vrun0, hc.vs.data() + pslot->voff, n * sizeof(b3gfx::Vertex));
                    const std::size_t ib = is.size();
                    is.resize(ib + n);
                    for (std::size_t k = 0; k < n; ++k) is[ib + k] = std::uint32_t(vrun0 + k);
                    *pieces = pslot->pieces;
                    vx_hit = true;
                }
            }
            if (cache_count) { ++hcs.vx_runs[fe_i]; hcs.verts[fe_i] += n; }
        }
        if (vx_hit) {
        } else if (!fast_ok) {
            plain_vertices();
        } else if (loop_check > 0 && ++hud_loop_checks_ % std::uint64_t(loop_check) == 0) {
            const std::size_t vbase = vs.size(), ibase = is.size();
            const std::vector<ScreenBox> pieces0 = pieces ? *pieces : std::vector<ScreenBox>();
            plain_vertices();
            const std::vector<b3gfx::Vertex> ref_v(vs.begin() + std::ptrdiff_t(vbase), vs.end());
            const std::vector<std::uint32_t> ref_i(is.begin() + std::ptrdiff_t(ibase), is.end());
            const std::vector<ScreenBox> ref_p = pieces ? *pieces : std::vector<ScreenBox>();
            vs.resize(vbase);
            is.resize(ibase);
            if (pieces) *pieces = pieces0;
            fast_vertices();
            bool same = ref_v.size() == vs.size() - vbase && ref_i.size() == is.size() - ibase;
            if (same && !ref_v.empty()) same = std::memcmp(ref_v.data(), vs.data() + vbase, ref_v.size() * sizeof(b3gfx::Vertex)) == 0;
            if (same && !ref_i.empty()) same = std::memcmp(ref_i.data(), is.data() + ibase, ref_i.size() * sizeof(std::uint32_t)) == 0;
            if (same && pieces) same = ref_p.size() == pieces->size() && (ref_p.empty() || std::memcmp(ref_p.data(), pieces->data(), ref_p.size() * sizeof(ScreenBox)) == 0);
            const std::uint64_t n = ++hud_loop_checked_;
            if (!same) ++hud_loop_bad_;
            if (n % 500 == 0 || (!same && hud_loop_bad_ <= 5)) {
                std::printf("[b3live] WP-U HUD loop check (B3_HUD_LOOP_CHECK %d, B3NATIVE_HUD_FASTLOOP %d): %llu draws compared, %llu differ%s\n", loop_check, fast_loop_mode, (unsigned long long)n,
                            (unsigned long long)hud_loop_bad_.load(), same ? "" : " (this one differs)");
                std::fflush(stdout);
            }
        } else {
            fast_vertices();
        }
        if (cslot) {   // this run kept for the next build
            cslot->vx_ok = true;
            cslot->ctx = vctx;
            cslot->voff = std::uint32_t(vrun0);
            cslot->vn = std::uint32_t(vs.size() - vrun0);
            if (pieces) cslot->pieces = *pieces;
        }
        if (sect_on) part_to(2);
        it.index_count = std::uint32_t(is.size()) - it.first_index;
        hud_items.push_back(it);
        hud_item_marker.push_back(d.marker);
        if (sect_on) part_to(5);
        hud_item_draw.resize(hud_items.size(), -1);   // the draw it came from
        hud_item_draw.back() = int(di);
        // side_fill false = a texture not made yet without the device (r9B: left to the render thread)
        if (panels && movie_fill && int(di) == plan.backdrop) {
            if (!side_fill(devp, *hud, d, plan.box, it, textures, right, ext, vs, is, hud_items, hud_item_marker, &tex_jobs)) { hud_defer_fail_ = 7; return; }
        }
        if (panels && movie_fill && int(di) != plan.backdrop)   // pictures at a 4:3 edge (the Crash Nav map's tiles)
            for (const HudFrontendPlan::EdgeImage& e : plan.edge_images)
                if (e.draw == int(di) && !side_fill(devp, *hud, d, e.box, it, textures, right, ext, vs, is, hud_items, hud_item_marker, &tex_jobs)) {
                    hud_defer_fail_ = 7;
                    return;
                }
    }
    if (sect_on) part_to(0);
    place_globes(hud->draws.size());
    if (hud_defer_fail_) return;
    if (sect_on) { sect_t[3] = b3perf::now_ns(); sect_c[3] = hud_thread_cpu_ns(); }
    if (run) {   // this build kept (its outputs before the upload)
        std::swap(hc.slots, hc.next);
        hc.frame = hud;
        if (cache_out) hc.vs.assign(vs.begin(), vs.end());
        // a whole build may be copied later only without movies, globes, side fills or texture jobs (their uploads)
        hc.whole_ok = hud->videos.empty() && hud->globes.empty() && hud->blurs2d.empty() && tex_jobs.empty() &&
                      !(panels && movie_fill && (plan.backdrop >= 0 || !plan.edge_images.empty()));
        if (hc.whole_ok) {
            hc.params = hud_cache_params(aspect, out_h, out_w, frontend, hud_fonts.get());
            hc.fonts = hud_fonts;
            hc.textures.assign(textures.begin(), textures.end());
            if (cache_out) {
                hc.items = hud_items;
                hc.marker = hud_item_marker;
                hc.draw = hud_item_draw;
                hc.pieces.resize(hud_draw_pieces.size());
                for (std::size_t k = 0; k < hud_draw_pieces.size(); ++k) hc.pieces[k] = hud_draw_pieces[k];
                hc.is.assign(is.begin(), is.end());
            }
        } else {
            hc.fonts.reset();
            hc.textures.clear();
        }
        run->stored = true;
    }
    if (spec) {   // uploaded when adopted (hud_prep_arm sets hud_upload_pending_)
    } else if (devp == nullptr) {   // r9B: the worker: the upload and the buffers' ids in hud_prep_join
        hud_upload_pending_ = true;
    } else {
        hud_upload(*devp);
    }
    hud_item_model.resize(hud_items.size());
    hud_item_count.resize(hud_items.size());
    for (std::size_t k = 0; k < hud_items.size(); ++k) {
        std::memcpy(hud_item_model[k].data(), hud_items[k].model, sizeof hud_items[k].model);
        hud_item_count[k] = hud_items[k].index_count;
    }
    if (sect_on) {
        sect_t[4] = b3perf::now_ns();
        sect_c[4] = hud_thread_cpu_ns();
        static const long every_n = [] { const char* e = std::getenv("B3_HUD_SECT_EVERY"); return e ? std::atol(e) : 0L; }();
        if (every_n > 0 && (hud_sect_.builds.load() + 1) % std::uint64_t(every_n) == 0 && part_max_at >= 0) {
            const HudDraw& md = hud->draws[part_max_di];
            const auto mt = textures.find(md.texture);
            std::printf("[b3live] WP-U HUD longest part: %.3f ms, part %d, draw %zu (%zu vertices, texture %016llx %s, video %d, object %d); frontend %d, %zu draws, part 3 %.3f, part 5 %.3f\n",
                        double(part_max) * 1e-6, part_max_at, part_max_di, md.tri.size(), (unsigned long long)md.texture,
                        mt != textures.end() && mt->second ? mt->second->name.c_str() : "-", md.video, md.object, int(frontend), hud->draws.size(), double(sect_part[3]) * 1e-6, double(sect_part[5]) * 1e-6);
        }
        hud_sect_note(sect_t, sect_c, sect_part, hud->draws.size(), vs.size(), hud_items.size());
    }
    if (spec) {
        spec->ok = true;
        return;
    }
    hud_built_mark(hud, aspect, out_h, out_w, frontend);
}

// view.h HudSect WP-U: the calling thread's CPU time (ns): the Vita's runClocks (us), elsewhere CLOCK_THREAD_CPUTIME_ID
// (0: unknown)
std::uint64_t View::hud_thread_cpu_ns() {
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

void View::hud_sect_note(const std::uint64_t t[5], const std::uint64_t cpu[5], const std::uint64_t part[8], std::size_t draws, std::size_t verts,
                         std::size_t items) {
    HudSect& h = hud_sect_;
    std::uint64_t d[4];
    for (int k = 0; k < 4; ++k) {
        d[k] = t[k + 1] - t[k];
        h.ns[k].fetch_add(d[k], std::memory_order_relaxed);
    }
    // the build's thread CPU time (anchors / plan / groups, draws) and the draws' parts (wall): before the vertices
    // (texture, scissor, flags), the vertex loops, after them (items, side fills)
    const auto cd = [&](int a, int b) { return cpu[b] >= cpu[a] ? cpu[b] - cpu[a] : std::uint64_t(0); };
    h.cpu_all.fetch_add(cd(0, 4), std::memory_order_relaxed);
    h.cpu_plan.fetch_add(cd(1, 2), std::memory_order_relaxed);
    h.cpu_draws.fetch_add(cd(2, 3), std::memory_order_relaxed);
    for (int k = 0; k < 8; ++k) h.part[k].fetch_add(part[k], std::memory_order_relaxed);
    h.draws.fetch_add(draws, std::memory_order_relaxed);
    h.verts.fetch_add(verts, std::memory_order_relaxed);
    const std::uint64_t all = t[4] - t[0];
    static const long sect_every = [] { const char* e = std::getenv("B3_HUD_SECT_EVERY"); return e ? std::atol(e) : 0L; }();   // every Nth build's line
    const bool every = sect_every > 0 && (h.builds.load(std::memory_order_relaxed) + 1) % std::uint64_t(sect_every) == 0;
    if ((all > 12000000ull && h.slow.fetch_add(1, std::memory_order_relaxed) < 12) || every) {
        std::printf("[b3live] WP-T HUD build sections: a build of %.3f ms: start %.3f, anchors / plan / groups %.3f, draws %.3f, end %.3f; %zu draws, "
                    "%zu vertices, %zu items; WP-U: thread CPU %.3f ms (plan %.3f, draws %.3f), the draws' parts before / vertices / after %.3f / %.3f / %.3f\n",
                    double(all) * 1e-6, double(d[0]) * 1e-6, double(d[1]) * 1e-6, double(d[2]) * 1e-6, double(d[3]) * 1e-6, draws, verts, items,
                    double(cd(0, 4)) * 1e-6, double(cd(1, 2)) * 1e-6, double(cd(2, 3)) * 1e-6, double(part[0]) * 1e-6, double(part[1]) * 1e-6,
                    double(part[2]) * 1e-6);
        std::fflush(stdout);
    }
    const std::uint64_t n = h.builds.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n % 300 == 0) {
        const double b = double(n);
        std::printf("[b3live] WP-T HUD build sections (B3NATIVE_HUD_SECT): %llu builds, ms a build: start %.3f, anchors / plan / groups %.3f, draws %.3f, "
                    "end %.3f; %.1f draws, %.1f vertices a build; %llu builds over 12 ms\n", (unsigned long long)n, double(h.ns[0].load()) * 1e-6 / b,
                    double(h.ns[1].load()) * 1e-6 / b, double(h.ns[2].load()) * 1e-6 / b, double(h.ns[3].load()) * 1e-6 / b, double(h.draws.load()) / b,
                    double(h.verts.load()) / b, (unsigned long long)h.slow.load());
        std::printf("[b3live] WP-U HUD build CPU: %llu builds, thread CPU ms a build %.3f (anchors / plan / groups %.3f, draws %.3f); the draws' parts "
                    "(wall) ms a build: before the vertices %.3f, the vertices %.3f, after %.3f\n", (unsigned long long)n, double(h.cpu_all.load()) * 1e-6 / b,
                    double(h.cpu_plan.load()) * 1e-6 / b, double(h.cpu_draws.load()) * 1e-6 / b, double(h.part[0].load()) * 1e-6 / b,
                    double(h.part[1].load()) * 1e-6 / b, double(h.part[2].load()) * 1e-6 / b);
        std::printf("[b3live] WP-U HUD draws' parts (wall) ms a build: top %.3f, texture %.3f, state / scissor %.3f, vertices %.3f, item %.3f, "
                    "after the item %.3f\n", double(h.part[0].load()) * 1e-6 / b, double(h.part[3].load()) * 1e-6 / b, double(h.part[4].load()) * 1e-6 / b,
                    double(h.part[1].load()) * 1e-6 / b, double(h.part[2].load()) * 1e-6 / b, double(h.part[5].load()) * 1e-6 / b);
        if (const std::uint64_t f3 = g_hf3_draws.load(std::memory_order_relaxed), e3 = g_hf3_ext.load(std::memory_order_relaxed); f3 || e3)
            std::printf("[b3live] RCPU-2 HUD_FAST3 (B3NATIVE_HUD_FAST3 1): %.1f draws' vertices and %.1f extent passes a build on the floats' bits (all "
                        "builds since the start); extent passes compared with the float pass (B3_HUD_LOOP_CHECK): %llu, %llu differ\n", double(f3) / b,
                        double(e3) / b, (unsigned long long)g_hf3_ext_checked.load(std::memory_order_relaxed),
                        (unsigned long long)g_hf3_ext_bad.load(std::memory_order_relaxed));
        std::fflush(stdout);
    }
}

extern "C" __attribute__((weak)) std::uint64_t b3vita_vblank();   // CMVIS: the Vita's display VBlank

void View::hud_list(b3gfx::Device& dev, const std::shared_ptr<const HudFrame>& hud, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                    float aspect, std::vector<b3gfx::DrawItem>& out, int out_h, int out_w, const HudProjection* proj, bool frontend) {
    hud_prep_join(dev);   // r9B: the worker's build of this frame's HUD (armed by the caller), its upload
    if (!show_hud || hud == nullptr || hud->width <= 0 || hud->height <= 0 || !(aspect > 0)) return;
    if (hud_stale(hud, aspect, out_h, out_w, frontend)) {
        const LagReliefScope relief(lag_relief_pass_);   // fastforward.h; B3NATIVE_LAG_TEXRELIEF
        hud_spec_wait(false);   // never alongside the prefetch's job
        const std::uint64_t t0 = b3perf::now_ns();
        hud_rebuild(&dev, hud, textures, aspect, out_h, out_w, frontend);
        ++prep_stats.rt_hud_builds;
        prep_stats.rt_hud_ns += b3perf::now_ns() - t0;
        if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpHudHere, b3perf::now_ns() - t0);
        if (frontend) { ++fe_stats.rt_builds; fe_stats.rt_ns += b3perf::now_ns() - t0; }
    }
    if (frontend && ++fe_stats.frames % 1200 == 0) fe_log();
    // the world-anchored markers, placed for this frame (the cached items keep their captured vertices; only their 2D
    // -> clip matrix moves: x' = x0 + r (x - x0) + dx about the marker's projected point x0)
    hud_marker_place.assign(hud->markers.size(), MarkerPlace{});
    if (!hud->markers.empty()) {
        for (std::size_t m = 0; m < hud->markers.size(); ++m) {
            const HudMarker& mk = hud->markers[m];
            MarkerPlace& pl = hud_marker_place[m];
            pl.x = mk.x;
            pl.y = mk.y;
            if (!hud_reproject || proj == nullptr || !mk.valid) {
                // at the game's place, which its camera gave: shrunk away while the view is turned from it
                const float keep = 1.0f - std::clamp(orbit_away[mk.view == 1 ? 1 : 0], 0.0f, 1.0f);
                if (keep < 1.0f) {
                    pl.r = keep;
                    pl.shown = keep > 0.02f;
                }
                continue;
            }
            float w[3] = {mk.world[0], mk.world[1], mk.world[2]};
            if (mk.vehicle != 0 && proj->vehicles != nullptr)
                for (const Vehicle& v : *proj->vehicles)
                    if (v.id == mk.vehicle) { for (int k = 0; k < 3; ++k) w[k] = v.main.r[3][k] + mk.offset[k]; break; }
            float x, y, z;
            if (!hud_project(proj->view_proj, aspect, hud->width, hud->height, w, &x, &y, &z) || !(z > mk.znear)) { pl.shown = false; continue; }
            pl.dx = x - mk.x;
            pl.dy = y - mk.y;
            pl.x = x;
            pl.y = y;
            // the game's size rule (capped at 320) at the new depth, relative to the captured size
            if (mk.size > 0 && mk.z > 0) {
                const float uncapped = mk.size >= 320.0f ? mk.size : mk.size * hud_marker_size_rule(z) / hud_marker_size_rule(mk.z);
                pl.r = std::clamp(std::min(320.0f, uncapped) / mk.size, 0.25f, 4.0f);
                if (mk.size >= 320.0f) pl.r = 1.0f;
            }
        }
    }
    // CMVIS (Crash Mode's cost values over the wrecks looked jumpy): B3NATIVE_MARKER_LOG=1 prints, on 8 consecutive
    // hud_list calls of every 120 with a points-mode marker, each such marker's captured place / size / depth
    static const int marker_log = [] { const char* e = std::getenv("B3NATIVE_MARKER_LOG"); return e && *e ? std::atoi(e) : 0; }();   // (2: every call)
    if (marker_log && !hud->markers.empty()) {
        static std::uint64_t calls = 0;
        std::size_t npts = 0;
        for (const HudMarker& mk : hud->markers) npts += mk.points ? 1 : 0;
        if (npts && (marker_log >= 2 || calls++ % 120 < 8)) {   // (8 consecutive calls of every 120; 2: every call)
            std::string s;
            char b[200];
            int shown_n = 0;
            for (std::size_t m = 0; m < hud->markers.size() && shown_n < 6; ++m) {
                const HudMarker& mk = hud->markers[m];
                if (!mk.points) continue;
                const MarkerPlace& pl = hud_marker_place[m];
                std::snprintf(b, sizeof b, " [v%u m%.2f %s at %.1f,%.1f z%.1f s%.1f -> %.1f,%.1f r%.3f %s]", mk.vehicle, double(mk.match),
                              mk.valid ? "ok" : "inv", double(mk.x), double(mk.y), double(mk.z), double(mk.size), double(pl.x), double(pl.y),
                              double(pl.r), pl.shown ? "shown" : "hidden");
                s += b;
                ++shown_n;
            }
            std::printf("[b3live] CMVIS markers VBlank %llu tick %llu hud %p: %zu markers, %zu points, proj %d reproject %d:%s\n", (unsigned long long)(b3vita_vblank ? b3vita_vblank() : 0), (unsigned long long)hud_tick,
                        static_cast<const void*>(hud.get()), hud->markers.size(), npts, proj ? 1 : 0, hud_reproject ? 1 : 0, s.c_str());
        }
    }
    for (std::size_t k = 0; k < hud_items.size() && k < hud_item_marker.size(); ++k) {
        const int m = hud_item_marker[k];
        if (m < 0 || std::size_t(m) >= hud_marker_place.size()) continue;
        const MarkerPlace& pl = hud_marker_place[std::size_t(m)];
        const HudMarker& mk = hud->markers[std::size_t(m)];
        const auto& b = hud_item_model[k];
        b3gfx::DrawItem& it = hud_items[k];
        std::memcpy(it.model, b.data(), sizeof it.model);
        it.index_count = pl.shown ? hud_item_count[k] : 0;
        // column-major M; the vertex (x, y) becomes (r x + tx, r y + ty), tx = (1 - r) x0 + dx
        float dx = pl.dx;
        if (hud_mirror && b[0] != 0.0f) {
            // the marker's point at its mirror about the view's middle (clip x -> -x; the 2D -> clip matrix has no
            // shear: b[4] is 0), the marker itself drawn as it is
            const float x0 = mk.x + pl.dx;
            dx = (-x0 - 2.0f * b[12] / b[0]) - mk.x;
        }
        const float tx = (1.0f - pl.r) * mk.x + dx, ty = (1.0f - pl.r) * mk.y + pl.dy;
        for (int i = 0; i < 4; ++i) {
            it.model[12 + i] = b[12 + i] + b[i] * tx + b[4 + i] * ty;
            it.model[i] = b[i] * pl.r;
            it.model[4 + i] = b[4 + i] * pl.r;
        }
    }
    if (!hud_merge) {
        out.insert(out.end(), hud_items.begin(), hud_items.end());
        return;
    }
    // consecutive items that hud_mergeable allows go to the list as one draw (only among this call's own items: never
    // into what `out` held before).
    const std::size_t base = out.size();
    for (const b3gfx::DrawItem& it : hud_items) {
        if (out.size() > base && hud_mergeable(out.back(), it)) {
            out.back().index_count += it.index_count;
            continue;
        }
        out.push_back(it);
    }
}

namespace {
// hud_mergeable's guard: DrawItem's fields as hud_mergeable compares them (a field added to DrawItem changes its size,
// and this assert asks for it to be compared too)
struct DrawItemFields {
    b3gfx::BufferId vertices, indices;
    std::uint32_t first_index, index_count;
    b3gfx::TextureId texture;
    b3gfx::Blend blend;
    float tint[4];
    B3GFX_UNKEPT float overcast;
    B3GFX_UNKEPT float dry;
    float model[16];
    float lighting;
    float alpha_ref;
    b3gfx::Shading shading;
    int track_type;
    float track_param[2];
    float instance[4];
    std::uint32_t gs_test;
    bool textured;
    float blend_fix;
    bool cull;
    float uv_scroll;
    bool post_fog;
    B3GFX_UNKEPT bool night_light;
    B3GFX_UNKEPT float night_shape[4];
    B3GFX_UNKEPT bool night_glow;
    B3GFX_UNKEPT std::uint8_t night_emissive;
    B3GFX_UNKEPT std::uint8_t night_mean, night_cols, night_rows;
    B3GFX_UNKEPT std::uint8_t day_glow;
    B3GFX_UNKEPT bool glow_mask;
    std::shared_ptr<b3gfx::CarParams> car_;
    bool effect;
    std::uint8_t gs_alpha;
    bool clamp_uv;
    bool overlay;
    bool overlay_blend;
    B3GFX_UNKEPT bool sun_caster;
    B3GFX_UNKEPT float sun_radius;
    bool alpha_only;
    bool point_sample;
    bool repeat_u, repeat_v;
    bool sharp_alpha;
    float sharp_level;
    float scissor[4];
    bool overlay_ztest, overlay_zwrite;
    bool fx_alt;   // RACE-60 crash windows (c)
    B3GFX_UNKEPT float bounds[6];
    B3GFX_UNKEPT bool frame_alpha_masked;
};
static_assert(sizeof(DrawItemFields) == sizeof(b3gfx::DrawItem), "DrawItem changed: compare its new field in View::hud_mergeable");

// the same bits (a float compared by its representation: -0 / +0 and NaNs are told apart, never equal by value only)
bool same_bits(float a, float b) {
    std::uint32_t x, y;
    std::memcpy(&x, &a, 4);
    std::memcpy(&y, &b, 4);
    return x == y;
}
template <std::size_t N>
bool same_bits(const float (&a)[N], const float (&b)[N]) {
    for (std::size_t k = 0; k < N; ++k)
        if (!same_bits(a[k], b[k])) return false;
    return true;
}
}  // namespace

// `a` (the list's last item, maybe already a run) and `b` drawn as one: b's indices follow a's in the same buffers,
// both draw something, a ends on a whole triangle (its triangles and b's stay the same triples), no car parameters
bool View::hud_mergeable(const b3gfx::DrawItem& a, const b3gfx::DrawItem& b) {
    if (a.index_count == 0 || b.index_count == 0 || a.index_count % 3 != 0) return false;
    if (std::uint64_t(a.first_index) + a.index_count != b.first_index) return false;
    if (std::uint64_t(a.index_count) + b.index_count > 0xFFFFu) return false;   // runs kept modest (one draw's index count)
    // carub (B3_CAR_MERGE, default 1): car items only when they hold the same CarParams block (add_car_draws' shared
    // slot: entries of one part whose car inputs came out equal), so the merged draw shades exactly as the two did
    static const bool car_merge = [] { const char* e = std::getenv("B3_CAR_MERGE"); return !(e && *e == '0'); }();
    if ((a.car_ || b.car_) && !(car_merge && a.car_ == b.car_)) return false;
    return a.vertices == b.vertices && a.indices == b.indices && a.texture == b.texture && a.blend == b.blend &&
           same_bits(a.tint, b.tint) && same_bits(a.model, b.model) && same_bits(a.lighting, b.lighting) &&
           same_bits(a.alpha_ref, b.alpha_ref) && a.shading == b.shading && a.track_type == b.track_type &&
           same_bits(a.track_param, b.track_param) && same_bits(a.instance, b.instance) && a.gs_test == b.gs_test &&
           a.textured == b.textured && same_bits(a.blend_fix, b.blend_fix) && a.cull == b.cull &&
           same_bits(a.uv_scroll, b.uv_scroll) && a.post_fog == b.post_fog && a.effect == b.effect && a.gs_alpha == b.gs_alpha &&
           a.clamp_uv == b.clamp_uv && a.overlay == b.overlay && a.overlay_blend == b.overlay_blend && a.alpha_only == b.alpha_only &&
           a.point_sample == b.point_sample && a.repeat_u == b.repeat_u && a.repeat_v == b.repeat_v && a.sharp_alpha == b.sharp_alpha &&
           same_bits(a.sharp_level, b.sharp_level) && same_bits(a.scissor, b.scissor) && a.overlay_ztest == b.overlay_ztest &&
           a.overlay_zwrite == b.overlay_zwrite && a.fx_alt == b.fx_alt &&   // (fx_alt: RACE-60 crash windows (c))
           same_bits(a.overcast, b.overcast) && same_bits(a.dry, b.dry) && a.night_light == b.night_light &&
           same_bits(a.night_shape, b.night_shape) && a.night_glow == b.night_glow && a.night_emissive == b.night_emissive &&
           a.night_mean == b.night_mean && a.night_cols == b.night_cols && a.night_rows == b.night_rows && a.day_glow == b.day_glow &&
           a.glow_mask == b.glow_mask && a.sun_caster == b.sun_caster && same_bits(a.sun_radius, b.sun_radius) &&
           same_bits(a.bounds, b.bounds) && a.frame_alpha_masked == b.frame_alpha_masked;
}

// dlworld fix 3 (view.h list_cache): the static part's sources (list_src_) into the list, merged on its own when
// list_cache or static_reuse is on; with list_cache from the last frame's merged list while the sources are the same
namespace {
void merge_items(std::vector<b3gfx::DrawItem>& v, std::size_t from, std::uint64_t& merged) {
    std::size_t w = from;
    for (std::size_t r = from; r < v.size(); ++r) {
        if (w > from && View::hud_mergeable(v[w - 1], v[r])) {
            v[w - 1].index_count += v[r].index_count;
            ++merged;
            continue;
        }
        if (w != r) v[w] = std::move(v[r]);
        ++w;
    }
    v.resize(w);
}
}  // namespace

// view.h emit_edit: the kept head when it is the last emit's list (its buffer and size, the split keep's stamp)
const std::vector<b3gfx::DrawItem>* View::ee_last() const {
    if (ee_.gen == 0 || ee_.kept_gen.load(std::memory_order_relaxed) != ee_.gen || !static_cache.valid) return nullptr;
    const std::vector<b3gfx::DrawItem>* v = &static_cache.items;
    if (static_cache.lend >= 0) {
        if (static_cache.lend >= kHeadPool || !head_pool_[static_cache.lend]) return nullptr;
        v = head_pool_[static_cache.lend].get();
    }
    return v->data() == ee_.ptr && v->size() == ee_.n && !v->empty() ? v : nullptr;
}

namespace {
// [first, last) appended to dst, the lines a few items ahead prefetched (the same copies as insert)
void ee_append(std::vector<b3gfx::DrawItem>& dst, const b3gfx::DrawItem* first, const b3gfx::DrawItem* last) {
    dst.reserve(dst.size() + std::size_t(last - first));
    for (const b3gfx::DrawItem* p = first; p != last; ++p) {
        if (last - p > 3) {
            const char* pf = reinterpret_cast<const char*>(p + 3);
            for (std::size_t b = 0; b < sizeof(b3gfx::DrawItem); b += 32) __builtin_prefetch(pf + b);
        }
        dst.push_back(*p);
    }
}
}  // namespace

int View::ee_build(unsigned epoch, const std::vector<const b3gfx::DrawItem*>& src, std::vector<b3gfx::DrawItem>& dst, std::size_t d0,
                   const std::vector<b3gfx::DrawItem>* old, TickReuse& tt, bool commit) {
    ListCache& lc = list_cache_;
    const std::size_t n = src.size();
    const bool keys = lc.valid && lc.epoch == epoch && lc.merge == world_merge && lc.hi_data == hi.items.data() && lc.hi_n == hi.items.size() &&
                      lc.lo_data == lo.items.data() && lc.lo_n == lo.items.size() && lc.sky_data == sky.items.data();
    if (old != nullptr && (old->data() == dst.data() || old->size() != lc.head_pos.size())) old = nullptr;   // (never itself)
    if (commit && keys && old == nullptr) ++ee_.nohead;
    // a hit (static_emit's test and patch, the kept head in place of lc.merged)
    bool hit = keys && old != nullptr && lc.src == src;
    if (hit && world_merge) {
        auto decision_same = [&](std::uint32_t r) {
            b3gfx::DrawItem h = *src[lc.head_pos[lc.run_of[r - 1]]];
            h.index_count = lc.acc_before[r];
            return hud_mergeable(h, *src[r]) == (lc.run_of[r] == lc.run_of[r - 1]);
        };
        for (const std::uint32_t p : lc.dyn) {
            if (p > 0 && !decision_same(p)) { hit = false; break; }
            if (lc.head_pos[lc.run_of[p]] == p)
                for (std::uint32_t r = p + 1; r < n; ++r) {
                    if (!decision_same(r)) { hit = false; break; }
                    if (lc.run_of[r] != lc.run_of[p]) break;
                }
            if (!hit) break;
        }
    }
    if (hit) {
        dst.resize(d0);
        ee_append(dst, old->data(), old->data() + old->size());
        for (const std::uint32_t p : lc.dyn)
            if (lc.head_pos[lc.run_of[p]] == p) {   // a changing head: its fields now, the run's count
                b3gfx::DrawItem& o = dst[d0 + lc.run_of[p]];
                const std::uint32_t count = o.index_count;
                o = *src[p];
                o.index_count = count;
            }
        if (commit) ++list_hits;
        return 0;
    }
    auto dyn_flags = [](const b3view::Scene& sc, std::vector<char>& flags, const void*& key) {   // (static_emit's)
        if (key == sc.items.data() && flags.size() == sc.items.size()) return;
        flags.assign(sc.items.size(), 0);
        for (const int k : sc.anim_items)
            if (std::size_t(k) + sc.item_base < flags.size()) flags[std::size_t(k) + sc.item_base] = 1;
        key = sc.items.data();
    };
    dyn_flags(hi, hi_dyn_, hi_dyn_src_);
    dyn_flags(lo, lo_dyn_, lo_dyn_src_);
    if (commit) ++list_misses;
    // (TICK_REUSE 2's own compare lives in static_emit_old: with EMIT_EDIT 1 it does not run; EMIT_EDIT 2 is this
    // path's check)
    if (tick_reuse > 0 && keys && old != nullptr && !lc.head_pos.empty()) {   // TICK_REUSE's build, from the kept head straight into dst
        const std::uint64_t t0 = commit ? b3perf::now_ns() : 0;
        std::vector<char>& odr = ee_.old_dyn_run;
        odr.assign(lc.head_pos.size(), 0);
        for (const std::uint32_t p : lc.dyn) odr[lc.run_of[p]] = 1;
        tick_reuse_build(src, old->data(), dst, d0, tt, &odr);
        if (commit) {
            lc.src.swap(tt.src);
            lc.run_of.swap(tt.run_of);
            lc.acc_before.swap(tt.acc_before);
            lc.head_pos.swap(tt.head_pos);
            lc.dyn.swap(tt.dyn);
            world_merged += tt.merges;
            tr_.ns += b3perf::now_ns() - t0;
            ++tr_.misses;
            tick_reuse_log();
        }
        return 1;
    }
    if (commit && tick_reuse > 0) ++tr_.cold;
    // cold: static_emit's miss build, merged straight into dst (its tables into tt, then the cache's)
    tt.src.assign(src.begin(), src.end());
    tt.run_of.resize(n);
    tt.acc_before.resize(n);
    tt.head_pos.clear();
    tt.dyn.clear();
    tt.merges = 0;
    dst.resize(d0);
    dst.reserve(d0 + n);
    const b3gfx::DrawItem* const wb = list_water_.data();
    const b3gfx::DrawItem* const hb = hi.items.data();
    const b3gfx::DrawItem* const lb = lo.items.data();
    for (std::size_t r = 0; r < n; ++r) {
        const b3gfx::DrawItem* p = src[r];
        const bool dyn = (p >= wb && p < wb + list_water_.size()) || (p >= hb && p < hb + hi.items.size() && hi_dyn_[std::size_t(p - hb)]) ||
                         (p >= lb && p < lb + lo.items.size() && lo_dyn_[std::size_t(p - lb)]);
        if (dyn) tt.dyn.push_back(std::uint32_t(r));
        const bool any = dst.size() > d0;
        tt.acc_before[r] = any ? dst.back().index_count : 0;
        if (world_merge && any && hud_mergeable(dst.back(), *p)) {
            dst.back().index_count += p->index_count;
            ++tt.merges;
        } else {
            dst.push_back(*p);
            tt.head_pos.push_back(std::uint32_t(r));
        }
        tt.run_of[r] = std::uint32_t(dst.size() - d0 - 1);
    }
    if (commit) {
        lc.valid = true;
        lc.merge = world_merge;
        lc.epoch = epoch;
        lc.hi_data = hi.items.data(); lc.hi_n = hi.items.size();
        lc.lo_data = lo.items.data(); lc.lo_n = lo.items.size();
        lc.sky_data = sky.items.data();
        lc.src.swap(tt.src);
        lc.run_of.swap(tt.run_of);
        lc.acc_before.swap(tt.acc_before);
        lc.head_pos.swap(tt.head_pos);
        lc.dyn.swap(tt.dyn);
        world_merged += tt.merges;
    }
    return 2;
}

void View::static_emit(unsigned epoch, std::vector<b3gfx::DrawItem>& out, std::size_t out0) {
    if (emit_edit == 0 || !list_cache) {
        static_emit_old(epoch, out, out0);
        return;
    }
    // DT-CUT S2 (view.h emit_edit)
    EmitEdit& e = ee_;
    const std::vector<b3gfx::DrawItem>* old = ee_last();
    ++e.emits;
    if (emit_edit == 1) {
        if (!list_cache_.merged.empty()) std::vector<b3gfx::DrawItem>().swap(list_cache_.merged);   // (not kept: the kept head is it)
        if (!tr_.merged.empty()) std::vector<b3gfx::DrawItem>().swap(tr_.merged);
        const int k = ee_build(epoch, list_src_, out, out0, old, tr_, true);
        ++(k == 0 ? e.hits : k == 1 ? e.edits : e.cold);
    } else {   // =2: the edit into scratch (the cache as it is), then the old way (used, kept), compared
        const int k = ee_build(epoch, list_src_, ee_scratch_, 0, old, e.t, false);
        ++(k == 0 ? e.hits : k == 1 ? e.edits : e.cold);
        static_emit_old(epoch, out, out0);
        const ListCache& lc = list_cache_;
        bool same = ee_scratch_.size() == out.size() - out0;
        std::size_t at = 0;
        for (; same && at < ee_scratch_.size(); ++at)
            if (!items_same(ee_scratch_[at], out[out0 + at])) same = false;
        const bool tables = k == 0 || (e.t.src == lc.src && e.t.run_of == lc.run_of && e.t.acc_before == lc.acc_before && e.t.head_pos == lc.head_pos &&
                                       e.t.dyn == lc.dyn);
        ++e.checked;
        if (!same || !tables) {
            ++e.bad;
            if (e.bad <= 8)
                std::printf("[b3live] DT-CUT emit edit check (B3NATIVE_EMIT_EDIT 2): emit %llu (%s) differs: %zu items, the old way %zu (first "
                            "differing %zu; tables %s)\n", (unsigned long long)e.emits, k == 0 ? "hit" : k == 1 ? "edit" : "cold",
                            ee_scratch_.size(), out.size() - out0, at > 0 ? at - 1 : 0, tables ? "equal" : "differ");
        }
        ee_scratch_.clear();
    }
    if (&out == &static_out_ && out0 == 0) {   // this emit's list: the next one's kept head once the split join keeps it
        e.ptr = out.data();
        e.n = out.size();
        e.gen = ++e.next;
    }
    if (e.emits % 600 == 0) cut_log(false, 1);
}

void View::static_emit_old(unsigned epoch, std::vector<b3gfx::DrawItem>& out, std::size_t out0) {
    const std::vector<const b3gfx::DrawItem*>& src = list_src_;
    const std::size_t n = src.size();
    if (!list_cache) {
        for (const b3gfx::DrawItem* p : src) out.push_back(*p);
        if (sp_reuse_ && world_merge) merge_items(out, out0, world_merged);   // (static_reuse as taken by sp_take)
        return;
    }
    ListCache& lc = list_cache_;
    if ((list_hits + list_misses) % 600 == 599)   // a line now and then: how often the cache is used
        std::fprintf(stderr, "[b3live] list cache: %llu hits, %llu misses, %llu checked, %llu differ\n", static_cast<unsigned long long>(list_hits),
                     static_cast<unsigned long long>(list_misses), static_cast<unsigned long long>(list_checked), static_cast<unsigned long long>(list_bad));
    bool hit = lc.valid && lc.epoch == epoch && lc.merge == world_merge && lc.hi_data == hi.items.data() && lc.hi_n == hi.items.size() &&
               lc.lo_data == lo.items.data() && lc.lo_n == lo.items.size() && lc.sky_data == sky.items.data() && lc.src == src;
    if (hit && world_merge) {   // the merge decisions the changing items take part in, tested again
        auto decision_same = [&](std::uint32_t r) {
            b3gfx::DrawItem h = *src[lc.head_pos[lc.run_of[r - 1]]];
            h.index_count = lc.acc_before[r];
            return hud_mergeable(h, *src[r]) == (lc.run_of[r] == lc.run_of[r - 1]);
        };
        for (const std::uint32_t p : lc.dyn) {
            if (p > 0 && !decision_same(p)) { hit = false; break; }
            if (lc.head_pos[lc.run_of[p]] == p)   // a run's head: every decision of its run and the one after it
                for (std::uint32_t r = p + 1; r < n; ++r) {
                    if (!decision_same(r)) { hit = false; break; }
                    if (lc.run_of[r] != lc.run_of[p]) break;
                }
            if (!hit) break;
        }
    }
    if (hit) {
        ++list_hits;
        out.insert(out.end(), lc.merged.begin(), lc.merged.end());
        for (const std::uint32_t p : lc.dyn)
            if (lc.head_pos[lc.run_of[p]] == p) {   // a changing head: its fields now, the run's count
                b3gfx::DrawItem& o = out[out0 + lc.run_of[p]];
                const std::uint32_t count = o.index_count;
                o = *src[p];
                o.index_count = count;
            }
        if (list_cache_check > 0 && list_hits % std::uint64_t(list_cache_check) == 0) {   // the old way, compared
            list_check_.clear();
            for (const b3gfx::DrawItem* p : src) list_check_.push_back(*p);
            std::uint64_t unused = 0;
            if (world_merge) merge_items(list_check_, 0, unused);
            bool same = list_check_.size() == out.size() - out0;
            if (!same) std::fprintf(stderr, "[b3live] list cache check: %zu items, the cache %zu\n", list_check_.size(), out.size() - out0);
            for (std::size_t k = 0; same && k < list_check_.size(); ++k)
                if (!items_same(list_check_[k], out[out0 + k])) {
                    same = false;
                    std::fprintf(stderr, "[b3live] list cache check: item %zu of %zu differs\n", k, list_check_.size());
                }
            ++list_checked;
            list_bad += !same;
            if (list_checked % 1000 == 0)
                std::fprintf(stderr, "[b3live] list cache: %llu hits, %llu misses, %llu checked, %llu differ\n", static_cast<unsigned long long>(list_hits),
                             static_cast<unsigned long long>(list_misses), static_cast<unsigned long long>(list_checked), static_cast<unsigned long long>(list_bad));
        }
        return;
    }
    ++list_misses;
    // the items whose contents change per frame: the animated materials of hi and lo, and water's (below)
    auto dyn_flags = [](const b3view::Scene& sc, std::vector<char>& flags, const void*& key) {
        if (key == sc.items.data() && flags.size() == sc.items.size()) return;
        flags.assign(sc.items.size(), 0);
        for (const int k : sc.anim_items)
            if (std::size_t(k) + sc.item_base < flags.size()) flags[std::size_t(k) + sc.item_base] = 1;
        key = sc.items.data();
    };
    dyn_flags(hi, hi_dyn_, hi_dyn_src_);
    dyn_flags(lo, lo_dyn_, lo_dyn_src_);
    // view.h tick_reuse: the last list's runs reused where provably the same (a hit's keys, a list)
    const bool tr_on = tick_reuse > 0 && lc.valid && lc.epoch == epoch && lc.merge == world_merge && lc.hi_data == hi.items.data() &&
                       lc.hi_n == hi.items.size() && lc.lo_data == lo.items.data() && lc.lo_n == lo.items.size() &&
                       lc.sky_data == sky.items.data() && !lc.head_pos.empty() && lc.head_pos.size() == lc.merged.size();
    if (tick_reuse > 0 && !tr_on) ++tr_.cold;
    std::uint64_t tr_t0 = 0;
    if (tr_on) {
        tr_t0 = b3perf::now_ns();
        tick_reuse_build(src, lc.merged.data(), tr_.merged, 0, tr_);
        if (tick_reuse == 1) {   // the reused build is the list (the keys unchanged: they matched)
            lc.src.swap(tr_.src);
            lc.merged.swap(tr_.merged);
            lc.run_of.swap(tr_.run_of);
            lc.acc_before.swap(tr_.acc_before);
            lc.head_pos.swap(tr_.head_pos);
            lc.dyn.swap(tr_.dyn);
            world_merged += tr_.merges;
            out.insert(out.end(), lc.merged.begin(), lc.merged.end());
            tr_.ns += b3perf::now_ns() - tr_t0;
            ++tr_.misses;
            tick_reuse_log();
            return;
        }
        const std::uint64_t t1 = b3perf::now_ns();   // =2: the reused build's time; the old way's below
        tr_.ns += t1 - tr_t0;
        tr_t0 = t1;
    }
    lc.valid = true;
    lc.merge = world_merge;
    lc.epoch = epoch;
    lc.hi_data = hi.items.data(); lc.hi_n = hi.items.size();
    lc.lo_data = lo.items.data(); lc.lo_n = lo.items.size();
    lc.sky_data = sky.items.data();
    lc.src = src;
    lc.merged.clear();
    lc.merged.reserve(n);
    lc.run_of.resize(n);
    lc.acc_before.resize(n);
    lc.head_pos.clear();
    lc.dyn.clear();
    const b3gfx::DrawItem* const wb = list_water_.data();
    const b3gfx::DrawItem* const hb = hi.items.data();
    const b3gfx::DrawItem* const lb = lo.items.data();
    for (std::size_t r = 0; r < n; ++r) {
        const b3gfx::DrawItem* p = src[r];
        const bool dyn = (p >= wb && p < wb + list_water_.size()) || (p >= hb && p < hb + hi.items.size() && hi_dyn_[std::size_t(p - hb)]) ||
                         (p >= lb && p < lb + lo.items.size() && lo_dyn_[std::size_t(p - lb)]);
        if (dyn) lc.dyn.push_back(std::uint32_t(r));
        lc.acc_before[r] = lc.merged.empty() ? 0 : lc.merged.back().index_count;
        if (world_merge && !lc.merged.empty() && hud_mergeable(lc.merged.back(), *p)) {
            lc.merged.back().index_count += p->index_count;
            ++world_merged;
        } else {
            lc.merged.push_back(*p);
            lc.head_pos.push_back(std::uint32_t(r));
        }
        lc.run_of[r] = std::uint32_t(lc.merged.size() - 1);
    }
    out.insert(out.end(), lc.merged.begin(), lc.merged.end());
    if (tr_on) {   // RACE-LIMIT WP-3 =2: the reused build against the old way's (its list and run tables)
        tr_.plain_ns += b3perf::now_ns() - tr_t0;
        ++tr_.misses;
        ++tr_.checked;
        bool same = tr_.merged.size() == lc.merged.size() && tr_.src == lc.src && tr_.run_of == lc.run_of && tr_.acc_before == lc.acc_before &&
                    tr_.head_pos == lc.head_pos && tr_.dyn == lc.dyn;
        std::size_t at = 0;
        for (; same && at < lc.merged.size(); ++at)
            if (!items_same(tr_.merged[at], lc.merged[at])) same = false;
        if (!same) {
            ++tr_.bad;
            if (tr_.bad <= 8)
                std::printf("[b3live] RACE-LIMIT WP-3 tick reuse check (B3NATIVE_TICK_REUSE 2): miss %llu differs: %zu merged items reused, %zu "
                            "the old way (first item differing %zu; tables %s)\n", (unsigned long long)tr_.misses, tr_.merged.size(),
                            lc.merged.size(), at > 0 ? at - 1 : 0,
                            tr_.run_of == lc.run_of && tr_.acc_before == lc.acc_before && tr_.head_pos == lc.head_pos && tr_.dyn == lc.dyn ? "equal" : "differ");
        }
        tick_reuse_log();
    }
}

// view.h tick_reuse: the merged list for `src` built into tr_ from the cache's last list (list_cache_, read only) as
// static_emit's miss path builds it
void View::tick_reuse_build(const std::vector<const b3gfx::DrawItem*>& src, const b3gfx::DrawItem* oldm, std::vector<b3gfx::DrawItem>& dst,
                            std::size_t d0, TickReuse& t, const std::vector<char>* old_dyn_run) {
    const ListCache& lc = list_cache_;
    const std::size_t n = src.size(), on = lc.src.size(), nruns = lc.head_pos.size();
    t.src.assign(src.begin(), src.end());
    dst.resize(d0);
    dst.reserve(d0 + n);
    t.run_of.resize(n);
    t.acc_before.resize(n);
    t.head_pos.clear();
    t.dyn.clear();
    t.merges = 0;
    const b3gfx::DrawItem* const wb = list_water_.data();
    const b3gfx::DrawItem* const hb = hi.items.data();
    const b3gfx::DrawItem* const lb = lo.items.data();
    auto is_dyn = [&](const b3gfx::DrawItem* p) {   // (static_emit's test)
        return (p >= wb && p < wb + list_water_.size()) || (p >= hb && p < hb + hi.items.size() && hi_dyn_[std::size_t(p - hb)]) ||
               (p >= lb && p < lb + lo.items.size() && lo_dyn_[std::size_t(p - lb)]);
    };
    const std::less<const b3gfx::DrawItem*> before{};
    auto by_addr = [&before](const std::pair<const b3gfx::DrawItem*, std::uint32_t>& a, const std::pair<const b3gfx::DrawItem*, std::uint32_t>& b) {
        return before(a.first, b.first) || (a.first == b.first && a.second < b.second);
    };
    bool sorted = false;
    std::size_t guess = 0;   // the last list's run expected next (after a reused one)
    std::size_t r = 0;
    while (r < n) {
        const b3gfx::DrawItem* p = src[r];
        const bool d = is_dyn(p);
        const bool any = dst.size() > d0;
        const std::uint32_t acc = any ? dst.back().index_count : 0;
        if (world_merge && any && hud_mergeable(dst.back(), *p)) {   // the pass's own step
            if (d) t.dyn.push_back(std::uint32_t(r));
            t.acc_before[r] = acc;
            dst.back().index_count += p->index_count;
            ++t.merges;
            t.run_of[r] = std::uint32_t(dst.size() - d0 - 1);
            ++t.items_built;
            ++r;
            continue;
        }
        // p starts a run: the last list's run with this head, if any
        std::size_t k = nruns;
        if (!d) {
            if (guess < nruns && lc.src[lc.head_pos[guess]] == p) k = guess;
            else {
                if (!sorted) {
                    t.heads.clear();
                    for (std::size_t j = 0; j < nruns; ++j) t.heads.emplace_back(lc.src[lc.head_pos[j]], std::uint32_t(j));
                    std::sort(t.heads.begin(), t.heads.end(), by_addr);
                    sorted = true;
                }
                const auto it = std::lower_bound(t.heads.begin(), t.heads.end(), std::make_pair(p, std::uint32_t(0)), by_addr);
                if (it != t.heads.end() && it->first == p) k = it->second;
            }
        }
        if (k < nruns) {
            const std::size_t p0 = lc.head_pos[k], len = (k + 1 < nruns ? lc.head_pos[k + 1] : on) - p0;
            bool ok = len > 0 && r + len <= n && (old_dyn_run == nullptr || !(*old_dyn_run)[k]);   // (never a run that held a changing item)
            for (std::size_t i = 1; ok && i < len; ++i) ok = src[r + i] == lc.src[p0 + i] && !is_dyn(src[r + i]);
            if (ok) {
                const std::uint32_t ro = std::uint32_t(dst.size() - d0);
                if (old_dyn_run != nullptr && k + 2 < nruns) {   // the next entries' lines on their way (no effect on values)
                    const char* pf = reinterpret_cast<const char*>(oldm + k + 2);
                    for (std::size_t b = 0; b < sizeof(b3gfx::DrawItem); b += 32) __builtin_prefetch(pf + b);
                }
                dst.push_back(oldm[k]);
                t.head_pos.push_back(std::uint32_t(r));
                t.acc_before[r] = acc;
                t.run_of[r] = ro;
                for (std::size_t i = 1; i < len; ++i) {
                    t.acc_before[r + i] = lc.acc_before[p0 + i];
                    t.run_of[r + i] = ro;
                }
                t.merges += len - 1;
                ++t.runs_reused;
                t.items_reused += len;
                guess = k + 1;
                r += len;
                continue;
            }
        }
        if (d) t.dyn.push_back(std::uint32_t(r));   // a new run, built as the pass builds it
        t.acc_before[r] = acc;
        dst.push_back(*p);
        t.head_pos.push_back(std::uint32_t(r));
        t.run_of[r] = std::uint32_t(dst.size() - d0 - 1);
        ++t.runs_built;
        ++t.items_built;
        ++r;
    }
}

void View::tick_reuse_log() {
    const TickReuse& t = tr_;
    if (t.misses == 0 || t.misses % 600 != 0) return;
    const double m = double(t.misses);
    std::printf("[b3live] RACE-LIMIT WP-3 tick reuse (B3NATIVE_TICK_REUSE %d): %llu list cache misses built from the last list (%llu with "
                "other keys built the old way); a miss: runs %.1f reused / %.1f built, sources %.1f reused / %.1f built; %.3f ms a miss "
                "(the old way %.3f ms, =2 only); check %llu compared, %llu differ\n",
                tick_reuse, (unsigned long long)t.misses, (unsigned long long)t.cold, double(t.runs_reused) / m, double(t.runs_built) / m,
                double(t.items_reused) / m, double(t.items_built) / m, double(t.ns) / m / 1e6, t.plain_ns ? double(t.plain_ns) / m / 1e6 : 0.0,
                (unsigned long long)t.checked, (unsigned long long)t.bad);
    std::fflush(stdout);
}

// dlworld fix 3: two items the same in every field (hud_mergeable's list, floats by their bits) and in their range and
// car block
bool View::items_same(const b3gfx::DrawItem& a, const b3gfx::DrawItem& b) {
    if (a.first_index != b.first_index || a.index_count != b.index_count || a.car_ != b.car_) return false;
    return a.vertices == b.vertices && a.indices == b.indices && a.texture == b.texture && a.blend == b.blend &&
           same_bits(a.tint, b.tint) && same_bits(a.model, b.model) && same_bits(a.lighting, b.lighting) &&
           same_bits(a.alpha_ref, b.alpha_ref) && a.shading == b.shading && a.track_type == b.track_type &&
           same_bits(a.track_param, b.track_param) && same_bits(a.instance, b.instance) && a.gs_test == b.gs_test &&
           a.textured == b.textured && same_bits(a.blend_fix, b.blend_fix) && a.cull == b.cull &&
           same_bits(a.uv_scroll, b.uv_scroll) && a.post_fog == b.post_fog && a.effect == b.effect && a.gs_alpha == b.gs_alpha &&
           a.clamp_uv == b.clamp_uv && a.overlay == b.overlay && a.overlay_blend == b.overlay_blend && a.alpha_only == b.alpha_only &&
           a.point_sample == b.point_sample && a.repeat_u == b.repeat_u && a.repeat_v == b.repeat_v && a.sharp_alpha == b.sharp_alpha &&
           same_bits(a.sharp_level, b.sharp_level) && same_bits(a.scissor, b.scissor) && a.overlay_ztest == b.overlay_ztest &&
           a.overlay_zwrite == b.overlay_zwrite && a.fx_alt == b.fx_alt &&   // (fx_alt: RACE-60 crash windows (c))
           same_bits(a.overcast, b.overcast) && same_bits(a.dry, b.dry) && a.night_light == b.night_light &&
           same_bits(a.night_shape, b.night_shape) && a.night_glow == b.night_glow && a.night_emissive == b.night_emissive &&
           a.night_mean == b.night_mean && a.night_cols == b.night_cols && a.night_rows == b.night_rows && a.day_glow == b.day_glow &&
           a.glow_mask == b.glow_mask && a.sun_caster == b.sun_caster && same_bits(a.sun_radius, b.sun_radius) &&
           same_bits(a.bounds, b.bounds) && a.frame_alpha_masked == b.frame_alpha_masked;
}

// r9B (view.h static_prep / hud_prep): the tick-prep worker's jobs, armed, submitted and joined on the render thread
PrepWorker* View::prep_worker() {
    if (!prep_worker_) {
        prep_worker_ = std::make_unique<PrepWorker>();
        std::printf("[b3live] tick prep (r9B): static list on the worker %s, HUD build on the worker %s%s\n", static_prep ? "on" : "off",
                    hud_prep ? "on" : "off", prep_worker_->ok() ? "" : " (no thread: in place)");
        std::fflush(stdout);
    }
    return prep_worker_->ok() ? prep_worker_.get() : nullptr;
}

// view.h prep_hud_worker: the HUD jobs' worker (the tick-prep worker when off or no thread)
PrepWorker* View::hud_worker() {
    if (prep_hud_worker <= 0) return prep_worker();
    if (!prep_hud_worker_) {
        prep_hud_worker_ = std::make_unique<PrepWorker>("B3NATIVE_PREP_HUD_CORE", "prephud");
        std::printf("[b3live] HEAVY-VIEW H1 HUD worker (B3NATIVE_PREP_HUD_WORKER %d): the HUD builds (the frame's, the tick ahead's) and "
                    "the HUD textures' CPU halves on their own tick-prep thread%s; the static part alone on the first\n", prep_hud_worker,
                    prep_hud_worker_->ok() ? "" : " (no thread: the tick-prep worker as before)");
        std::fflush(stdout);
    }
    return prep_hud_worker_->ok() ? prep_hud_worker_.get() : prep_worker();
}

void View::static_keep(const Frame& f, bool game_cull, unsigned epoch, std::vector<b3gfx::DrawItem>::const_iterator first,
                       std::vector<b3gfx::DrawItem>::const_iterator last) {
    ee_forget();   // kept another way than the split join's swap
    if (hb_now_) {   // kept as the list's first n items, taken back by list_done
        static_cache.items.clear();
        static_cache.n = std::size_t(last - first);
        static_cache.in_list = true;
        ++hb_keeps_;
        if (handback_check > 0 && hb_keeps_ % std::uint64_t(handback_check) == 0) hb_ref_.assign(first, last);
    } else
        static_cache.items.assign(first, last);   // merged on its own (pixel-identical either way)
    static_cache.lend = -1;
    static_cache.valid = true;
    static_cache.tick = f.tick;
    static_cache.game_cull = game_cull;
    static_cache.whole = whole_track;
    static_cache.free_view = free_view;
    static_cache.epoch = epoch;
    ++static_built;
}

// view.h head_lend: the tick's static part (the worker's static_out_) kept in a pool entry no one else holds (no slot
// of the render pipe: its frames are done)
bool View::lend_keep() {
    int pick = -1;
    for (int i = 0; i < kHeadPool; ++i) {
        std::shared_ptr<std::vector<b3gfx::DrawItem>>& p = head_pool_[i];
        if (!p) p = std::make_shared<std::vector<b3gfx::DrawItem>>();
        if (p.use_count() != 1) continue;
        pick = i;
        if (i != static_cache.lend) break;
    }
    if (pick < 0) {
        ++lend_fallback_;
        if (lend_fallback_ <= 5 || lend_fallback_ % 600 == 0) {
            std::printf("[b3live] RACE-60 round 2 WP-2 head lend (B3NATIVE_PIPE_HEAD_LEND 1): no pool entry free, the kept part kept the old "
                        "way (%llu times; %llu lent)\n", (unsigned long long)lend_fallback_, (unsigned long long)lend_n_);
            std::fflush(stdout);
        }
        return false;
    }
    if (static_cache.lend < 0 && static_cache.items.capacity())   // (static_cache.items unused while lent: its storage given back)
        std::vector<b3gfx::DrawItem>().swap(static_cache.items);
    head_pool_[pick]->swap(static_out_);
    static_out_.clear();
    static_cache.lend = pick;
    static_cache.lend_gen = ++lend_gen_next_;
    ++lend_n_;
    if (lend_n_ % 1800 == 1) {
        std::printf("[b3live] RACE-60 round 2 WP-2 head lend (B3NATIVE_PIPE_HEAD_LEND 1): %llu kept parts lent from the pool of %d, %llu kept the "
                    "old way (no entry free), %llu copied back for a list without the split\n", (unsigned long long)lend_n_, kHeadPool,
                    (unsigned long long)lend_fallback_, (unsigned long long)lend_unlent_);
        std::fflush(stdout);
    }
    return true;
}

void View::lend_unlend() {
    const std::vector<b3gfx::DrawItem>& p = *head_pool_[static_cache.lend];
    static_cache.items.assign(p.begin(), p.end());
    static_cache.lend = -1;
    ++lend_unlent_;
}

void View::list_done(std::vector<b3gfx::DrawItem>& list) {
    head_ = nullptr;   // the last list's head forgotten (a frame without draw_list draws none)
    if (!static_cache.in_list) return;
    ee_forget();
    static_cache.in_list = false;
    if (list.size() < static_cache.n) {   // (cannot happen: nothing removes items)
        static_cache.valid = false;
        static_cache.items.clear();
        ++hb_lost_;
        return;
    }
    static_cache.items.swap(list);
    static_cache.items.erase(static_cache.items.begin() + std::ptrdiff_t(static_cache.n), static_cache.items.end());
    list.clear();
    ++hb_backs_;
    if (!hb_ref_.empty()) {   // B3_STATIC_HANDBACK_CHECK: the old copy against what came back
        bool same = hb_ref_.size() == static_cache.items.size();
        for (std::size_t k = 0; same && k < hb_ref_.size(); ++k) same = items_same(hb_ref_[k], static_cache.items[k]);
        ++hb_checked_;
        hb_bad_ += !same;
        hb_ref_.clear();
        if (!same || hb_checked_ % 300 == 1) {
            std::printf("[b3live] WP-K static hand-back check (B3_STATIC_HANDBACK_CHECK %d): %llu kept parts compared, %llu differ%s\n", handback_check,
                        (unsigned long long)hb_checked_, (unsigned long long)hb_bad_, same ? "" : ": this one DIFFERS");
            std::fflush(stdout);
        }
    }
    if (hb_backs_ % 1800 == 0) {
        std::printf("[b3live] WP-K static hand-back (B3_STATIC_HANDBACK): %llu keeps without a copy, %llu lists reused without a copy, %llu handed back, %llu lost\n",
                    (unsigned long long)hb_keeps_, (unsigned long long)hb_swaps_, (unsigned long long)hb_backs_, (unsigned long long)hb_lost_);
        std::fflush(stdout);
    }
}

// B3_JOIN_CHECK on a split join: the joined copy merged by draw_list's pass, against the head + the list
void View::split_check(const std::vector<b3gfx::DrawItem>& out) {
    split_check_ = false;
    std::vector<b3gfx::DrawItem>& v = join_ref_;
    if (world_merge) {
        const std::size_t m0 = split_ref_merge0_;
        std::size_t w = m0;
        for (std::size_t r = m0; r < v.size(); ++r) {
            if (w > m0 && hud_mergeable(v[w - 1], v[r])) {
                v[w - 1].index_count += v[r].index_count;
                continue;
            }
            if (w != r) v[w] = std::move(v[r]);
            ++w;
        }
        v.resize(w);
    }
    const std::vector<b3gfx::DrawItem>& h = list_head();
    bool same = v.size() == h.size() + out.size();
    for (std::size_t k = 0; same && k < v.size(); ++k) same = items_same(v[k], k < h.size() ? h[k] : out[k - h.size()]);
    ++join_checked_;
    join_bad_ += !same;
    v.clear();
    if (!same || join_checked_ % 600 == 1) {
        std::printf("[b3live] WP-LIST split join check (B3_JOIN_CHECK %d): %llu lists compared, %llu differ%s\n", join_check,
                    (unsigned long long)join_checked_, (unsigned long long)join_bad_, same ? "" : ": this one DIFFERS");
        std::fflush(stdout);
    }
}

void View::sp_take() {
    if (cull_view_proj != nullptr) {
        std::memcpy(sp_vp_, cull_view_proj, sizeof sp_vp_);
        sp_V_ = sp_vp_;
    } else
        sp_V_ = nullptr;
    sp_guard_ = cull_guard;
    sp_reuse_ = static_reuse;
    sp_V2_ = nullptr;   // view.h cull_vp2: only beside the frame's own matrix
    if (cull_view_proj != nullptr && cull_vp2_on) {
        std::memcpy(sp_vp2_, cull_vp2, sizeof sp_vp2_);
        sp_V2_ = sp_vp2_;
    }
}

// WP-LIST step 4 (view.h static_arm / popcorn_arm)
bool View::armed_match(const b3gfx::Device& dev, const Frame& f, bool game_cull, const float eye[3]) const {
    const StaticArm& a = armed_;
    if (a.by_value && !const_cast<View*>(this)->static_key_match(f, game_cull)) return false;   // L60 WP-1 (static_arm_ahead)
    return (a.by_value || a.f == &f) && a.game_cull == game_cull && std::memcmp(a.eye, eye, sizeof a.eye) == 0 && a.reuse == static_reuse &&
           a.whole == whole_track && a.free_view == free_view && a.has_vp == (cull_view_proj != nullptr) &&
           (!a.has_vp || std::memcmp(a.vp, cull_view_proj, sizeof a.vp) == 0) && std::memcmp(&a.guard, &cull_guard, sizeof a.guard) == 0 &&
           a.has_vp2 == (cull_vp2_on && cull_view_proj != nullptr) && (!a.has_vp2 || std::memcmp(a.vp2, cull_vp2, sizeof a.vp2) == 0) &&
           a.epoch == dev.resource_epoch();
}

void View::popcorn_arm(const Frame& f) {
    if (!show_effects) return;
    effects.particles = show_particles;   // (as draw_list sets it before its own kick)
    effects.popcorn_kick(f.fx, f.tick_cam, corona_view ? *corona_view : f.cam);
    ++arm_stats.pop;
}

// view.h popcorn_kick_early: draw_list's own kick (show_effects) made earlier by the loop, the same objects; the camera
// draw_list passes is corona_view ? *corona_view : f.cam, so a set corona_view (a free view) is skipped
void View::popcorn_kick_early(const Frame& f) {
    ++pop_early.calls;
    if (!show_effects || corona_view || sixty_fxkeep) {
        ++pop_early.skipped;
    } else if (effects.popcorn_pending()) {
        ++pop_early.pending;
    } else {
        effects.particles = show_particles;   // (as draw_list sets it before its own kick)
        effects.popcorn_kick(f.fx, f.tick_cam, f.cam);
        ++(effects.popcorn_pending() ? pop_early.started : pop_early.none);   // (none: no popcorn this frame, or no helper)
    }
    if (pop_early.calls % 3600 == 0) pop_early_log(false);
}

void View::pop_early_log(bool at_exit) const {
    const PopEarlyStats& s = pop_early;
    std::printf("[b3live] RACE-LIMIT T0 item 2 popcorn kick early (B3NATIVE_POPCORN_KICK_EARLY 1)%s: %llu frames: %llu builds started early, "
                "%llu with a build pending already, %llu with no popcorn build, %llu skipped (effects off, a free view or kept effects)\n",
                at_exit ? " at exit" : "", (unsigned long long)s.calls, (unsigned long long)s.started, (unsigned long long)s.pending,
                (unsigned long long)s.none, (unsigned long long)s.skipped);
    std::fflush(stdout);
}

bool View::static_arm(b3gfx::Device& dev, const Frame& f, bool game_cull, const float eye[3]) {
    if (armed_.on || static_fut_.valid()) { ++arm_stats.stat_refused; return false; }
    PrepWorker* pw = static_prep ? prep_worker() : nullptr;
    // (a frame whose part draw_list would take from the kept one: nothing to start)
    if (pw == nullptr || (static_reuse && static_cache.valid && static_cache.tick == f.tick && static_cache.game_cull == game_cull &&
                          static_cache.whole == whole_track && static_cache.free_view == free_view && static_cache.epoch == dev.resource_epoch())) {
        ++arm_stats.stat_refused;
        return false;
    }
    if (animate) {   // as draw_list: the frame's animated materials stepped before the part is started
        anim_states(f, anim_scratch, nullptr);
        b3view::animate(hi, anim_scratch);
        b3view::animate(lo, anim_scratch);
    }
    StaticArm& a = armed_;
    a.on = true;
    a.claimed = 0;
    a.f = &f;
    a.game_cull = game_cull;
    std::memcpy(a.eye, eye, sizeof a.eye);
    a.reuse = static_reuse;
    a.whole = whole_track;
    a.free_view = free_view;
    a.has_vp = cull_view_proj != nullptr;
    if (a.has_vp) std::memcpy(a.vp, cull_view_proj, sizeof a.vp);
    a.guard = cull_guard;
    a.epoch = dev.resource_epoch();
    a.has_vp2 = cull_vp2_on && cull_view_proj != nullptr;
    if (a.has_vp2) std::memcpy(a.vp2, cull_vp2, sizeof a.vp2);
    sp_take();
    static_out_.clear();
    const unsigned epoch = a.epoch;
    static_fut_ = static_submit(pw, [this, &f, game_cull, epoch] {
        const std::uint64_t t0 = b3perf::now_ns();
        static_part(f, game_cull, armed_.eye, epoch, static_out_, 0);
        static_job_ns_ = b3perf::now_ns() - t0;
        b3perf::sample(b3perf::kPrepStatic, static_job_ns_);
    });
    ++arm_stats.stat;
    if (arm_stats.stat % 1800 == 1) arm_log();
    return true;
}

void View::arm_settle() {
    if (armed_.on) {
        static_steal_try();
        static_fut_.get();
        sj_pulled_ = false;   // the dropped part's pull is not the next join's
        armed_.on = false;
        ++arm_stats.stat_dropped;
        if (armed_.by_value) {
            ++varm_stats.dropped_other;
            arm_value_dropped();
        }
    }
    effects.popcorn_settle();
}

// L60 WP-1 (1) (view.h static_arm_ahead)
void View::static_key_fill(StaticKey& k, const Frame& f, bool game_cull) const {
    k.tick = f.tick;
    std::memcpy(k.slot_unit, f.slot_unit, sizeof k.slot_unit);
    std::memcpy(k.slot_kind, f.slot_kind, sizeof k.slot_kind);
    std::memcpy(k.vis, f.vis, sizeof k.vis);
    std::memcpy(k.backdrops, f.backdrops, sizeof k.backdrops);
    k.props_off = f.props_off;
    k.current_unit = f.current_unit;
    k.water_on = f.water_on;
    k.rain = rain_on(f);
    k.hidden = f.hidden;
    k.has_gvp = whole_track && !game_cull;
    if (k.has_gvp) game_view_proj(f.cam, 4.0f, k.gvp);
    k.hi_data = hi.items.data(); k.hi_n = hi.items.size();
    k.lo_data = lo.items.data(); k.lo_n = lo.items.size();
    k.sky_data = sky.items.data(); k.sky_n = sky.items.size();
}

bool View::static_key_match(const Frame& f, bool game_cull) {
    const StaticKey& k = armed_key_;
    if (k.tick != f.tick || std::memcmp(k.slot_unit, f.slot_unit, sizeof k.slot_unit) != 0 || std::memcmp(k.slot_kind, f.slot_kind, sizeof k.slot_kind) != 0 ||
        std::memcmp(k.vis, f.vis, sizeof k.vis) != 0 || std::memcmp(k.backdrops, f.backdrops, sizeof k.backdrops) != 0 || k.props_off != f.props_off ||
        k.current_unit != f.current_unit || k.water_on != f.water_on || k.rain != rain_on(f) || k.hidden != f.hidden ||
        k.has_gvp != (whole_track && !game_cull) || k.hi_data != hi.items.data() || k.hi_n != hi.items.size() || k.lo_data != lo.items.data() ||
        k.lo_n != lo.items.size() || k.sky_data != sky.items.data() || k.sky_n != sky.items.size())
        return false;
    if (k.has_gvp) {
        float m[16];
        game_view_proj(f.cam, 4.0f, m);
        if (std::memcmp(m, k.gvp, sizeof m) != 0) return false;
    }
    if (animate) {   // the materials' states this frame would step to: the ones the arm stepped, bit for bit
        anim_states(f, anim_key_scratch_, nullptr);
        if (anim_key_scratch_.size() != k.anim.size()) return false;
        for (std::size_t j = 0; j < k.anim.size(); ++j) {
            const b3asset::TrackAnimState& a = k.anim[j];
            const b3asset::TrackAnimState& b = anim_key_scratch_[j];
            if (a.cur != b.cur || a.p12 != b.p12 || a.p13 != b.p13 || std::memcmp(&a.period, &b.period, sizeof a.period) != 0 ||
                std::memcmp(&a.t, &b.t, sizeof a.t) != 0)
                return false;
        }
    }
    return true;
}

void View::arm_value_dropped() {
    armed_.by_value = false;
    // the materials as they were before the arm stepped them, when the scene is the one the arm stepped
    const StaticKey& k = armed_key_;
    if (animate && anim_before_ok_ && k.hi_data == hi.items.data() && k.hi_n == hi.items.size() && k.lo_data == lo.items.data() &&
        k.lo_n == lo.items.size() && anim_before_.size() == hi.model.track_anims.size()) {
        anim_scratch = anim_before_;
        b3view::animate(hi, anim_scratch);
        b3view::animate(lo, anim_scratch);
        ++varm_stats.restored;
    }
    anim_before_ok_ = false;
}

bool View::static_arm_ahead(b3gfx::Device& dev, const Frame& f, bool game_cull, const float eye[3]) {
    if (!arm_idle() || (rain_on(f) && !rain_dry_built) || (animate && anim_scratch.size() != hi.model.track_anims.size())) {
        ++varm_stats.refused;   // (pending; draw_list builds the rain's roofs first; the materials never stepped on this scene)
        return false;
    }
    anim_before_ = anim_scratch;   // (the states applied now: draw_list's last step)
    anim_before_ok_ = animate;
    static_key_fill(armed_key_, f, game_cull);   // (the scene's arrays as the job will read them)
    if (!static_arm(dev, f, game_cull, eye)) {
        anim_before_ok_ = false;
        ++varm_stats.refused;
        return false;
    }
    armed_.by_value = true;
    if (animate) armed_key_.anim = anim_scratch;   // (static_arm stepped them for f)
    else armed_key_.anim.clear();
    ++varm_stats.armed;
    return true;
}

void View::value_arm_drop() {
    if (!armed_.on || !armed_.by_value) return;
    static_steal_try();
    static_fut_.get();
    sj_pulled_ = false;   // the dropped part's pull is not the next join's
    armed_.on = false;
    ++arm_stats.stat_dropped;
    arm_value_dropped();
}

std::uint64_t View::arm_wait() {
    if (!armed_.on || !static_fut_.valid()) return 0;
    const std::uint64_t t0 = b3perf::now_ns();
    static_steal_try();
    static_fut_.wait();
    return b3perf::now_ns() - t0;
}

// L60 WP-1 (2) (view.h coh_): a static part's coherent cull setup and totals
bool View::coh_begin(const float* V, const float eye[3], float g, unsigned epoch, bool chunked) {
    Coherent& c = coh_;
    static const int env_on = [] { const char* e = std::getenv("B3NATIVE_STATIC_COHERENT"); return e && *e ? std::atoi(e) : 0; }();
    static const int env_every = [] { const char* e = std::getenv("B3NATIVE_STATIC_COHERENT_EVERY"); return e && *e ? std::max(1, std::atoi(e)) : 8; }();
    static const bool env_check = [] { const char* e = std::getenv("B3NATIVE_STATIC_COHERENT_CHECK"); return e && *e == '1'; }();
    static const int env_ring = [] { const char* e = std::getenv("B3NATIVE_STATIC_COHERENT_RING"); return e && *e ? std::clamp(std::atoi(e), 0, 256) : 32; }();
    c.mode = env_on == 1 || env_on == 2 ? env_on : 0;
    c.on = c.mode != 0;
    c.every = env_every;
    c.check = env_check || c.mode == 2;   // =2 checks every answer
    c.ring = env_ring >= 2 ? env_ring : 0;
    c.use = false;
    if (!c.on) return false;
    if (c.ring > 0 && chunked) return false;   // the chunked part (STATIC_CHUNK) runs the plain tests
    if (c.ring > 0) {   // this part a reference of its own in the ring; every live reference's bounds against it
        if (int(c.refs.size()) != c.ring) c.refs.assign(std::size_t(c.ring), Coherent::Ref{});
        const double dg = double(g);
        double q[5][4];
        for (int i = 0; i < 4; ++i) {
            const double rx = V[4 * i + 0], ry = V[4 * i + 1], rw = V[4 * i + 3];
            q[0][i] = rx + dg * rw; q[1][i] = dg * rw - rx; q[2][i] = ry + dg * rw; q[3][i] = dg * rw - ry; q[4][i] = rw;
        }
        double sx = 0, sy = 0, sw = 0;
        for (int i = 0; i < 4; ++i) { sx += std::fabs(double(V[4 * i])); sy += std::fabs(double(V[4 * i + 1])); sw += std::fabs(double(V[4 * i + 3])); }
        const double S = std::max(sx, sy) + dg * sw;
        if (++c.gen == 0) {   // (the wrap: every memo's gen forgotten with the ring)
            c.gen = 1;
            for (Coherent::Ref& r : c.refs) r.live = false;
        }
        c.cur = c.gen;
        Coherent::Ref& me = c.refs[c.cur % std::uint32_t(c.ring)];
        me.gen = c.cur;
        me.live = true;
        for (int a = 0; a < 3; ++a) me.e0[a] = double(eye[a]);
        for (int p = 0; p < 5; ++p) {
            for (int a = 0; a < 3; ++a) me.q0[p][a] = q[p][a];
            me.c0[p] = q[p][0] * me.e0[0] + q[p][1] * me.e0[1] + q[p][2] * me.e0[2] + q[p][3];
        }
        me.s0 = S;
        me.g0 = g;
        me.epoch0 = epoch;
        me.E0 = std::max(std::fabs(me.e0[0]), std::max(std::fabs(me.e0[1]), std::fabs(me.e0[2])));
        me.A = me.B = 0;
        me.K = 4e-6 * S;   // (its own memos: as the old reference part's)
        for (Coherent::Ref& r : c.refs) {
            if (!r.live || r.gen == c.cur) continue;
            if (r.g0 != g || r.epoch0 != epoch) { r.live = false; continue; }   // (another guard band / device epoch: gone)
            double A = 0, B = 0;
            for (int p = 0; p < 5; ++p) {
                double a1 = 0;
                for (int a = 0; a < 3; ++a) a1 += std::fabs(q[p][a] - r.q0[p][a]);
                const double cp = q[p][0] * r.e0[0] + q[p][1] * r.e0[1] + q[p][2] * r.e0[2] + q[p][3];
                A = std::max(A, a1);
                B = std::max(B, std::fabs(cp - r.c0[p]));
            }
            r.A = A * (1.0 + 1e-9) + 1e-12;
            r.B = B + 1e-6;
            r.K = 2e-6 * (S + r.s0);
        }
        c.build = true;
        for (int a = 0; a < 3; ++a) c.e0[a] = me.e0[a];
        c.K = me.K;
        c.E0 = me.E0;
        c.part_tests = c.part_hits = 0;
        ++c.rebuilds;
        c.use = true;
        return true;
    }
    // the five plane vectors clip_one tests (x >= -gw, x <= gw, y >= -gw, y <= gw, w > 0), in double (exact products)
    const double dg = double(g);
    double q[5][4];
    for (int i = 0; i < 4; ++i) {
        const double rx = V[4 * i + 0], ry = V[4 * i + 1], rw = V[4 * i + 3];
        q[0][i] = rx + dg * rw; q[1][i] = dg * rw - rx; q[2][i] = ry + dg * rw; q[3][i] = dg * rw - ry; q[4][i] = rw;
    }
    // the evaluation's size: T <= S * (max |corner| + 1), for each side's float rounding
    double sx = 0, sy = 0, sw = 0;
    for (int i = 0; i < 4; ++i) { sx += std::fabs(double(V[4 * i])); sy += std::fabs(double(V[4 * i + 1])); sw += std::fabs(double(V[4 * i + 3])); }
    const double S = std::max(sx, sy) + dg * sw;
    const std::uint64_t pt = c.part_tests, ph = c.part_hits;
    const bool was_build = c.build;
    c.part_tests = c.part_hits = 0;
    const bool rebuild = !c.ref || g != c.g0 || epoch != c.epoch0 || c.parts_since >= c.every || (!was_build && pt >= 32 && ph * 2 < pt);
    if (rebuild) {
        if (++c.gen == 0) c.gen = 1;
        c.ref = true;
        for (int a = 0; a < 3; ++a) c.e0[a] = double(eye[a]);
        for (int p = 0; p < 5; ++p) {
            for (int a = 0; a < 3; ++a) c.q0[p][a] = q[p][a];
            c.c0[p] = q[p][0] * c.e0[0] + q[p][1] * c.e0[1] + q[p][2] * c.e0[2] + q[p][3];
        }
        c.s0 = S;
        c.g0 = g;
        c.epoch0 = epoch;
        c.parts_since = 0;
        c.build = true;
        c.A = c.B = 0;
        c.K = 4e-6 * S;
        ++c.rebuilds;
    } else {
        c.build = false;
        double A = 0, B = 0;
        for (int p = 0; p < 5; ++p) {
            double a1 = 0;
            for (int a = 0; a < 3; ++a) a1 += std::fabs(q[p][a] - c.q0[p][a]);
            const double cp = q[p][0] * c.e0[0] + q[p][1] * c.e0[1] + q[p][2] * c.e0[2] + q[p][3];
            A = std::max(A, a1);
            B = std::max(B, std::fabs(cp - c.c0[p]));
        }
        c.A = A * (1.0 + 1e-9) + 1e-12;
        c.B = B + 1e-6;   // (the double sums' own rounding: far below this)
        c.K = 2e-6 * (S + c.s0);
    }
    c.E0 = std::max(std::fabs(c.e0[0]), std::max(std::fabs(c.e0[1]), std::fabs(c.e0[2])));
    ++c.parts_since;
    c.use = true;
    return true;
}

void View::coh_end(std::uint64_t) {
    Coherent& c = coh_;
    ++c.parts;
    c.tests += c.part_tests;
    c.hits += c.part_hits;
    if (c.parts % 600 == 0) {
        std::printf("[b3live] WP-1 coherent cull (B3NATIVE_STATIC_COHERENT 1, every %d): %llu parts, %llu references; tests %.1f a part, "
                    "%.1f%% answered from the kept class (%llu memos made)\n",
                    c.every, (unsigned long long)c.parts, (unsigned long long)c.rebuilds, double(c.tests) / double(c.parts),
                    c.tests ? 100.0 * double(c.hits) / double(c.tests) : 0.0, (unsigned long long)c.built);
        if (c.ring > 0)
            std::printf("[b3live] DT-CUT coherent cull ring (B3NATIVE_STATIC_COHERENT %d, ring %d): memos answered from an older part %llu, "
                        "made again %llu, same-part answers %llu\n", c.mode, c.ring, (unsigned long long)c.ring_hits,
                        (unsigned long long)c.ring_built, (unsigned long long)c.ring_dup);
        if (c.check)
            std::printf("[b3live] WP-1 coherent cull check (B3NATIVE_STATIC_COHERENT_CHECK / =2): %llu answers checked, %llu differ\n",
                        (unsigned long long)c.checked, (unsigned long long)c.bad);
        std::fflush(stdout);
    }
}

void View::arm_log() const {
    const ArmStats& s = arm_stats;
    std::printf("[b3live] WP-LIST armed (step 4): popcorn kicks %llu; static parts started ahead %llu: %llu taken, %llu dropped (another frame), "
                "%llu refused (one pending, kept or no worker)\n", (unsigned long long)s.pop, (unsigned long long)s.stat,
                (unsigned long long)s.stat_taken, (unsigned long long)s.stat_dropped, (unsigned long long)s.stat_refused);
    std::fflush(stdout);
}

// B3NATIVE_PREP_RAISE_SAFE; view.h prep_raise_safe: the tick-prep worker's jobs that found core 1 (run unraised), core
// 0 under mode 2 (unraised), raised elsewhere with core 1 out of the mask
namespace {
constexpr unsigned kPrepCore1 = 0x20000u, kPrepCore3 = 0x80000u;
std::atomic<unsigned long long> g_prep_rs_core1{0}, g_prep_rs_core0{0}, g_prep_rs_raised{0}, g_prep_rs_refused{0};
std::atomic<unsigned long long> g_prep_rs_migrated{0};   // core-0 jobs that left core 0 after the yield
}  // namespace

// view.h StaticSteal: the static part's job, claimed by whichever side gets to it first
std::future<void> View::static_submit(PrepWorker* pw, std::function<void()> job) {
    if (static_chunk > 0 && !sc_) {   // B3NATIVE_STATIC_CHUNK: the chunks' state
        sc_ = std::make_shared<StaticChunks>();
        std::printf("[b3live] DT-RG E2 static chunks (B3NATIVE_STATIC_CHUNK 1, N %d): the tick-prep static part in chunks, shared with the "
                    "render thread at its wait\n", static_chunk_n);
        std::fflush(stdout);
    }
    return steal_submit(pw, std::move(job), static_prio_at, static_st_);
}

// view.h hud_st_: a claimable job (StaticSteal) at `prio` (0 the worker's own)
std::future<void> View::steal_submit(PrepWorker* pw, std::function<void()> job, int prio, std::shared_ptr<StaticSteal>& slot) {
    auto st = std::make_shared<StaticSteal>();
    st->job = std::move(job);
    st->t_sub = b3perf::now_ns();
    st->pw = pw;   // DT-SJ R1 (prep_pull_try: the worker's thread id)
    slot = st;
    // B3NATIVE_PREP_WAKE=1, default 0; view.h prep_wake: the worker raised to `prio` before it is woken
    // (PrepWorker::submit_at), not only once the job has started
    const int rs = prep_raise_safe > 0 && pw && (pw->mask() & kPrepCore1) ? prep_raise_safe : 0;
    // pp the pull's handshake after the job (B3NATIVE_PREP_PULL; not with PREP_WAKE: prep_pull_try refuses then), cores
    // the job's start / end core read (the pull's condition, the per-pass record)
    const int pp = prep_pull > 0 && !prep_wake ? prep_pull : 0;
    const bool cores = pp > 0 || t60pt_on || t60_parts || static_arm_steal > 0;
    auto run = [st, prio, rs, pp, cores] {
        int e = 0;
        if (!st->state.compare_exchange_strong(e, 1)) return;   // the render thread's already (stolen)
#if defined(__vita__)
        // view.h static_prio_at: this job at that priority, the worker's own back after it
        const int own = prio ? sceKernelGetThreadCurrentPriority() : 0;
        // never at `prio` (158) on core 1 against the render thread's 160.
        bool raise = prio && own != prio;
        int old_mask = -1;
        // B3NATIVE_PREP_RAISE_SAFE=3: a job found on core 0 has its mask narrowed to cores 1 + 3 and yields so that it
        // moves off core 0
        if (raise && rs == 3) {
            const int cpu = sceKernelGetCpuId();
            if (cpu == 0) {
                old_mask = sceKernelGetThreadCpuAffinityMask(sceKernelGetThreadId());
                if (old_mask > 0 && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(kPrepCore1 | kPrepCore3)) >= 0) {
                    sceKernelDelayThread(0);   // (a reschedule: the narrowed mask takes the thread off core 0)
                    const int now = sceKernelGetCpuId();
                    if (now != 0) g_prep_rs_migrated.fetch_add(1, std::memory_order_relaxed);
                    if (now == 3) {
                        if (sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(kPrepCore3)) >= 0) {
                            g_prep_rs_raised.fetch_add(1, std::memory_order_relaxed);
                        } else {   // (core 3 only refused: unraised)
                            raise = false;
                            g_prep_rs_refused.fetch_add(1, std::memory_order_relaxed);
                        }
                    } else {   // (on core 1, or still on 0: unraised, as mode 2)
                        raise = false;
                        (now == 1 ? g_prep_rs_core1 : g_prep_rs_core0).fetch_add(1, std::memory_order_relaxed);
                    }
                } else {   // (mask unknown or refused: not raised)
                    old_mask = -1;
                    raise = false;
                    g_prep_rs_refused.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        if (raise && rs > 0 && old_mask <= 0) {   // (mode 3's core-0 job settled above)
            const int cpu = sceKernelGetCpuId();
            if (cpu == 1 || (cpu == 0 && rs >= 2)) {
                raise = false;
                (cpu == 1 ? g_prep_rs_core1 : g_prep_rs_core0).fetch_add(1, std::memory_order_relaxed);
            } else {
                old_mask = sceKernelGetThreadCpuAffinityMask(sceKernelGetThreadId());
                const unsigned narrow = rs >= 2 ? kPrepCore3 : (old_mask > 0 ? unsigned(old_mask) & ~kPrepCore1 : 0u);
                if (old_mask > 0 && narrow && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(narrow)) >= 0) {
                    g_prep_rs_raised.fetch_add(1, std::memory_order_relaxed);
                } else {   // (mask unknown or refused: not raised, as on core 1)
                    old_mask = -1;
                    raise = false;
                    g_prep_rs_refused.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        if (raise && sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio) >= 0) st->prio_ran = true;
        if (pp > 0) st->rest_prio = prio ? own : sceKernelGetThreadCurrentPriority();   // the priority a pull puts back
        const int cpu0 = cores ? sceKernelGetCpuId() : -1;
#else
        (void)prio;
        (void)rs;
        (void)pp;
        const int cpu0 = cores ? 0 : -1;   // (elsewhere: core "0", only so that the record says the job started)
#endif
        st->t_start = b3perf::now_ns();
        // the start core published after t_start / prio_ran / rest_prio (release; prep_pull_try and R3 read it first)
        st->core.store(cpu0, std::memory_order_release);
        const std::uint64_t c0 = hud_thread_cpu_ns();
        st->job();
        st->cpu = hud_thread_cpu_ns() - c0;
        st->t_end = b3perf::now_ns();
#if defined(__vita__)
        if (cores) st->core_end = sceKernelGetCpuId();
        // a pull begun by the render thread (1) is finished (3) before the priority / mask go back; else none from now
        // (2).
        bool pulled = false;
        if (pp > 0) {
            if (pp >= 2) st->clk_end = hud_thread_cpu_ns();
            int e = 0;
            if (!st->pull.compare_exchange_strong(e, 2)) {
                while (st->pull.load(std::memory_order_acquire) != 3) sceKernelDelayThread(20);
                pulled = st->pre_mask > 0;
            }
        }
        // (priority first, then the mask: a move to core 1 only at the worker's own priority)
        if (raise) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, own);
        if (old_mask > 0) sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, old_mask);
        else if (pulled) sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, st->pre_mask);   // the mask before the pull
#else
        if (cores) st->core_end = 0;
#endif
    };
    if (prep_wake && prio && !rs) {   // (no raise before the wake while RAISE_SAFE decides on the worker)
        ++t60.wakes;
        static bool said = false;   // (one line a run: the switch is on and used)
        if (!said) {
            said = true;
            std::printf("[b3live] RACE-60 F2 prep wake (B3NATIVE_PREP_WAKE 1): the tick-prep worker raised to %d before each static / HUD job's wake\n", prio);
            std::fflush(stdout);
        }
        return pw->submit_at(std::move(run), prio);
    }
    return pw->submit(std::move(run));
}

// view.h prep_pull: the started job's worker moved to core 1 before the render thread blocks on it
bool View::prep_pull_try(StaticSteal& st, int k) {
#if defined(__vita__)
    if (prep_pull <= 0 || prep_wake || st.pw == nullptr || st.state.load() != 1) return false;
    const int c = st.core.load(std::memory_order_acquire);
    if (c != 0 && c != 3) return false;   // (not started yet: -1; or on core 1 already)
    if (k == 0 && static_chunk > 0) {   // (a chunked job: the render thread helps instead)
        ++sj_stats_.pull_refused;
        return false;
    }
    int e = 0;
    if (!st.pull.compare_exchange_strong(e, 1)) return false;   // (the job ended: 2)
    const int thid = st.pw->thid();
    const int m = thid >= 0 ? sceKernelGetThreadCpuAffinityMask(thid) : -1;
    bool ok = m > 0;
    if (ok && st.prio_ran && st.rest_prio > 0)   // never at the raise (158) on core 1 against the render thread's 160
        ok = sceKernelChangeThreadPriority(thid, st.rest_prio) >= 0;
    if (ok) ok = sceKernelChangeThreadCpuAffinityMask(thid, int(kPrepCore1)) >= 0;
    st.pre_mask = ok ? m : 0;   // (0: nothing moved, nothing put back)
    st.t_pull = b3perf::now_ns();
    if (ok && prep_pull >= 2) {   // the probe: the worker's run clock now
        SceKernelThreadInfo info{};
        info.size = sizeof info;
        st.clk_pull = sceKernelGetThreadInfo(thid, &info) >= 0 ? std::uint64_t(info.runClocks) * 1000u : 0;
    }
    st.pull.store(3, std::memory_order_release);
    if (!ok) {
        ++sj_stats_.pull_refused;
        return false;
    }
    ++sj_stats_.pulls[k < 0 ? 0 : k > 2 ? 2 : k];
    return true;
#else
    (void)st;
    (void)k;
    return false;
#endif
}

// a pulled job's rest (after its wait: t_end, core_end and clk_end written before the future was set)
void View::pull_done(const StaticSteal& st, T60Pass& p) {
    sj_stats_.pull_end1 += st.core_end == 1;
    const std::uint64_t l = st.t_end > st.t_pull ? st.t_end - st.t_pull : 0;
    sj_stats_.pull_left_ns += l;
    p.pull_left_ns += l;
    if (st.clk_pull && st.clk_end > st.clk_pull) {
        sj_stats_.pull_left_cpu_ns += st.clk_end - st.clk_pull;
        p.pull_left_cpu_ns += st.clk_end - st.clk_pull;
        ++sj_stats_.pull_clk_n;
    }
}

// view.h static_claim_run: the armed part, still queued, run here now; its join later finds it done
bool View::static_claim_run(int why) {
    const std::shared_ptr<StaticSteal> st = static_st_;
    if (!armed_.on || !st || st->state.load() != 0) return false;
    if (static_chunk > 0) {   // (a chunked job's chunks: not claimed outside a wait)
        ++sj_stats_.claim_refused;
        return false;
    }
    int e = 0;
    if (!st->state.compare_exchange_strong(e, 2)) return false;   // (the worker took it meanwhile)
    const std::uint64_t t0 = b3perf::now_ns();
    st->job();
    const std::uint64_t d = b3perf::now_ns() - t0;
    st->claimed = why;
    armed_.claimed = why;
    std::promise<void> done;   // the waits find it ready (the worker's copy skips the job)
    done.set_value();
    static_fut_ = done.get_future();
    if (why == 1) {
        ++sj_stats_.idle_runs;
        sj_stats_.idle_ns += d;
        t60p.flags |= kPtIdleRunHere;
    } else {
        ++sj_stats_.steal_runs;
        sj_stats_.steal_ns += d;
        t60p.flags |= kPtArmStealHere;
    }
    t60p.claim_ns += d;
    return true;
}

void View::static_steal_try() {
    const std::shared_ptr<StaticSteal> st = std::move(static_st_);   // one wait per job (later gets find none)
    static_st_.reset();
    if (!st) return;
    ++t60.joins;
    const bool lf = b3live::longframe_split_on();   // the static job's parts in the LONG-1 split
    int e = 0;
    if (static_steal && st->state.compare_exchange_strong(e, 2)) {   // not started on the worker: run here
        const std::uint64_t t0 = b3perf::now_ns();
        if (static_chunk > 0) tl_sc_render = true;   // a chunked job's chunks all run here
        st->job();
        if (static_chunk > 0) tl_sc_render = false;
        ++t60.stolen;
        t60.steal_ns += b3perf::now_ns() - t0;
        if (lf) {
            b3live::loop_phase_add(b3live::kLpStaSteal, b3perf::now_ns() - t0);
            b3live::loop_phase_add(b3live::kLpStaStealN, 1);
        }
        t60.steal_late_ns += t0 - st->t_sub;
        t60p.flags |= kPtStolen;
        t60p.steal_ns += b3perf::now_ns() - t0;
        std::promise<void> done;   // the caller's get / wait finds it ready (the worker's copy skips the job)
        done.set_value();
        static_fut_ = done.get_future();
        if (static_chunk > 0) static_chunk_count(true);
        return;
    }
    std::uint64_t w0 = 0;
    if (static_chunk > 0 && sc_) {   // B3NATIVE_STATIC_CHUNK: the chunks the worker has not claimed run here first
        const std::uint64_t h0 = b3perf::now_ns();
        w0 = h0;   // (the help is the join's too, in kLpStaWait)
        tl_sc_render = true;
        const int ran = static_chunk_work(*sc_);
        tl_sc_render = false;
        if (ran > 0) sc_stats_.help_ns += b3perf::now_ns() - h0;
    } else if (lf) w0 = b3perf::now_ns();
    const b3live::LoopStallMark stall0 = b3live::loop_stall_mark();
    const bool pulled = prep_pull_try(*st, 0);   // DT-SJ R1 (off: false at once)
    static_fut_.wait();   // (then only the worker's chunk in flight, and the tail if it finishes the last one)
    b3live::loop_stall_end("static job wait", "static_steal_try: static_fut_.wait (the tick-prep worker's static job)", stall0);
    if (lf) b3live::loop_phase_add(b3live::kLpStaWait, b3perf::now_ns() - w0);
    if (static_chunk > 0) static_chunk_count(false);
    if (st->claimed) t60p.flags |= st->claimed == 1 ? kPtIdle : kPtArmSteal;   // run here outside the wait
    if (pulled) {
        t60p.flags |= kPtPulled;
        sj_pulled_ = true;
        pull_done(*st, t60p);
    }
    if (st->state.load() == 1) {   // the worker's run (the per-pass record)
        t60p.flags |= kPtRan;
        t60p.queue_ns += st->t_start - st->t_sub;
        t60p.run_ns += st->t_end - st->t_start;
        t60p.run_cpu_ns += st->cpu;
        t60p.st_core0 = st->core.load(std::memory_order_acquire);
        t60p.st_core1 = st->core_end;
    }
    if (st->state.load() == 1) {
        ++t60.ran;
        t60.prio_jobs += st->prio_ran;
        t60.queue_ns += st->t_start - st->t_sub;
        t60.run_ns += st->t_end - st->t_start;
        t60.cpu_ns += st->cpu;
        if (lf) {
            b3live::loop_phase_add(b3live::kLpStaQueue, st->t_start - st->t_sub);
            b3live::loop_phase_add(b3live::kLpStaRun, st->t_end - st->t_start);
        }
    }
}

bool View::hud_steal_try(std::shared_ptr<StaticSteal>& slot, std::future<void>& fut) {
    const int k = &slot == &spec_st_ ? 1 : 0;
    const std::shared_ptr<StaticSteal> st = std::move(slot);
    slot.reset();
    if (!st) return false;
    ++t60.hud_waits[k];
    const std::uint64_t t0 = b3perf::now_ns();
    int e = 0;
    if (hud_steal && st->state.compare_exchange_strong(e, 2)) {   // not started on the worker: run here
        st->job();
        if (k == 1) {
            t60p.flags |= kPtSpec | kPtSpecStolen;
            t60p.spec_ns += b3perf::now_ns() - t0;
        }
        ++t60.hud_stolen[k];
        t60.hud_steal_ns[k] += b3perf::now_ns() - t0;
        if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpHudStealHere, b3perf::now_ns() - t0);
        std::promise<void> done;   // the caller's get finds it ready (the worker's copy skips the job)
        done.set_value();
        fut = done.get_future();
        return true;
    }
    // view.h static_arm_steal: the build ahead started on the worker, the armed static part queued behind it: run here
    // first (mode 1: when the build's expected rest covers B3NATIVE_STATIC_ARM_STEAL_MIN_MS)
    if (k == 1 && static_arm_steal > 0 && static_queued() && st->state.load() == 1) {
        const int c = st->core.load(std::memory_order_acquire);
        const std::uint64_t now = b3perf::now_ns(), ran = c >= 0 && now > st->t_start ? now - st->t_start : 0;
        if (static_arm_steal == 1 && c == 1) ++sj_stats_.steal_skip_core1;   // (the build on core 1 runs while this thread waits)
        else if (static_arm_steal == 1 && (ahead_ema_ns_ == 0 || ahead_ema_ns_ < ran + arm_steal_min_ns)) ++sj_stats_.steal_skip_short;
        else static_claim_run(2);
    }
    const bool pulled = prep_pull_try(*st, k == 1 ? 2 : 1);   // DT-SJ R1 (off: false at once)
    fut.wait();
    t60.hud_wait_ns[k] += b3perf::now_ns() - t0;
    if (pulled) {
        if (k == 1) t60p.flags |= kPtSpecPulled;
        T60Pass scratch;   // (the HUD jobs' rest: the line only)
        pull_done(*st, scratch);
    }
    if (k == 1) {   // DT-SJ M (the per-pass record); R3's EMA of the build's run on the worker
        t60p.flags |= kPtSpec;
        t60p.spec_ns += b3perf::now_ns() - t0;
        if (st->state.load() == 1) {
            t60p.sp_core0 = st->core.load(std::memory_order_acquire);
            t60p.sp_core1 = st->core_end;
            const std::uint64_t r = st->t_end > st->t_start ? st->t_end - st->t_start : 0;
            ahead_ema_ns_ = ahead_ema_ns_ == 0 ? r : ahead_ema_ns_ - ahead_ema_ns_ / 8 + r / 8;
        }
    }
    if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpHudWorkWait, b3perf::now_ns() - t0);
    if (st->state.load() == 1) {
        ++t60.hud_ran[k];
        t60.hud_prio[k] += st->prio_ran;
    }
    return false;
}

void View::tick60_log() {
    Tick60Stats& s = t60;
    auto ms = [](std::uint64_t ns, std::uint64_t n) { return n ? double(ns) / double(n) / 1e6 : 0.0; };
    std::printf("[b3live] TICK-60 static part (B3NATIVE_STATIC_STEAL %d): %llu tick joins: own work before the join %.2f ms, the join's wait %.2f ms; "
                "%llu jobs on the worker: queued %.2f ms, run %.2f ms wall, %.2f ms CPU; %llu stolen (run here %.2f ms, %.2f ms after the submit) of %llu waits\n",
                static_steal ? 1 : 0, (unsigned long long)s.tick_joins, ms(s.own_ns, s.tick_joins), ms(s.wait_ns, s.tick_joins),
                (unsigned long long)s.ran, ms(s.queue_ns, s.ran), ms(s.run_ns, s.ran), ms(s.cpu_ns, s.ran), (unsigned long long)s.stolen,
                ms(s.steal_ns, s.stolen), ms(s.steal_late_ns, s.stolen), (unsigned long long)s.joins);
    static const char* const names[10] = {"head (the static part's start / reuse, materials, HUD submit)", "props", "cars (tables, fades, popcorn / prefog kicks, env map, vehicle_draws)",
                                          "effects.draw + headlights", "crash / barriers", "popcorn + particles", "coronas + rain", "sparks + flash",
                                          "static join (wait / steal)", "after (prefetch_load, merge, checks)"};
    for (int kd = 0; kd < 2 && t60_parts; ++kd) {
        if (s.part_n[kd] == 0) continue;
        std::printf("[b3live] TICK-60 draw_list parts, %s frames (%llu): %.2f ms wall, %.2f ms CPU;", kd == 0 ? "tick" : "in-between",
                    (unsigned long long)s.part_n[kd], ms(s.dl_ns[kd], s.part_n[kd]), ms(s.dl_cpu[kd], s.part_n[kd]));
        for (int k = 0; k < 10; ++k) std::printf(" %s %.2f%s", names[k], ms(s.part_ns[kd][k], s.part_n[kd]), k < 9 ? "," : " ms\n");
        if (kd == 0 && t60_slow_ns) {   // B3NATIVE_TICK60_SLOW_MS: the slow tick lists' own parts
            std::printf("[b3live] TICK-60 draw_list parts, slow tick frames (draw_list >= %.1f ms; %llu of %llu): %.2f ms wall, %.2f ms CPU;",
                        double(t60_slow_ns) / 1e6, (unsigned long long)s.slow_n, (unsigned long long)s.part_n[0], ms(s.slow_dl, s.slow_n),
                        ms(s.slow_cpu, s.slow_n));
            for (int k = 0; k < 10; ++k) std::printf(" %s %.2f%s", names[k], ms(s.slow_ns[k], s.slow_n), k < 9 ? "," : " ms\n");
        }
    }
    if (t60_parts && (static_prio_at || static_propmemo))   // (the builds this run, not this window's: built once a load)
        std::printf("[b3live] TICK-60 round 2: static jobs at priority %d (B3NATIVE_STATIC_PRIO_AT) %llu of %llu run on the worker; prop memo "
                    "(B3NATIVE_STATIC_PROPMEMO %d) %llu builds, %llu checked, %llu differ\n", static_prio_at, (unsigned long long)s.prio_jobs,
                    (unsigned long long)s.ran, static_propmemo, (unsigned long long)pm_builds_run_.load(std::memory_order_relaxed),
                    (unsigned long long)s.pm_checked, (unsigned long long)s.pm_bad);
    if (hud_steal || hud_prio_at || static_emit_here) {
        auto u = [](std::uint64_t v) { return (unsigned long long)v; };
        std::printf("[b3live] TICK-60 round 3: HUD jobs (B3NATIVE_HUD_STEAL %d, HUD_PRIO_AT %d): the frame's build %llu waits, %llu stolen (%.2f ms "
                    "here), %llu run by the worker (%llu at the priority; waited %.2f ms); the build ahead %llu waits, %llu stolen (%.2f ms here), "
                    "%llu run by the worker (%llu at the priority; waited %.2f ms); static emit at the join (B3NATIVE_STATIC_EMIT_HERE %d) %llu, "
                    "%.2f ms each\n", hud_steal ? 1 : 0, hud_prio_at, u(s.hud_waits[0]), u(s.hud_stolen[0]), ms(s.hud_steal_ns[0], s.hud_stolen[0]),
                    u(s.hud_ran[0]), u(s.hud_prio[0]), ms(s.hud_wait_ns[0], s.hud_waits[0] - s.hud_stolen[0]), u(s.hud_waits[1]), u(s.hud_stolen[1]),
                    ms(s.hud_steal_ns[1], s.hud_stolen[1]), u(s.hud_ran[1]), u(s.hud_prio[1]), ms(s.hud_wait_ns[1], s.hud_waits[1] - s.hud_stolen[1]),
                    static_emit_here ? 1 : 0, u(s.emit_here), ms(s.emit_ns, s.emit_here));
        if (s.emit_cpu_n)   // the join's emit, wall against the render thread's CPU in it
            std::printf("[b3live] TICK-60 round 3 emit at the join: %llu, %.2f ms wall, %.2f ms CPU each\n", u(s.emit_cpu_n),
                        ms(s.emit_ns, s.emit_here), ms(s.emit_cpu_ns, s.emit_cpu_n));
    }
    sj_log(false);
    if (prep_raise_safe > 0) {
        const unsigned long long c1 = g_prep_rs_core1.exchange(0), c0 = g_prep_rs_core0.exchange(0), up = g_prep_rs_raised.exchange(0),
                                 no = g_prep_rs_refused.exchange(0), mg = g_prep_rs_migrated.exchange(0);
        // (", migrated N" at the end: RAISE_SAFE 3's core-0 jobs moved off core 0 by the yield; 0 in modes 1 / 2)
        std::printf("[b3live] TICK-60 round 3 PREP_RAISE_SAFE %d: prep jobs run on core 1 unraised %llu, raised on core 0 / 3 (core 1 "
                    "out of the mask) %llu, skipped on core 0 (mode 2, unraised) %llu, mask unread / refused (unraised) %llu, migrated %llu\n",
                    prep_raise_safe, c1, up, c0, no, mg);
    }
    if (static_chunk > 0) {   // B3NATIVE_STATIC_CHUNK: the chunks by side
        const auto& c = sc_stats_;
        const std::uint64_t helped_jobs = c.jobs - c.stolen_jobs;
        std::printf("[b3live] DT-RG E2 static chunks (B3NATIVE_STATIC_CHUNK 1, N %d): %llu chunked jobs, %llu chunks: %llu by the worker, %llu by "
                    "the render thread at its wait (%llu joins helped, %llu found none left; %.2f ms run here a helped join = join wait saved), "
                    "%llu in %llu stolen jobs; tails on the render thread %llu of %llu; prep checks of chunked jobs %llu, %llu differ\n",
                    static_chunk_n, (unsigned long long)c.jobs, (unsigned long long)c.chunks,
                    (unsigned long long)(c.chunks - c.render_chunks - c.stolen_chunks), (unsigned long long)c.render_chunks,
                    (unsigned long long)c.helped, (unsigned long long)c.none, ms(c.help_ns, c.helped), (unsigned long long)c.stolen_chunks,
                    (unsigned long long)c.stolen_jobs, (unsigned long long)c.render_tails, (unsigned long long)helped_jobs,
                    (unsigned long long)c.checked, (unsigned long long)c.check_bad);
        sc_stats_ = {};
    }
    if (prep_wake)
        std::printf("[b3live] RACE-60 F2 prep wake (B3NATIVE_PREP_WAKE 1): %llu jobs submitted with the worker raised first (static priority %d, "
                    "HUD %d)\n", (unsigned long long)s.wakes, static_prio_at, hud_prio_at);
    std::fflush(stdout);
    s = Tick60Stats{};
}

// view.h prep_pull: R1's and R2 / R3's lines (every TICK-60 window and at the run's end: the H2 items have no TICK-60)
void View::sj_log(bool at_exit) {
    if (!(prep_pull > 0 || static_arm_idle > 0 || static_arm_steal > 0 || sj_stats_.checked)) return;
    {
        auto& d = sj_stats_;
        auto u = [](std::uint64_t v) { return (unsigned long long)v; };
        auto ms = [](std::uint64_t ns, std::uint64_t n) { return n ? double(ns) / double(n) / 1e6 : 0.0; };
        const char* tag = at_exit ? " at exit" : "";
        const std::uint64_t np = d.pulls[0] + d.pulls[1] + d.pulls[2];
        std::printf("[b3live] DT-SJ R1 prep pull (B3NATIVE_PREP_PULL %d)%s: %llu pulled (static %llu, HUD %llu, HUD ahead %llu), %llu refused; "
                    "ended on core 1 %llu (%.1f%%); after the pull %.2f ms wall, %.2f ms CPU (%llu read)\n", prep_pull, tag, u(np), u(d.pulls[0]),
                    u(d.pulls[1]), u(d.pulls[2]), u(d.pull_refused), u(d.pull_end1), np ? 100.0 * double(d.pull_end1) / double(np) : 0.0,
                    ms(d.pull_left_ns, np), ms(d.pull_left_cpu_ns, d.pull_clk_n), u(d.pull_clk_n));
        std::printf("[b3live] DT-SJ R2 / R3 armed static part run here (B3NATIVE_STATIC_ARM_IDLE %d, B3NATIVE_STATIC_ARM_STEAL %d)%s: at the "
                    "in-between hand-off %llu (%.2f ms each), in the HUD-ahead wait %llu (%.2f ms each; skipped: the build on core 1 %llu, "
                    "too short %llu); refused (chunked) %llu; B3_PREP_CHECK of those and the pulled parts %llu, %llu differ\n",
                    static_arm_idle, static_arm_steal, tag, u(d.idle_runs), ms(d.idle_ns, d.idle_runs), u(d.steal_runs), ms(d.steal_ns, d.steal_runs),
                    u(d.steal_skip_core1), u(d.steal_skip_short), u(d.claim_refused), u(d.checked), u(d.check_bad));
        const std::uint64_t ck = d.checked, cb = d.check_bad;   // (the checks: the run's totals, kept)
        d = {};
        d.checked = ck;
        d.check_bad = cb;
    }
    std::fflush(stdout);
}

void View::static_join(const Frame& f, bool game_cull, const float eye[3], unsigned epoch, std::vector<b3gfx::DrawItem>& out, std::size_t out0) {
    const std::uint64_t w0 = b3perf::now_ns();
    const bool t60_tick = static_st_ != nullptr;
    if (t60_tick) {   // the render thread's own work since the submit (an armed part: since its arm)
        t60.own_ns += w0 - static_st_->t_sub;
        t60p.own_ns += w0 - static_st_->t_sub;
        ++t60.tick_joins;
    }
    if (sp_claim_) {   // B3NATIVE_STATIC_EMIT_AUTO, view.h sp_claim_: before the wait / steal
        int e = 0;
        if (sp_emit_ && !sp_claim_->compare_exchange_strong(e, 2)) {
            sp_emit_ = false;
            ++sp_auto_.worker;
            t60p.flags |= kPtEmitWorker;
        } else ++sp_auto_.loop;
        sp_claim_.reset();
        sp_auto_.wait_ns -= w0;   // (+ the wait's end below: the join's wait with the emit's claim settled)
        sp_auto_.armed = true;
    }
    {
        b3perf::Scope wait_scope(b3perf::kPrepWait);
        static_steal_try();   // B3NATIVE_STATIC_STEAL
        static_fut_.get();
    }
    if (t60_tick) t60.wait_ns += b3perf::now_ns() - w0;
    t60p.flags |= kPtJoin;   // the join's wait (a part armed and waited for at the drain: ~0 here)
    t60p.wait_ns += b3perf::now_ns() - w0;
    const bool auto_now = sp_auto_.armed;   // B3NATIVE_STATIC_EMIT_AUTO
    sp_auto_.armed = false;
    if (sp_emit_) {   // B3NATIVE_STATIC_EMIT_HERE: the job's sources emitted here (static_part's own tail)
        sp_emit_ = false;
        const bool ecpu = t60_parts || t60pt_on;   // the emit's CPU here (a syscall each side on the Vita)
        const std::uint64_t c0 = ecpu ? hud_thread_cpu_ns() : 0;
        const std::uint64_t e0 = b3perf::now_ns(), hits0 = list_hits;
        static_emit(epoch, static_out_, 0);
        const std::uint64_t e1 = b3perf::now_ns();
        ++t60.emit_here;
        t60.emit_ns += e1 - e0;
        t60p.flags |= kPtEmitJoin | (list_hits != hits0 ? kPtListHit : 0u);
        t60p.emit_ns += e1 - e0;
        if (ecpu) {
            const std::uint64_t c = hud_thread_cpu_ns() - c0;
            t60.emit_cpu_ns += c;
            ++t60.emit_cpu_n;
            t60p.emit_cpu_ns += c;
        }
        if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpStaEmit, e1 - e0);
        static_job_ns_ += e1 - e0;
        if (StaticSplit::on()) static_split_tail(e1 - e0, hits0);
        if (auto_now) sp_auto_.emit_ns += e1 - e0;
    }
    if (auto_now) {   // B3NATIVE_STATIC_EMIT_AUTO: the join's wait + its emit, and a line every 600 joins
        sp_auto_.wait_ns += b3perf::now_ns();
        const std::uint64_t n = sp_auto_.worker + sp_auto_.loop;
        if (n % 600 == 0) {
            std::printf("[b3live] RACE-60 static emit auto (B3NATIVE_STATIC_EMIT_AUTO 1): %llu tick joins, %llu emitted on the worker (its "
                        "sources done before the join; %.1f%%), %llu at the join (%.2f ms each); the join %.2f ms a tick (wait + emit)\n",
                        (unsigned long long)n, (unsigned long long)sp_auto_.worker, 100.0 * double(sp_auto_.worker) / double(n),
                        (unsigned long long)sp_auto_.loop, sp_auto_.loop ? double(sp_auto_.emit_ns) / double(sp_auto_.loop) / 1e6 : 0.0,
                        double(sp_auto_.wait_ns) / double(n) / 1e6);
            std::fflush(stdout);
        }
    }
    prep_stats.wait_ns += b3perf::now_ns() - w0;
    prep_stats.wait_static_ns += b3perf::now_ns() - w0;
    t60p.join_ns += b3perf::now_ns() - w0;   // the join (wait + emit)
    ++prep_stats.static_jobs;
    prep_stats.static_ns += static_job_ns_;
    // a part claimed by R2 / R3 (run here outside a wait) or pulled by R1 is checked every time (B3_PREP_CHECK on)
    const bool sj_new = sj_claimed_ != 0 || sj_pulled_;
    sj_claimed_ = 0;
    sj_pulled_ = false;
    const std::uint64_t pc_bad0 = prep_stats.check_bad, pc_n0 = prep_stats.checks;
    const bool cut_chk = coh_.mode == 2 || emit_edit == 2;   // DT-CUT S1 / S2 =2: every part's list against the plain rebuild
    if ((prep_check > 0 && (prep_stats.static_jobs % std::uint64_t(prep_check) == 0 || sj_new)) || cut_chk) {   // B3_PREP_CHECK: built again here, the plain way
        const bool lc = list_cache;
        list_cache = false;
        prep_check_items_.clear();
        coh_plain_ = true;   // the plain tests (the coherent cull checked by this compare)
        static_part(f, game_cull, eye, epoch, prep_check_items_, 0);
        coh_plain_ = false;
        list_cache = lc;
        std::uint64_t unused = 0;
        if (lc && world_merge && !static_reuse) merge_items(prep_check_items_, 0, unused);   // (the cache's list is merged)
        bool same = prep_check_items_.size() == static_out_.size();
        if (!same) std::fprintf(stderr, "[b3live] tick prep check: static list %zu items on the worker, %zu here\n", static_out_.size(), prep_check_items_.size());
        for (std::size_t k = 0; same && k < static_out_.size(); ++k)
            if (!items_same(static_out_[k], prep_check_items_[k])) {
                same = false;
                std::fprintf(stderr, "[b3live] tick prep check: static item %zu of %zu differs (tick %zu)\n", k, static_out_.size(), f.tick);
            }
        ++prep_stats.checks;
        prep_stats.check_bad += !same;
        if (cut_chk) {   // its own count (the "tick prep" line is not in the session summary)
            ++cut_prep_checked_;
            cut_prep_bad_ += !same;
            if (!same || cut_prep_checked_ % 600 == 0) cut_log(false, 2);
        }
        if (static_chunk > 0 && sc_last_chunked_) {   // the chunked job's list against the plain rebuild
            ++sc_stats_.checked;
            sc_stats_.check_bad += !same;
            if (!same) std::fprintf(stderr, "[b3live] tick prep check: the differing static list was built in chunks (DT-RG E2, B3NATIVE_STATIC_CHUNK 1)\n");
        }
    }
    if (sj_new && prep_stats.checks != pc_n0) {   // the claimed / pulled parts' checks (their own count)
        ++sj_stats_.checked;
        sj_stats_.check_bad += prep_stats.check_bad - pc_bad0;
    }
    if (split_now_) {   // view.h list_split: no move; the head is the worker's vector or, kept, the cache
        if (join_check > 0 && ++join_n_ % std::uint64_t(join_check) == 0) {   // the old way, on copies (compared after the merge pass)
            join_ref_.assign(static_out_.begin(), static_out_.end());
            join_ref_.insert(join_ref_.end(), out.begin(), out.end());
            const std::size_t n = static_out_.size();
            split_ref_merge0_ = static_reuse ? n : list_cache && world_merge && n > 0 ? n - 1 : 0;
            split_check_ = true;
        }
        if (static_reuse) {   // kept by a swap (static_keep's fields; nothing in the list to hand back) DT-CUT S2
            // (view.h emit_edit): the buffer kept is the last emit's (swaps keep buffers): its generation stamped
            const bool ee_same = emit_edit != 0 && ee_.gen != 0 && static_out_.data() == ee_.ptr && static_out_.size() == ee_.n;
            if (!head_lend || !lend_keep()) {
                static_cache.items.swap(static_out_);
                static_out_.clear();
                static_cache.lend = -1;
            }
            static_cache.in_list = false;
            static_cache.valid = true;
            static_cache.tick = f.tick;
            static_cache.game_cull = game_cull;
            static_cache.whole = whole_track;
            static_cache.free_view = free_view;
            static_cache.epoch = epoch;
            ++static_built;
            head_ = static_cache.lend >= 0 ? head_pool_[static_cache.lend].get() : &static_cache.items;
            ee_.kept_gen.store(ee_same ? ee_.gen : 0, std::memory_order_relaxed);
        } else
            head_ = &static_out_;
        ++split_joins;
        if (split_joins % 1800 == 1) {
            std::printf("[b3live] WP-LIST split join (B3_JOIN_SPLIT, list_split %d, test %d): %llu tick lists joined without a move, %llu in-between "
                        "lists read the kept part in place\n", int(list_split), int(join_split_test), (unsigned long long)split_joins,
                        (unsigned long long)split_reads);
            std::fflush(stdout);
        }
        prep_log();
        return;
    }
    if (static_reuse) static_keep(f, game_cull, epoch, static_out_.begin(), static_out_.end());
    if (join_swap && out0 == 0) {   // the frame's own items appended to the static part, the vectors swapped
        const bool check = join_check > 0 && ++join_n_ % std::uint64_t(join_check) == 0;
        if (check) {   // the old way, on copies
            join_ref_.assign(out.begin(), out.end());
            join_ref_.insert(join_ref_.begin(), static_out_.begin(), static_out_.end());
        }
        static_out_.reserve(static_out_.size() + out.size());
        static_out_.insert(static_out_.end(), std::make_move_iterator(out.begin()), std::make_move_iterator(out.end()));
        out.swap(static_out_);
        static_out_.clear();
        if (check) {
            bool same = join_ref_.size() == out.size();
            for (std::size_t k = 0; same && k < out.size(); ++k) same = items_same(join_ref_[k], out[k]);
            ++join_checked_;
            join_bad_ += !same;
            join_ref_.clear();
            if (!same || join_checked_ % 600 == 1) {
                std::printf("[b3live] WP-J join check (B3_JOIN_CHECK %d): %llu lists compared, %llu differ\n", join_check,
                            (unsigned long long)join_checked_, (unsigned long long)join_bad_);
                std::fflush(stdout);
            }
        }
    } else {
        out.insert(out.begin() + std::ptrdiff_t(out0), std::make_move_iterator(static_out_.begin()), std::make_move_iterator(static_out_.end()));
    }
    prep_log();
}

void View::hud_prep_arm(const std::shared_ptr<const HudFrame>& hud, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                        float aspect, int out_h, int out_w, bool frontend) {
    if (hud_late_pending_ && hud_late_dev_ != nullptr) hud_late_flush(*hud_late_dev_, true);   // never across a swap (not expected)
    const bool lf = b3live::longframe_split_on();   // the arm's two waits in the LONG-1 split
    if (hud_fut_.valid()) {   // a job never joined (no hud_list since)
        const std::uint64_t a0 = lf ? b3perf::now_ns() : 0;
        hud_steal_try(hud_st_, hud_fut_);
        hud_fut_.get();
        if (hud_defer_fail_) {
            ++prep_stats.hud_fell_back; ++prep_stats.hud_why[hud_defer_fail_ & 7]; hud_defer_fail_ = 0; hud_tex_jobs_.clear();
            if (lf) b3live::loop_phase_add(b3live::kLpHudFellN, 1);
        }
        if (lf) b3live::loop_phase_add(b3live::kLpArmFutWait, b3perf::now_ns() - a0);
    }
    hud_req_ = HudPrepReq{};
    hud_adopted_ = false;
    hud_keys_kept_ = false;
    {
        const std::uint64_t a0 = lf ? b3perf::now_ns() : 0;
        hud_spec_wait(true);   // the prefetch's job, if one is still running
        if (lf) b3live::loop_phase_add(b3live::kLpArmSpecWait, b3perf::now_ns() - a0);
    }
    if (!hud_prep || !show_hud || hud == nullptr || hud->width <= 0 || hud->height <= 0 || !(aspect > 0)) return;
    if (frontend) ++fe_stats.armed;
    if (hud_spec_.ok && hud_stale(hud, aspect, out_h, out_w, frontend)) {   // the build made ahead, if it is this one
        const HudSpec& s = hud_spec_;
        int drop = -1;
        if (s.hud != hud) drop = 0;
        else if (s.frontend != frontend || s.movie_epoch != movie_epoch_ || s.aspect != aspect || s.out_h != out_h || s.out_w != out_w || s.wide != hud_wide || s.sharp != hud_sharp || s.fe_layout != fe_layout ||
                 s.movie_fill != movie_fill || s.prompt != prompt_device || !(s.keys == prompt_keys) || s.filter != hud_colour_filter ||
                 s.flashes != reduce_flashes || s.fonts != hud_fonts || s.size != hud_size || s.series != series_glyphs)
            drop = 1;
        else if (s.textures.size() != textures.size())
            drop = 2;
        else
            for (auto a = s.textures.begin(), b = textures.begin(); a != s.textures.end(); ++a, ++b)
                if (a->first != b->first || a->second != b->second) { drop = 2; break; }
        hud_keys_kept_ = false;
        if (drop == 2 && hud_ahead_keys) {   // dropped only if a key the frame reads maps to another entry
            ++hks_.changed;
            std::uint64_t last = 0;
            const auto differs = [&](std::uint64_t key) {
                if (key == 0 || key == last) return false;
                last = key;
                const auto a = s.textures.find(key), b = textures.find(key);
                if ((a == s.textures.end()) != (b == textures.end())) return true;
                return a != s.textures.end() && a->second != b->second;
            };
            bool used_changed = false;
            for (const HudDraw& d : hud->draws)
                if (differs(d.texture)) { used_changed = true; break; }
            for (std::size_t g = 0; !used_changed && g < hud->globes.size(); ++g)
                for (const std::uint64_t k : hud->globes[g].tex_key)
                    if (differs(k)) { used_changed = true; break; }
            if (used_changed) {
                ++hks_.dropped;
            } else {
                ++hks_.kept;
                hud_keys_kept_ = true;
                drop = -1;
            }
        }
        if (drop >= 0) {
            ++prep_stats.ahead_drop[drop];
        } else {   // adopted: hud_rebuild's outputs and its end's bookkeeping, as if it had run here
            std::swap(hud_items, hud_spec_.items);
            std::swap(hud_item_marker, hud_spec_.marker);
            std::swap(hud_item_draw, hud_spec_.draw);
            std::swap(hud_draw_pieces, hud_spec_.pieces);
            std::swap(hud_pieces_frame, hud_spec_.pieces_frame);
            std::swap(hud_vs, hud_spec_.vs);
            std::swap(hud_is, hud_spec_.is);
            std::swap(hud_item_model, hud_spec_.model);
            std::swap(hud_item_count, hud_spec_.count);
            std::swap(hud_tex_jobs_, hud_spec_.tex_jobs);   // run by hud_prep_join (hud_tex_apply)
            if (frontend) ++fe_stats.adopted;
            hud_upload_pending_ = true;   // hud_prep_join (hud_list) uploads and gives the items the buffers' ids
            if (hud_spec_.uploaded) {   // uploaded ahead into the spare pair: the pairs swapped, no upload
                if (prep_check > 0) {   // B3_PREP_CHECK: the adopted vectors are the bytes uploaded
                    const bool same = hud_bytes_hash(hud_vs, hud_is) == hud_spec_.up_hash;
                    ++prep_stats.up_checked;
                    if (!same) {
                        ++prep_stats.up_bad;
                        std::fprintf(stderr, "[b3live] WP-C HUD upload ahead check: the adopted build differs from the bytes uploaded\n");
                    }
                    if (!same || prep_stats.up_checked % 300 == 1)
                        std::printf("[b3live] WP-C HUD upload ahead check (B3_PREP_CHECK): %llu adopted builds compared, %llu differ\n",
                                    (unsigned long long)prep_stats.up_checked, (unsigned long long)prep_stats.up_bad);
                }
                std::swap(hud_vb, hud_vb_alt_);
                std::swap(hud_ib, hud_ib_alt_);
                hud_upload_swapped_ = true;
                ++prep_stats.up_swapped;
            }
            hud_built = hud;
            hud_aspect = aspect;
            hud_built_wide = hud_wide;
            hud_built_sharp = hud_sharp;
            hud_built_h = out_h;
            hud_built_w = out_w;
            hud_built_frontend = frontend;   // the build's own: s.frontend == frontend
            hud_built_fe_layout = fe_layout;
            hud_built_movie_fill = movie_fill;
            hud_built_prompt = prompt_device;
            hud_built_prompt_keys = prompt_keys;
            hud_built_fonts = hud_fonts;
            hud_built_filter = hud_colour_filter;
            hud_built_flashes = reduce_flashes;
            hud_built_size = hud_size;
            hud_built_series = series_glyphs;
            hud_adopted_ = true;
            ++prep_stats.ahead_adopted;
            prep_stats.hud_vertices += hud_vs.size();
            ++prep_stats.hud_builds_sized;
            hud_req_.hud = hud;   // (B3_PREP_CHECK's arguments in hud_prep_join)
            hud_req_.textures = &textures;
            hud_req_.aspect = aspect;
            hud_req_.out_h = out_h;
            hud_req_.out_w = out_w;
            hud_req_.frontend = frontend;
        }
    }
    hud_spec_.ok = false;
    hud_spec_.uploaded = false;
    hud_spec_.hud.reset();
    hud_spec_.textures.clear();
    hud_spec_.tex_jobs.clear();   // a build dropped: its uploads never made
    if (!hud_stale(hud, aspect, out_h, out_w, frontend)) return;   // nothing to build (the tick's HUD is built)
    if (frontend) return;   // the front end's frame has no draw_list to build alongside: hud_list builds it
    hud_req_.armed = true;
    hud_req_.hud = hud;
    hud_req_.textures = &textures;
    hud_req_.aspect = aspect;
    hud_req_.out_h = out_h;
    hud_req_.out_w = out_w;
}

void View::hud_prep_submit() {
    if (!hud_req_.armed) return;
    hud_req_.armed = false;
    PrepWorker* pw = hud_worker();   // HEAVY-VIEW H1 (prep_worker() when off)
    if (pw == nullptr) { hud_req_ = HudPrepReq{}; return; }
    std::function<void()> job = [this, r = hud_req_] {
        const std::uint64_t t0 = b3perf::now_ns();
        hud_rebuild(nullptr, r.hud, *r.textures, r.aspect, r.out_h, r.out_w, false);
        hud_job_ns_ = b3perf::now_ns() - t0;
        b3perf::sample(b3perf::kPrepHud, hud_job_ns_);
    };
    if (hud_steal || hud_prio_at) hud_fut_ = steal_submit(pw, std::move(job), hud_prio_at, hud_st_);
    else hud_fut_ = pw->submit(std::move(job));
}

void View::sixty_log() const {
    const SixtyStats& s = sixty_stats;
    auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    std::printf("[b3live] sixty patch (S84 C, B3NATIVE_SIXTY_PATCH %d, FXKEEP %d; WP-LIST B3NATIVE_SIXTY_CARTAB %d: mode %s): %llu tick frames kept, %llu in-between frames patched; cars %llu patched, "
                "%llu built (not in the tick's list %llu, another LOD / model %llu, another panel order %llu, other shading inputs %llu); popcorn / "
                "particles kept %llu times\n",
                int(sixty_patch), int(sixty_fxkeep), int(sixty_cartab), sixty_patch ? "copies" : sixty_cartab ? "cartab" : "off", u(s.tick_frames), u(s.patch_frames), u(s.cars_patched), u(s.cars_built), u(s.why_built[0]),
                u(s.why_built[1]), u(s.why_built[2]), u(s.why_built[4]), u(s.fx_kept));
    if (s.keep_used || s.keep_built)
        std::printf("[b3live] WP-X tick frames' cars (B3NATIVE_CARTAB_KEEP %d; %.1f cars a tick frame): %llu from the last tick's table, %llu "
                    "built (no table %llu, another model / LOD / paint %llu, other inputs %llu, another walk %llu)\n",
                    int(cartab_keep), s.tick_frames ? double(s.keep_used + s.keep_built) / double(s.tick_frames) : 0.0, u(s.keep_used), u(s.keep_built), u(s.keep_why[0]), u(s.keep_why[1]), u(s.keep_why[2]), u(s.keep_why[3]));
    if (cartab_checked)   // B3_CARTAB_CHECK's totals
        std::printf("[b3live] WP-LIST cartab check totals (B3_CARTAB_CHECK %d): %llu cars compared, %llu differ (WP-X kept tables %llu, %llu differ)\n",
                    cartab_check, u(cartab_checked), u(cartab_bad), u(cartab_keep_checked), u(cartab_keep_bad));
    if (split_joins || split_reads)
        std::printf("[b3live] WP-LIST split join totals (B3_JOIN_SPLIT %d, test %d): %llu tick lists joined without a move, %llu in-between lists "
                    "read the kept part in place; B3_JOIN_CHECK %d: %llu lists compared, %llu differ\n", int(join_split), int(join_split_test),
                    u(split_joins), u(split_reads), join_check, u(join_checked_), u(join_bad_));
    std::fflush(stdout);
}

// view.h hud_ahead: the next tick's HUD built on the worker ahead of its frame
void View::hud_spec_wait(bool count) {
    if (!hud_spec_.pending) return;
    const std::uint64_t w0 = b3perf::now_ns();
    if (count) {
        b3perf::Scope wait_scope(b3perf::kPrepWait);
        hud_steal_try(spec_st_, spec_fut_);
        spec_fut_.get();
    } else {
        hud_steal_try(spec_st_, spec_fut_);
        spec_fut_.get();
    }
    if (count) {
        prep_stats.wait_ns += b3perf::now_ns() - w0;
        prep_stats.wait_ahead_ns += b3perf::now_ns() - w0;
    }
    hud_spec_.pending = false;
    prep_stats.ahead_ns += hud_spec_.ns;
    if (!hud_spec_.ok) {   // a device call was needed (the prompts' atlas, a globe, a movie, a texture not made)
        ++prep_stats.ahead_drop[3];
        hud_spec_.hud.reset();
        hud_spec_.textures.clear();
        hud_spec_.tex_jobs.clear();
    }
}

bool View::hud_texture_warm(b3gfx::Device& dev, std::uint64_t key, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures) {
    if (hud_textures.find(key) != hud_textures.end()) return false;
    // (hud_rebuild's plain path: the same texture made)
    const auto t = textures.find(key);
    b3gfx::TextureId id = b3gfx::kNone;
    if (t != textures.end() && t->second->ok) {
        id = hud_tex_make(dev, key, *t->second);   // (create_texture with hud_tex_prep off)
        if (const char* dir = std::getenv("B3HUD_TEXDIR"))   // the decoded rasters as PNG
            b3asset::write_png_rgba(std::string(dir) + "/" + t->second->name + "_" + std::to_string(t->second->palette) + ".png", t->second->img_w,
                                    t->second->img_h, t->second->rgba.data());
    }
    hud_textures.emplace(key, id);
    return true;
}

// FIRST-USE F1 (view.h hud_warm_keys)
int View::hud_warm_keys(b3gfx::Device& dev, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                        const std::unordered_set<std::uint64_t>& want, int max) {
    if (hud_spec_.pending || hud_fut_.valid()) return -1;   // a build on the worker reads hud_textures (as hud_prefetch)
    const b3live::SyncTag tag("HUD warm load");   // its synced creates by name in the RES-P line
    int made = 0;
    for (const auto& [key, t] : textures) {
        if (made >= max) break;
        if (!t || !t->ok || !want.count(key) || hud_textures.find(key) != hud_textures.end()) continue;
        if (hud_texture_warm(dev, key, textures)) ++made;
    }
    return made;
}

// view.h hud_make_stats: hud_tex_make timed (log only)
b3gfx::TextureId View::hud_tex_make(b3gfx::Device& dev, std::uint64_t key, const HudTexture& t) {
    const std::uint64_t s0 = b3live::g_loop_phases.v[b3live::kLpSync].load(std::memory_order_relaxed);
    const std::uint64_t t0 = b3perf::now_ns();
    const b3gfx::TextureId id = hud_tex_make_raw(dev, key, t);
    hud_make_stats.ns += b3perf::now_ns() - t0;
    hud_make_stats.sync_ns += b3live::g_loop_phases.v[b3live::kLpSync].load(std::memory_order_relaxed) - s0;
    hud_make_stats.bytes += std::uint64_t(std::max(0, t.img_w)) * std::uint64_t(std::max(0, t.img_h)) * 4;
    ++hud_make_stats.n;
    return id;
}

// view.h hud_tex_prep: a HUD texture made from its decoded level, its CPU half taken from the worker
b3gfx::TextureId View::hud_tex_make_raw(b3gfx::Device& dev, std::uint64_t key, const HudTexture& t) {
    if (htp_on()) {   // (also a race pass with B3NATIVE_HUD_TEX_RACE 1)
        const auto it = htp_.map.find(key);
        if (it == htp_.map.end()) {
            ++htp_stats_.unprepared;
        } else {
            const std::shared_ptr<HudTexPrep> p = it->second;
            htp_.bytes -= std::min(htp_.bytes, p->bytes);
            htp_.map.erase(it);
            int e = 0;
            if (p->state.compare_exchange_strong(e, 3)) {   // not started: made here (the worker's copy skips it)
                ++htp_stats_.stolen;
            } else {
                if (e == 1) {   // the worker's now: what is left of it is less than all of it here
                    const std::uint64_t w0 = b3perf::now_ns();
                    if (p->fut.valid()) p->fut.wait();
                    ++htp_stats_.waited;
                    htp_stats_.wait_ns += b3perf::now_ns() - w0;
                }
                if (p->state.load(std::memory_order_acquire) != 2) ++htp_stats_.none;
                else if (p->src.get() != &t) ++htp_stats_.stale;   // the map's entry replaced since: made from the new one
                else if (!p->out) ++htp_stats_.none;
                else {
                    const std::uint64_t c0 = b3perf::now_ns();
                    const b3gfx::TextureId id = htp_race_ ? dev.create_prepared_queued(p->out) : dev.create_prepared(p->out);   // (queued)
                    htp_stats_.take_ns += b3perf::now_ns() - c0;
                    htp_stats_.prep_ns += p->ns;
                    ++htp_stats_.taken;
                    if (htp_race_) ++htp_stats_.race_queued;
                    return id;
                }
            }
        }
    }
    // in a race pass the whole texture's CPU half here (create_texture's own share of it) and its device half queued,
    // not synced: create_prepared(prepare_texture(l)) == create_texture(l)
    if (htp_race_ && t.ok && t.img_w > 0 && t.img_h > 0 && t.rgba.size() >= std::size_t(t.img_w) * std::size_t(t.img_h) * 4) {
        b3gfx::Device::PreparedTex pt = dev.prepare_texture({b3gfx::TextureLevel{t.img_w, t.img_h, t.rgba.data()}});
        if (pt) {
            ++htp_stats_.race_queued;
            ++htp_stats_.race_here;
            return dev.create_prepared_queued(pt);
        }
    }
    return dev.create_texture({b3gfx::TextureLevel{t.img_w, t.img_h, t.rgba.data()}});
}

// every decoded key hud_textures has not made handed to the worker's prepare_texture (the map only grows between
// clears: walked again when its size changes).
void View::hud_tex_prep_scan(b3gfx::Device& dev, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures) {
    if (!htp_on()) return;   // (also a race pass with B3NATIVE_HUD_TEX_RACE 1)
    if (htp_seen_map_ == &textures && htp_seen_size_ == textures.size()) return;
    PrepWorker* pw = hud_worker();   // HEAVY-VIEW H1 (prep_worker() when off)
    if (pw == nullptr) return;
    htp_seen_map_ = &textures;
    htp_seen_size_ = textures.size();
    ++htp_stats_.scans;
    b3gfx::Device* const d = &dev;
    for (const auto& [key, t] : textures) {
        if (!t || !t->ok || t->img_w <= 0 || t->img_h <= 0 || t->rgba.size() < std::size_t(t->img_w) * std::size_t(t->img_h) * 4) continue;
        if (hud_textures.find(key) != hud_textures.end() || htp_.map.find(key) != htp_.map.end()) continue;
        const std::size_t bytes = std::size_t(t->img_w) * std::size_t(t->img_h) * 4;
        if (htp_.bytes + bytes > hud_tex_prep_budget) { ++htp_stats_.over_budget; continue; }
        auto p = std::make_shared<HudTexPrep>();
        p->src = t;
        p->bytes = bytes;
        htp_.bytes += bytes;
        htp_.map.emplace(key, p);
        ++htp_stats_.queued;
        p->fut = pw->submit([p, d] {
            int e = 0;
            if (!p->state.compare_exchange_strong(e, 1)) return;   // taken back (made on the render thread, or dropped)
            const std::uint64_t t0 = b3perf::now_ns();
            p->out = d->prepare_texture({b3gfx::TextureLevel{p->src->img_w, p->src->img_h, p->src->rgba.data()}});
            p->ns = b3perf::now_ns() - t0;
            p->state.store(2, std::memory_order_release);
        });
    }
}

// hud_prefetch's warm-up with hud_tex_prep: the next frame's new HUD textures (as hud_texture_warm makes them without
// the switch) and its globes' five
bool View::hud_tex_prep_warm(b3gfx::Device& dev, const HudFrame& next, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures) {
    int made = 0;
    const auto want = [&](std::uint64_t key) -> bool {
        if (key == 0 || hud_textures.find(key) != hud_textures.end()) return true;
        const auto p = htp_.map.find(key);
        if (p != htp_.map.end()) {
            const int st = p->second->state.load(std::memory_order_acquire);
            if (st == 0 || st == 1) { ++htp_stats_.deferred; return false; }   // still on the worker: not waited for here
        }
        if (hud_tex_prep_max > 0 && made >= hud_tex_prep_max) { ++htp_stats_.capped; return false; }
        if (hud_texture_warm(dev, key, textures)) {
            ++made;
            ++prep_stats.ahead_warmed;
        }
        return true;
    };
    for (const HudDraw& d : next.draws)
        if (d.texture != 0 && d.video < 0 && !d.tri.empty() && !want(d.texture)) return false;
    if (show_globe)
        for (const HudGlobe& g : next.globes)
            for (const std::uint64_t k : g.tex_key)
                if (!want(k)) return false;
    return true;
}

// view.h hud_tex_spread, hud_tex_lead: the race's new HUD texture keys, from the tick they enter the map to the first
// HudFrame that draws them; with the spread, made k a pass in the order they came in.
void View::hud_tex_spread_pass(b3gfx::Device& dev, const HudFrame* next, const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures) {
    HudTexSpread& h = hts_;
    ++h.passes;
    const std::size_t now = ahead_last_tick_, next_tick = ahead_last_tick_ + std::max<std::size_t>(ahead_step_, 1);
    const auto lead = [&](std::uint64_t key, const HudTexSpread::Key& k) {
        if (!hud_tex_lead) return;
        h.leads.push_back(static_cast<long long>(k.use) - static_cast<long long>(k.in));
        const auto t = textures.find(key);
        if (t != textures.end() && t->second) h.lead_bytes += std::uint64_t(std::max(0, t->second->img_w)) * std::uint64_t(std::max(0, t->second->img_h)) * 4;
    };
    if (h.map != &textures || textures.size() < h.size) {   // the first pass / another map: what is in it now is the base
        if (h.map != nullptr) ++h.resets;
        h.keys.clear();
        h.queue.clear();
        h.head = 0;
        h.last_next = nullptr;
        for (const auto& [key, t] : textures) h.keys[key].in = kHtsBase;
        h.map = &textures;
        h.size = textures.size();
    } else if (textures.size() != h.size) {   // the map grew: its new keys came in at this tick
        ++h.walks;
        h.size = textures.size();
        for (const auto& [key, t] : textures) {
            HudTexSpread::Key& k = h.keys[key];
            if (k.in != kHtsNone) continue;
            k.in = now;
            ++h.race_keys;
            if (k.use != kHtsNone) lead(key, k);   // drawn before (a draw of a key not in the map yet)
            else if (hud_tex_spread > 0) h.queue.push_back(key);
        }
    }
    if (next != nullptr && next != h.last_next) {   // the keys the next HudFrame draws
        h.last_next = next;
        const auto use = [&](std::uint64_t key) {
            if (key == 0) return;
            HudTexSpread::Key& k = h.keys[key];
            if (k.use != kHtsNone) return;
            k.use = next_tick;
            if (k.in == kHtsBase || k.in == kHtsNone) return;   // the base / not in the map yet (counted when it comes in)
            lead(key, k);
            if (k.made_from != nullptr) {
                const auto t = textures.find(key);
                if (t == textures.end() || t->second.get() != k.made_from) ++h.replaced;
            }
        };
        for (const HudDraw& d : next->draws)
            if (d.texture != 0 && d.video < 0 && !d.tri.empty()) use(d.texture);
        if (show_globe)
            for (const HudGlobe& g : next->globes)
                for (const std::uint64_t key : g.tex_key) use(key);
    }
    for (int made = 0; hud_tex_spread > 0 && made < hud_tex_spread && h.head < h.queue.size();) {
        const std::uint64_t key = h.queue[h.head];
        if (hud_textures.find(key) != hud_textures.end()) { ++h.already; ++h.head; continue; }   // made by a build / the warm-up
        const auto t = textures.find(key);
        if (t == textures.end() || !t->second || !t->second->ok) { ++h.gone; ++h.head; continue; }   // left to the build (as today)
        if (htp_on()) {   // still on WP-5's worker: the queue held (oldest first) to a later pass
            const auto p = htp_.map.find(key);
            if (p != htp_.map.end()) {
                const int st = p->second->state.load(std::memory_order_acquire);
                if (st == 0 || st == 1) { ++h.held; break; }
            }
        }
        if (hud_texture_warm(dev, key, textures)) {
            ++made;
            ++h.made;
            h.keys[key].made_from = t->second.get();
        }
        ++h.head;
    }
    if (h.head > 256 && h.head == h.queue.size()) { h.queue.clear(); h.head = 0; }
    if (h.passes % 1800 == 0) hud_tex_spread_log();
}

void View::hud_tex_spread_log() const {
    const HudTexSpread& h = hts_;
    auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    std::vector<long long> l = h.leads;
    std::sort(l.begin(), l.end());
    const auto pc = [&](double q) { return l.empty() ? 0LL : l[std::min(l.size() - 1, std::size_t(q * double(l.size())))]; };
    std::size_t le0 = 0, le1 = 0;
    for (const long long v : l) { le0 += v <= 0; le1 += v <= 1; }
    std::printf("[b3live] RACE-2VB HUD texture spread (B3NATIVE_HUD_TEX_SPREAD %d, LEAD %d): %llu race passes, %llu keys came in during the race "
                "(%llu map walks, %llu map resets); spread: %llu made ahead, %llu made first by the build / warm-up, %llu left to the build (no "
                "decoded entry), %llu passes held for WP-5's worker, %llu waiting, %llu replaced since made; M4 lead (ticks from entering the "
                "map to the first HudFrame that draws it): %zu keys, min %lld, p10 %lld, p50 %lld, max %lld, <= 0 ticks %zu, <= 1 tick %zu, %.1f KB\n",
                hud_tex_spread, int(hud_tex_lead), u(h.passes), u(h.race_keys), u(h.walks), u(h.resets), u(h.made), u(h.already), u(h.gone), u(h.held),
                u(h.queue.size() - h.head), u(h.replaced), l.size(), l.empty() ? 0LL : l.front(), pc(0.10), pc(0.50), l.empty() ? 0LL : l.back(), le0, le1,
                double(h.lead_bytes) / 1024.0);
    std::fflush(stdout);
}

void View::hud_ahead_keys_log() const {
    auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    std::printf("[b3live] RACE-2VB HUD ahead keys (B3NATIVE_HUD_AHEAD_KEYS %d): %llu arms found the texture map changed: %llu builds kept (no key "
                "the frame draws changed), %llu dropped (a key it draws changed); B3_PREP_CHECK %d: %llu kept builds compared, %llu differ\n",
                int(hud_ahead_keys), u(hks_.changed), u(hks_.kept), u(hks_.dropped), prep_check, u(hks_.checked), u(hks_.bad));
    std::fflush(stdout);
}

std::size_t View::hud_ahead_target(std::size_t tick) {
    if (tick > ahead_last_tick_ && ahead_last_tick_ != 0) ahead_step_ = std::min<std::size_t>(tick - ahead_last_tick_, 4);
    if (tick != ahead_last_tick_) ahead_last_tick_ = tick;
    return tick + std::max<std::size_t>(ahead_step_, 1);
}

void View::hud_prefetch(b3gfx::Device& dev, const std::shared_ptr<const HudFrame>& next,
                        const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, float aspect, int out_h, int out_w,
                        bool frontend) {
    if (!hud_prep || !hud_ahead || !show_hud || hud_colour_filter != 0 || reduce_flashes) return;
    // a race pass with no HUD build on the worker (hud_textures is written below as by the warm-up)
    if ((hud_tex_spread > 0 || hud_tex_lead) && !frontend && !hud_spec_.pending && !hud_fut_.valid()) hud_tex_spread_pass(dev, next.get(), textures);
    if (next == nullptr || next->width <= 0 || next->height <= 0 || !(aspect > 0)) return;
    if (hud_spec_.pending || hud_fut_.valid() || next == hud_built || (hud_spec_.ok && hud_spec_.hud == next)) return;
    PrepWorker* pw = hud_worker();   // HEAVY-VIEW H1 (prep_worker() when off)
    if (pw == nullptr) return;
    if (htp_on()) {   // the same textures (and the globes'), their CPU halves from the worker (race too)
        if (!hud_tex_prep_warm(dev, *next, textures)) return;   // one still on the worker / the cap: a later call builds ahead
    } else
        for (const HudDraw& d : next->draws)   // its new textures, made here (the worker makes none)
            if (d.texture != 0 && d.video < 0 && !d.tri.empty() && hud_texture_warm(dev, d.texture, textures)) ++prep_stats.ahead_warmed;
    if (fe_prep) {
        // a movie slot not seen yet: its texture (and its side fill's blurred copy) made here with this picture, as the
        // build would make them (update_texture into a new id; nothing drawn reads a slot before its first build)
        for (const HudVideo& hv : next->videos) {
            if (!hv.picture || !show_movies) continue;
            b3gfx::TextureId& id = movie_tex.emplace(hv.pic, b3gfx::kNone).first->second;
            if (id == b3gfx::kNone) {
                movie_texture(dev, id, *hv.picture);
                movie_up[hv.pic] = hv.picture;
                ++fe_stats.warmed;
            }
            if (movie_fill) {
                auto& slot = fill_movie.emplace(hv.pic, std::make_pair(std::shared_ptr<const HudPicture>(), b3gfx::kNone)).first->second;
                if (slot.second == b3gfx::kNone) {
                    movie_fill_texture(dev, slot.second, *hv.picture);
                    slot.first = hv.picture;
                    ++fe_stats.warmed;
                }
            }
        }
    }
    HudSpec& s = hud_spec_;
    s.ok = false;
    s.uploaded = false;
    s.hud = next;
    s.textures = textures;
    s.aspect = aspect;
    s.out_h = out_h;
    s.out_w = out_w;
    s.wide = hud_wide;
    s.sharp = hud_sharp;
    s.fe_layout = fe_layout;
    s.movie_fill = movie_fill;
    s.prompt = prompt_device;
    s.keys = prompt_keys;
    s.filter = hud_colour_filter;
    s.flashes = reduce_flashes;
    s.fonts = hud_fonts;
    s.size = hud_size;
    s.series = series_glyphs;
    s.frontend = frontend;
    s.movie_epoch = movie_epoch_;   // (after the warm-up above)
    s.tex_jobs.clear();
    s.pending = true;
    ++prep_stats.ahead_jobs;
    std::function<void()> job = [this] {
        const std::uint64_t t0 = b3perf::now_ns();
        hud_rebuild(nullptr, hud_spec_.hud, hud_spec_.textures, hud_spec_.aspect, hud_spec_.out_h, hud_spec_.out_w, hud_spec_.frontend, &hud_spec_);
        hud_spec_.ns = b3perf::now_ns() - t0;
        b3perf::sample(b3perf::kPrepHud, hud_spec_.ns);
    };
    if (hud_steal || hud_prio_at) spec_fut_ = steal_submit(pw, std::move(job), hud_prio_at, spec_st_);
    else spec_fut_ = pw->submit(std::move(job));
}

bool View::hud_ahead_upload(b3gfx::Device& dev, bool wait) {
    if (!hud_upload_ahead || (!hud_spec_.pending && !hud_spec_.ok) || hud_spec_.uploaded) return false;
    if (hud_spec_.pending) {   // never waited for: only a finished build
        if (!wait && spec_fut_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++prep_stats.up_notready;
            return false;
        }
        hud_spec_wait(false);
        if (!hud_spec_.ok) return false;
    }
    if (hud_spec_.vs.empty()) return false;
    const std::uint64_t t0 = b3perf::now_ns();
    dev.update_vertex_buffer(hud_vb_alt_, hud_spec_.vs.data(), hud_spec_.vs.size());
    dev.update_index_buffer(hud_ib_alt_, hud_spec_.is.data(), hud_spec_.is.size());
    hud_spec_.uploaded = true;
    if (prep_check > 0) hud_spec_.up_hash = hud_bytes_hash(hud_spec_.vs, hud_spec_.is);
    ++prep_stats.up_ahead;
    prep_stats.up_ahead_ns += b3perf::now_ns() - t0;
    return true;
}

// view.h fe_upload_late: the deferred copy, after the next build was handed to the worker
void View::hud_upload_late_end(b3gfx::Device& dev) {
    hud_late_ok_ = false;
    if (hud_late_pending_) hud_late_flush(dev, false);
}

void View::hud_late_flush(b3gfx::Device& dev, bool rescue) {
    if (!hud_late_pending_) return;
    const std::uint64_t t0 = b3perf::now_ns();
    HudLateStats& s = hud_late_stats_;
    if (fe_upload_late >= 2) {   // the check: the vectors and the ids as at the defer (nothing wrote them meanwhile)
        bool same = hud_vs.size() == hud_late_nv_ && hud_is.size() == hud_late_ni_ && hud_vb == hud_late_vb_ && hud_ib == hud_late_ib_;
        if (same) same = hud_bytes_hash(hud_vs, hud_is) == hud_late_hash_;
        for (std::size_t k = 0; same && k < hud_items.size(); ++k)
            same = hud_items[k].vertices == hud_vb && hud_items[k].indices == hud_ib;
        ++s.checks;
        s.check_bad += !same;
        if (!same)
            std::fprintf(stderr, "[b3live] MENU-30 U1 FE_UPLOAD_LATE check: the HUD's vectors or ids changed between the defer and the copy "
                                 "(%zu / %zu vertices / indices then, %zu / %zu now)\n", hud_late_nv_, hud_late_ni_, hud_vs.size(), hud_is.size());
        if (!same || s.checks == 1 || s.checks % 1200 == 0) {
            std::printf("[b3live] MENU-30 U1 FE_UPLOAD_LATE check: %llu compared, %llu differ\n", (unsigned long long)s.checks,
                        (unsigned long long)s.check_bad);
            std::fflush(stdout);
        }
    }
    hud_late_pending_ = false;
    hud_upload(dev);
    const std::uint64_t t1 = b3perf::now_ns();
    ++s.flushed;
    s.rescued += rescue;
    s.flush_ns += t1 - t0;
    s.gap_ns += t0 - hud_late_t0_;
    if (s.flushed == 1 || s.flushed % 1200 == 0) {
        std::printf("[b3live] MENU-30 U1 FE_UPLOAD_LATE %d: %llu deferred, %llu copied late (%llu of them at the next arm), %llu made moot by "
                    "another upload, %llu uploaded at once (no buffer yet / no vertices); the copy %.3f ms, %.3f ms after the defer on "
                    "average\n", fe_upload_late, (unsigned long long)s.deferred, (unsigned long long)s.flushed, (unsigned long long)s.rescued,
                    (unsigned long long)s.moot, (unsigned long long)s.eager, double(s.flush_ns) * 1e-6 / double(s.flushed),
                    double(s.gap_ns) * 1e-6 / double(s.flushed));
        std::fflush(stdout);
    }
}

std::uint64_t View::hud_bytes_hash(const std::vector<b3gfx::Vertex>& vs, const std::vector<std::uint32_t>& is) {
    std::uint64_t h = 1469598103934665603ull;
    const auto mix = [&h](const void* p, std::size_t n) {
        const unsigned char* b = static_cast<const unsigned char*>(p);
        for (std::size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    };
    const std::uint64_t nv = vs.size(), ni = is.size();
    mix(&nv, sizeof nv);
    mix(&ni, sizeof ni);
    if (!vs.empty()) mix(vs.data(), vs.size() * sizeof(b3gfx::Vertex));
    if (!is.empty()) mix(is.data(), is.size() * sizeof(std::uint32_t));
    return h;
}

// the texture uploads a build without the device left, run on the render thread in the frame that takes the build (the
// same update_texture calls the render thread's own build makes there, in its order)
void View::hud_tex_apply(b3gfx::Device& dev) {
    const std::uint64_t t0 = b3perf::now_ns();
    for (HudTexJob& j : hud_tex_jobs_) {
        if (!j.pic) continue;
        if (j.kind == 0) {
            movie_texture(dev, movie_tex[j.key], *j.pic);
            movie_up[j.key] = j.pic;
            ++fe_stats.movie_jobs;
        } else {
            auto& slot = fill_movie[j.key];
            if (j.px.empty()) movie_fill_texture(dev, slot.second, *j.pic);   // the movie worker's fill (no blur here)
            else dev.update_texture(slot.second, j.w, j.h, j.px.data());
            slot.first = j.pic;
            ++fe_stats.fill_jobs;
            fe_stats.blur_ns += j.ns;   // (made on the worker)
            ++fe_stats.blur_n;
        }
        ++fe_stats.jobs;
    }
    hud_tex_jobs_.clear();
    ++movie_epoch_;   // (a build made ahead is handed over after this: hud_prefetch follows hud_list)
    fe_stats.apply_ns += b3perf::now_ns() - t0;
    ++fe_stats.apply_n;
}

void View::hud_upload(b3gfx::Device& dev) {
    hud_upload_swapped_ = false;
    if (hud_late_pending_) { hud_late_pending_ = false; ++hud_late_stats_.moot; }   // this upload is the deferred one's bytes or newer
    if (!hud_vs.empty()) {
        dev.update_vertex_buffer(hud_vb, hud_vs.data(), hud_vs.size());
        dev.update_index_buffer(hud_ib, hud_is.data(), hud_is.size());
    }
    for (auto& it : hud_items) { it.vertices = hud_vb; it.indices = hud_ib; }
}

void View::hud_prep_join(b3gfx::Device& dev) {
    const HudPrepReq r = hud_req_;   // the job's arguments (for the check)
    hud_req_ = HudPrepReq{};
    bool built = false;
    if (hud_fut_.valid()) {
        const std::uint64_t w0 = b3perf::now_ns();
        {
            b3perf::Scope wait_scope(b3perf::kPrepWait);
            hud_steal_try(hud_st_, hud_fut_);
            hud_fut_.get();
        }
        prep_stats.wait_ns += b3perf::now_ns() - w0;
        prep_stats.wait_hud_ns += b3perf::now_ns() - w0;
        ++prep_stats.hud_jobs;
        prep_stats.hud_ns += hud_job_ns_;
        if (hud_defer_fail_) {   // a device call was needed: hud_list rebuilds (hud_built was cleared)
            if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpHudFellN, 1);
            ++prep_stats.hud_fell_back;
            ++prep_stats.hud_why[hud_defer_fail_ & 7];
            hud_defer_fail_ = 0;
            hud_tex_jobs_.clear();   // (hud_list's own build makes them)
        } else {
            built = true;
            prep_stats.hud_vertices += hud_vs.size();
            ++prep_stats.hud_builds_sized;
        }
    }
    if (hud_adopted_) {   // the build made ahead (adopted in hud_prep_arm), checked as the worker's
        built = true;
        if (b3live::longframe_split_on()) b3live::loop_phase_add(b3live::kLpHudAdoptN, 1);
    }
    hud_adopted_ = false;
    if (!hud_tex_jobs_.empty()) hud_tex_apply(dev);   // the build's movie / side fill uploads, in this frame
    if (hud_upload_pending_) {
        hud_upload_pending_ = false;
        if (hud_upload_swapped_) {   // uploaded ahead (the pairs swapped at the adoption): the items' ids only
            hud_upload_swapped_ = false;
            for (auto& it : hud_items) { it.vertices = hud_vb; it.indices = hud_ib; }
        } else if (hud_late_ok_ && r.frontend && hud_vb != b3gfx::kNone && hud_ib != b3gfx::kNone && !hud_vs.empty()) {
            // B3NATIVE_FE_UPLOAD_LATE: the ids now (in-place updates keep them), the copy in hud_upload_late_end
            for (auto& it : hud_items) { it.vertices = hud_vb; it.indices = hud_ib; }
            hud_late_pending_ = true;
            hud_late_dev_ = &dev;
            hud_late_t0_ = b3perf::now_ns();
            hud_late_nv_ = hud_vs.size();
            hud_late_ni_ = hud_is.size();
            hud_late_vb_ = hud_vb;
            hud_late_ib_ = hud_ib;
            if (fe_upload_late >= 2) hud_late_hash_ = hud_bytes_hash(hud_vs, hud_is);
            ++hud_late_stats_.deferred;
        } else {
            if (hud_late_ok_ && r.frontend) ++hud_late_stats_.eager;   // a buffer not made yet / no vertices
            hud_upload(dev);
        }
    }
    if (built && prep_check > 0 && (prep_stats.hud_jobs + prep_stats.ahead_adopted) % std::uint64_t(prep_check) == 0 && r.hud) {   // B3_PREP_CHECK
        const std::vector<b3gfx::DrawItem> items = hud_items;
        const std::vector<b3gfx::Vertex> vs = hud_vs;
        const std::vector<std::uint32_t> is = hud_is;
        const std::vector<int> marker = hud_item_marker, draw = hud_item_draw;
        const std::vector<std::array<float, 16>> model = hud_item_model;
        const std::vector<std::uint32_t> count = hud_item_count;
        const std::uint64_t epoch0 = movie_epoch_;
        hud_rebuild(&dev, r.hud, *r.textures, r.aspect, r.out_h, r.out_w, r.frontend);
        // the build here made no texture upload: the movie / side fill textures already held what it draws
        const bool tex_same = movie_epoch_ == epoch0;
        bool same = tex_same && vs.size() == hud_vs.size() && is.size() == hud_is.size() && items.size() == hud_items.size() && marker == hud_item_marker &&
                    draw == hud_item_draw && count == hud_item_count && model.size() == hud_item_model.size();
        if (same && !vs.empty()) same = std::memcmp(vs.data(), hud_vs.data(), vs.size() * sizeof(b3gfx::Vertex)) == 0;
        if (same && !is.empty()) same = std::memcmp(is.data(), hud_is.data(), is.size() * sizeof(std::uint32_t)) == 0;
        if (same && !model.empty()) same = std::memcmp(model.data(), hud_item_model.data(), model.size() * sizeof(model[0])) == 0;
        for (std::size_t k = 0; same && k < items.size(); ++k) same = items_same(items[k], hud_items[k]);
        if (!same)
            std::fprintf(stderr, "[b3live] tick prep check: HUD differs (worker %zu items %zu vertices %zu indices, here %zu / %zu / %zu)\n", items.size(),
                         vs.size(), is.size(), hud_items.size(), hud_vs.size(), hud_is.size());
        ++prep_stats.checks;
        prep_stats.check_bad += !same;
        if (hud_keys_kept_) {   // a build kept although the map changed
            ++hks_.checked;
            hks_.bad += !same;
            if (!same) std::fprintf(stderr, "[b3live] RACE-2VB HUD ahead keys check: a build kept after the texture map changed differs from the build here\n");
            if (!same || hks_.checked % 50 == 1) hud_ahead_keys_log();
        }
        if (r.frontend) {
            ++fe_stats.checks;
            fe_stats.check_bad += !same;
            fe_stats.check_tex_bad += !tex_same;
            for (const HudVideo& hv : r.hud->videos) fe_stats.check_movies += hv.picture && show_movies;
        }
    }
    hud_keys_kept_ = false;   // RACE-2VB fix 2 (checked above, if at all)
    if (built) prep_log();
}

// the front end's 2D builds (every 1200 front-end frames)
void View::fe_log() const {
    const FeStats& s = fe_stats;
    const PrepStats& p = prep_stats;
    auto ms = [](std::uint64_t ns, std::uint64_t k) { return k ? double(ns) / double(k) / 1e6 : 0.0; };
    auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    std::printf("[b3live] FE-2 front-end 2D (B3NATIVE_FE_PREP %d): %llu frames, %llu new 2D frames armed, %llu taken from the worker's build "
                "ahead, %llu built on the render thread (%.2f ms each); texture jobs %llu (movie %llu, side fill %llu) in %llu runs "
                "(%.2f ms a run); side fill blurs on the worker %llu (%.2f ms each); slots made ahead %llu; builds ahead (all) %llu "
                "(%.2f ms each), dropped: another tick %llu, an input %llu, textures %llu, a device call %llu\n",
                int(fe_prep), u(s.frames), u(s.armed), u(s.adopted), u(s.rt_builds), ms(s.rt_ns, s.rt_builds), u(s.jobs), u(s.movie_jobs),
                u(s.fill_jobs), u(s.apply_n), ms(s.apply_ns, s.apply_n), u(s.blur_n), ms(s.blur_ns, s.blur_n), u(s.warmed), u(p.ahead_jobs),
                ms(p.ahead_ns, p.ahead_jobs), u(p.ahead_drop[0]), u(p.ahead_drop[1]), u(p.ahead_drop[2]), u(p.ahead_drop[3]));
    if (prep_check > 0)
        std::printf("[b3live] FE-2 check (B3_PREP_CHECK %d): %llu front-end builds from the worker built again here and compared (%llu movie "
                    "draws): %llu differ (%llu of them by a texture upload the build here made)\n", prep_check, u(s.checks), u(s.check_movies),
                    u(s.check_bad), u(s.check_tex_bad));
    std::fflush(stdout);
}

// view.h emit_edit, coh_ ring, car_lean; coronas.cpp's own line: the cuts' counts and their checks
void View::cut_log(bool force, unsigned mask) {
    if ((mask & 1) && emit_edit != 0 && (ee_.emits || force)) {
        const EmitEdit& e = ee_;
        std::printf("[b3live] DT-CUT emit edit (B3NATIVE_EMIT_EDIT %d)%s: %llu emits: %llu hits copied from the kept head, %llu edits of it "
                    "(TICK_REUSE runs), %llu cold (%llu with the cache's keys but no kept head); check %llu compared, %llu differ\n",
                    emit_edit, force ? " at exit" : "", (unsigned long long)e.emits, (unsigned long long)e.hits, (unsigned long long)e.edits,
                    (unsigned long long)e.cold, (unsigned long long)e.nohead, (unsigned long long)e.checked, (unsigned long long)e.bad);
    }
    if ((mask & 2) && force && coh_.mode != 0)
        std::printf("[b3live] DT-CUT coherent cull (B3NATIVE_STATIC_COHERENT %d, ring %d) at exit: %llu parts, tests %.1f a part, %.1f%% answered "
                    "(older parts %llu, same part %llu, made again %llu); check %llu answers, %llu differ\n", coh_.mode, coh_.ring,
                    (unsigned long long)coh_.parts, coh_.parts ? double(coh_.tests) / double(coh_.parts) : 0.0,
                    coh_.tests ? 100.0 * double(coh_.hits) / double(coh_.tests) : 0.0, (unsigned long long)coh_.ring_hits,
                    (unsigned long long)coh_.ring_dup, (unsigned long long)coh_.ring_built, (unsigned long long)coh_.checked,
                    (unsigned long long)coh_.bad);
    if ((mask & 2) && cut_prep_checked_ && (force || cut_prep_checked_ % 600 == 0))
        std::printf("[b3live] DT-CUT plain rebuild check (=2: B3_PREP_CHECK every part)%s: %llu static lists compared, %llu differ\n",
                    force ? " at exit" : "", (unsigned long long)cut_prep_checked_, (unsigned long long)cut_prep_bad_);
    if ((mask & 4) && car_lean != 0 && (car_lean_passes_ || force))
        std::printf("[b3live] DT-CUT car lean (B3NATIVE_CAR_LEAN %d)%s: %llu passes, %llu cars; check %llu cars compared, %llu differ\n", car_lean,
                    force ? " at exit" : "", (unsigned long long)car_lean_passes_, (unsigned long long)car_lean_cars_,
                    (unsigned long long)car_lean_checked_, (unsigned long long)car_lean_bad_);
    std::fflush(stdout);
}

void View::prep_log(bool force) {
    if (force) cut_log(true);
    if (force) corona_tidy_log(true);   // DT-CUT2 #7 (B3NATIVE_CORONA_TIDY; nothing when off)
    if (force) effects.trail_off_log(true);   // DT-CUT2 #5 (B3NATIVE_TRAIL_OFFSCREEN; nothing when off)
    if (force) sj_log(true);   // the run's totals (the checks of the claimed / pulled parts)
    if (force && fe_stats.frames) fe_log();   // the front end's totals at the end
    const std::uint64_t n = prep_stats.static_jobs + prep_stats.hud_jobs;
    if (force && (arm_stats.pop || arm_stats.stat)) arm_log();   // the armed work's totals at the end
    if (force && pop_early.calls) pop_early_log(true);
    // with no job yet n stays 0 (0 % 1200 == 0) and a count that does not move printed again each call: once per count,
    // never at 0
    static std::uint64_t logged_n = ~std::uint64_t(0);
    if (force ? n == 0 : n == 0 || n == logged_n || (n != 60 && n % 1200 != 0)) return;
    if (!force) logged_n = n;
    const PrepStats& s = prep_stats;
    auto ms = [](std::uint64_t ns, std::uint64_t k) { return k ? double(ns) / double(k) / 1e6 : 0.0; };
    auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    std::printf("[b3live] tick prep (r9B): %llu HUD builds on the worker (%.2f ms each there), %llu left to the render thread (a device call: "
                "atlas %llu, globe %llu, filtered atlas %llu, movie %llu, filtered texture %llu, new texture %llu, side fill %llu); "
                "%llu static lists on the worker (%.2f ms each there); the render thread waited %.3f ms a job; %llu checks, %llu differ\n",
                u(s.hud_jobs), ms(s.hud_ns, s.hud_jobs), u(s.hud_fell_back), u(s.hud_why[1]), u(s.hud_why[2]), u(s.hud_why[3]), u(s.hud_why[4]),
                u(s.hud_why[5]), u(s.hud_why[6]), u(s.hud_why[7]), u(s.static_jobs), ms(s.static_ns, s.static_jobs), ms(s.wait_ns, n), u(s.checks),
                u(s.check_bad));
    // what the waits were for, the builds made ahead and where the HUD was built
    const std::uint64_t ad = s.ahead_drop[0] + s.ahead_drop[1] + s.ahead_drop[2] + s.ahead_drop[3];
    std::printf("[b3live] tick prep waits (S84 A2): static part %.3f ms, HUD %.3f ms, HUD ahead %.3f ms a tick frame (static lists' count); HUD ahead (B3NATIVE_HUD_AHEAD %d): "
                "%llu built (%.2f ms each there), %llu adopted, %llu dropped (another tick %llu, an input changed %llu, the texture map changed %llu, "
                "a device call %llu), %llu textures made before their build; HUD builds %.0f vertices each; %llu HUD builds here (%.2f ms each)\n",
                ms(s.wait_static_ns, s.static_jobs), ms(s.wait_hud_ns, s.static_jobs), ms(s.wait_ahead_ns, s.static_jobs),
                int(hud_ahead), u(s.ahead_jobs), ms(s.ahead_ns, s.ahead_jobs), u(s.ahead_adopted), u(ad), u(s.ahead_drop[0]), u(s.ahead_drop[1]),
                u(s.ahead_drop[2]), u(s.ahead_drop[3]), u(s.ahead_warmed), s.hud_builds_sized ? double(s.hud_vertices) / double(s.hud_builds_sized) : 0.0,
                u(s.rt_hud_builds), ms(s.rt_hud_ns, s.rt_hud_builds));
    if (hud_tex_prep || hud_tex_race) {   // FE-60 WP-5 (its counts with the race's, and the F2 line)
        const HudTexPrepStats& h = htp_stats_;
        if (hud_tex_race)
            std::printf("[b3live] RACE-STAB F2 HUD textures in the race (B3NATIVE_HUD_TEX_RACE 1): %llu made with a queued device half (%llu of "
                        "them prepared here, the rest on the worker); the WP-5 counts below are the race's and the front end's (B3NATIVE_HUD_TEX_PREP %d)\n",
                        u(h.race_queued), u(h.race_here), int(hud_tex_prep));
        std::printf("[b3live] FE-60 WP-5 HUD texture prep (B3NATIVE_HUD_TEX_PREP %d, MAX %d, MB %u): %llu map walks, %llu keys to the worker "
                    "(%llu over the budget); %llu made from the worker's half (%.3f ms each here, %.3f ms each there; %llu waited for, "
                    "%.3f ms each); made whole here: %llu not started, %llu another source, %llu none made, %llu never queued; build ahead "
                    "left for a later call %llu (on the worker) + %llu (the cap); %llu queued / held now (%.2f MB)\n",
                    int(hud_tex_prep), hud_tex_prep_max, unsigned(hud_tex_prep_budget >> 20), u(h.scans), u(h.queued), u(h.over_budget), u(h.taken),
                    ms(h.take_ns, h.taken), ms(h.prep_ns, h.taken), u(h.waited), ms(h.wait_ns, h.waited), u(h.stolen), u(h.stale), u(h.none),
                    u(h.unprepared), u(h.deferred), u(h.capped), u(htp_.map.size()), double(htp_.bytes) / 1048576.0);
    }
    if (hud_ahead_keys) hud_ahead_keys_log();
    if ((hud_tex_spread > 0 || hud_tex_lead) && hts_.passes) hud_tex_spread_log();   // RACE-2VB fix 3 / M4
    if (s.up_ahead || s.up_notready)
        std::printf("[b3live] WP-C HUD upload ahead (B3NATIVE_HUD_UPLOAD_AHEAD %d): %llu builds uploaded at an in-between frame (%.3f ms each), "
                    "%llu adopted by a swap (no upload on their tick frame), %llu calls found the build running; B3_PREP_CHECK %llu compared, %llu differ\n",
                    int(hud_upload_ahead), u(s.up_ahead), ms(s.up_ahead_ns, s.up_ahead), u(s.up_swapped), u(s.up_notready), u(s.up_checked), u(s.up_bad));
    std::fflush(stdout);
}

// fe3: the backdrop's side fill: beside the backdrop (a movie, else a full-width picture), out to the window's edges, a
// blurred copy of its own picture's outer band (kFillDepth units) mirrored about its edge
bool View::side_fill(b3gfx::Device* devp, const HudFrame& hud, const HudDraw& d, const float box[4], const b3gfx::DrawItem& base,
                     const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, float right, float ext,
                     std::vector<b3gfx::Vertex>& vs, std::vector<std::uint32_t>& is, std::vector<b3gfx::DrawItem>& hud_items,
                     std::vector<int>& hud_item_marker, std::vector<HudTexJob>* jobs) {
    b3gfx::TextureId tex = b3gfx::kNone;
    if (!devp) {   // the worker: the textures made already; a movie's blurred copy made here, its upload queued
        if (!fe_prep || jobs == nullptr) return false;
        if (d.video >= 0 && std::size_t(d.video) < hud.videos.size()) {
            const HudVideo& hv = hud.videos[std::size_t(d.video)];
            if (!hv.picture || !show_movies) return true;
            const auto slot = fill_movie.find(hv.pic);
            if (slot == fill_movie.end() || slot->second.second == b3gfx::kNone) return false;
            std::shared_ptr<const HudPicture> held = slot->second.first;   // (as the movie's job: the build's last job, else the slot's)
            for (auto j = jobs->rbegin(); j != jobs->rend(); ++j)
                if (j->kind == 1 && j->key == hv.pic) { held = j->pic; break; }
            if (held != hv.picture) {
                const std::uint64_t b0 = b3perf::now_ns();
                HudTexJob job;
                job.kind = 1;
                job.key = hv.pic;
                job.pic = hv.picture;
                if (!movie_fill_of(*hv.picture, job.w, job.h))   // the worker's fill there: nothing to make here
                    job.px = fill_blur(hv.picture->px(), hv.picture->w, hv.picture->h, job.w, job.h);
                job.ns = b3perf::now_ns() - b0;   // (counted by hud_tex_apply on the render thread)
                jobs->push_back(std::move(job));
            }
            tex = slot->second.second;
        } else if (hud_colour_filter != 0) {
            const auto it = fill_still_filtered.find({d.texture, hud_colour_filter});
            if (it == fill_still_filtered.end()) return false;
            tex = it->second;
        } else {
            const auto it = fill_still.find(d.texture);
            if (it == fill_still.end()) return false;
            tex = it->second;
        }
        side_fill_quads(d, box, base, tex, right, ext, vs, is, hud_items, hud_item_marker);
        return true;
    }
    b3gfx::Device& dev = *devp;
    if (d.video >= 0 && std::size_t(d.video) < hud.videos.size()) {
        const HudVideo& hv = hud.videos[std::size_t(d.video)];
        if (!hv.picture || !show_movies) return true;
        auto& slot = fill_movie.emplace(hv.pic, std::make_pair(std::shared_ptr<const HudPicture>(), b3gfx::kNone)).first->second;
        if (slot.first != hv.picture || slot.second == b3gfx::kNone) {
            movie_fill_texture(dev, slot.second, *hv.picture);
            slot.first = hv.picture;
            ++movie_epoch_;
        }
        tex = slot.second;
    } else if (hud_colour_filter != 0) {   // HUD COLOUR FILTER -- the fill of the filtered picture
        auto it = fill_still_filtered.find({d.texture, hud_colour_filter});
        if (it == fill_still_filtered.end()) {
            b3gfx::TextureId id = b3gfx::kNone;
            const auto t = textures.find(d.texture);
            if (t != textures.end() && t->second->ok)
                id = hud_tex_upload(dev, *t->second, [&](const std::uint8_t* rgba, int w, int h, int& bw, int& bh) {   // and its original
                    std::vector<std::uint8_t> px = fill_blur(rgba, w, h, bw, bh);
                    a11y::remap_pixels(a11y::daltonize_matrix(a11y::colour_filter(hud_colour_filter)), px.data(), px.size() / 4);
                    return px;
                });
            it = fill_still_filtered.emplace(std::make_pair(d.texture, hud_colour_filter), id).first;
        }
        tex = it->second;
    } else {
        auto it = fill_still.find(d.texture);
        if (it == fill_still.end()) {
            b3gfx::TextureId id = b3gfx::kNone;
            const auto t = textures.find(d.texture);
            if (t != textures.end() && t->second->ok)   // and its original
                id = hud_tex_upload(dev, *t->second, [](const std::uint8_t* rgba, int w, int h, int& bw, int& bh) { return fill_blur(rgba, w, h, bw, bh); });
            it = fill_still.emplace(d.texture, id).first;
        }
        tex = it->second;
    }
    side_fill_quads(d, box, base, tex, right, ext, vs, is, hud_items, hud_item_marker);
    return true;
}

// side_fill's quads (its texture chosen): the part that needs no device
void View::side_fill_quads(const HudDraw& d, const float box[4], const b3gfx::DrawItem& base, b3gfx::TextureId tex, float right, float ext,
                           std::vector<b3gfx::Vertex>& vs, std::vector<std::uint32_t>& is, std::vector<b3gfx::DrawItem>& hud_items,
                           std::vector<int>& hud_item_marker) {
    if (tex == b3gfx::kNone || d.tri.size() < 3) return;
    // the backdrop's affine map (x, y) -> (u, v), from its first triangle with an area (a movie's tiles share it)
    float m[6] = {0, 0, 0, 0, 0, 0};
    bool ok = false;
    for (std::size_t t0 = 0; t0 + 2 < d.tri.size() && !ok; t0 += 3) {
        const HudVertex &a = d.tri[t0], &b = d.tri[t0 + 1], &c = d.tri[t0 + 2];
        const float det = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
        if (std::fabs(det) < 1e-3f) continue;
        const float ux = ((b.u - a.u) * (c.y - a.y) - (c.u - a.u) * (b.y - a.y)) / det, uy = ((c.u - a.u) * (b.x - a.x) - (b.u - a.u) * (c.x - a.x)) / det;
        const float vx = ((b.v - a.v) * (c.y - a.y) - (c.v - a.v) * (b.y - a.y)) / det, vy = ((c.v - a.v) * (b.x - a.x) - (b.v - a.v) * (c.x - a.x)) / det;
        m[0] = ux; m[1] = uy; m[2] = a.u - ux * a.x - uy * a.y;
        m[3] = vx; m[4] = vy; m[5] = a.v - vx * a.x - vy * a.y;
        ok = true;
    }
    if (!ok) return;
    const HudVertex& c0 = d.tri[0];
    auto colour = [&](float k) {
        const std::uint8_t* c = (d.tfx_decal && d.texture != 0) ? nullptr : c0.rgba;
        const float r = c ? float(c[0]) : 128.0f, g = c ? float(c[1]) : 128.0f, b = c ? float(c[2]) : 128.0f, a = c ? float(c[3]) : 128.0f;
        return std::uint32_t(std::lround(r * k)) | std::uint32_t(std::lround(g * k)) << 8 | std::uint32_t(std::lround(b * k)) << 16 | std::uint32_t(std::lround(a)) << 24;
    };
    const float y0 = box[1], y1 = box[3];
    for (int side = -1; side <= 1; side += 2) {
        const float edge = side < 0 ? box[0] : box[2];
        if (side < 0 ? edge > 0.5f : edge < right - 0.5f) continue;   // only beside an edge it reaches
        const float outer = side < 0 ? -ext - 2.0f : right + ext + 2.0f;
        const float xs[2] = {edge, outer}, ks[2] = {kFillInner, kFillOuter};
        b3gfx::DrawItem it = base;
        it.texture = tex;
        it.repeat_u = it.repeat_v = false;
        it.point_sample = false;
        it.sharp_alpha = false;
        it.scissor[0] = 0.0f;
        it.scissor[2] = 1.0f;
        it.first_index = std::uint32_t(is.size());
        const std::uint32_t v0i = std::uint32_t(vs.size());
        for (int yi = 0; yi < 2; ++yi)
            for (int xi = 0; xi < 2; ++xi) {
                // mirrored about the backdrop's edge, the whole side from its outer kFillDepth units only: an extension
                // of the edge's colours, not a reflection of what is inside (the intro movie's centred logo) mac5
                const float depth = d.video >= 0 ? kFillDepth : std::max(kFillDepth, std::min(std::fabs(outer - edge), 0.5f * (box[2] - box[0])));
                const float k = std::min(1.0f, depth / std::max(1.0f, std::fabs(outer - edge)));
                const float x = xs[xi], y = yi ? y1 : y0, mx = edge - (x - edge) * k;
                b3gfx::Vertex v{};
                v.pos[0] = x;
                v.pos[1] = y;
                v.uv[0] = std::clamp(m[0] * mx + m[1] * y + m[2], 0.0f, 1.0f);
                v.uv[1] = std::clamp(m[3] * mx + m[4] * y + m[5], 0.0f, 1.0f);
                v.rgba = colour(ks[xi]);
                vs.push_back(v);
            }
        for (std::uint32_t k : {0U, 1U, 3U, 0U, 3U, 2U}) is.push_back(v0i + k);
        it.index_count = 6;
        hud_items.push_back(it);
        hud_item_marker.push_back(-1);
    }
}

// a host UI layer (the PC settings page): its quads in the 640 x 448 picture mapped as hud_list maps the 2D (the 4:3
// box, half an output pixel), drawn last with GS alpha 0x44 ((Cs - Cd) As + Cd)
void View::host_ui_list(b3gfx::Device& dev, const std::shared_ptr<const HostUi>& ui, float aspect, std::vector<b3gfx::DrawItem>& out,
                        int out_h, int out_w, int slot) {
    if (!show_host_ui || ui == nullptr || ui->quads.empty() || !(aspect > 0)) return;
    HostUiBuild& B = host_build[slot >= 1 && slot <= 3 ? slot : 0];
    if (B.built != ui || B.aspect != aspect || B.h != out_h || B.w != out_w || B.filter != hud_colour_filter) {
        B.items.clear();
        const a11y::ColourFilter colour_filter = a11y::colour_filter(hud_colour_filter);   // accessibility (a11y.h)
        const a11y::Matrix3 filter_m = a11y::daltonize_matrix(colour_filter);
        constexpr float W = 640.0f, H = 448.0f;
        const float fw = std::min(1.0f, (4.0f / 3.0f) / aspect), fh = std::min(1.0f, aspect / (4.0f / 3.0f));
        const float sx = 2.0f * fw / W, sy = 2.0f * fh / H;
        const float hx = out_w > 0 ? 1.0f / float(out_w) : 0.5f * sx, hy = out_h > 0 ? 1.0f / float(out_h) : 0.5f * sy;
        const float m[16] = {sx, 0, 0, 0, 0, -sy, 0, 0, 0, 0, 1, 0, -fw + hx, fh - hy, 0.5f, 1};
        const auto tex = [&](const std::string& p) {
            auto it = host_ui_tex.find(p);
            if (it == host_ui_tex.end()) {
                b3gfx::TextureId id = b3gfx::kNone;
                if (p.empty()) {
                    const std::uint8_t white[4] = {255, 255, 255, 255};
                    id = dev.create_texture({b3gfx::TextureLevel{1, 1, white}});
                } else if (p.rfind("img:", 0) == 0) {
                    // a picture the host made (the page's button glyphs). One texture slot, refilled when the picture
                    // changes (a new device or a rebound key), so a change does not keep the old one until a reset
                    if (p == host_img_name) return host_img_tex;
                    for (const auto& im : ui->images)
                        if (im && "img:" + im->name == p && im->w > 0 && im->h > 0 && im->rgba.size() >= std::size_t(im->w) * std::size_t(im->h) * 4) {
                            dev.update_texture(host_img_tex, im->w, im->h, im->rgba.data());
                            host_img_name = host_img_tex == b3gfx::kNone ? std::string() : p;
                            break;
                        }
                    return p == host_img_name ? host_img_tex : b3gfx::kNone;
                } else if (p.rfind("hudtex:", 0) == 0) {   // a captured HUD texture by raster
                    const std::uint32_t raster = std::uint32_t(std::strtoul(p.c_str() + 7, nullptr, 16));
                    if (host_ui_hud_textures)
                        for (const auto& [key, t] : *host_ui_hud_textures)
                            if (t && t->ok && t->raster == raster && !t->rgba.empty()) {
                                id = hud_tex_upload(dev, *t);   // and its original
                                break;
                            }
                    if (id == b3gfx::kNone) return id;   // not captured yet: try again next build (no cache entry)
                } else {
                    int w = 0, h = 0;
                    std::vector<std::uint8_t> px;
                    if (read_png_rgba(p, w, h, px)) id = dev.create_texture({b3gfx::TextureLevel{w, h, px.data()}});
                    else std::fprintf(stderr, "[b3replay] host UI: cannot read %s\n", p.c_str());
                }
                it = host_ui_tex.emplace(p, id).first;
            }
            return it->second;
        };
        std::vector<b3gfx::Vertex> vs;
        std::vector<std::uint32_t> is;
        // widescreen: the picture units the window shows (a cover quad's edge coordinates move out to them, and it is
        // not clipped to the box)
        const HostUiExtent ext = host_ui_extent(aspect);
        const float wl = ext.left, wr = ext.right, wt = ext.top, wb = ext.bottom;
        const bool boxed = fw < 1.0f || fh < 1.0f;
        bool item_cover = false;
        for (const HostUiQuad& q : ui->quads) {
            const b3gfx::TextureId t = tex(ui->paths[q.path]);
            if (t == b3gfx::kNone) continue;
            const bool cover = boxed && q.cover != 0;
            if (B.items.empty() || B.items.back().texture != t || item_cover != cover) {
                item_cover = cover;
                b3gfx::DrawItem it;
                it.overlay = true;
                it.shading = b3gfx::Shading::kTrack;
                it.track_type = 0;
                it.textured = true;
                it.texture = t;
                it.gs_alpha = 0x44;
                it.overlay_blend = true;
                it.point_sample = false;
                it.scissor[0] = cover ? 0.0f : (1.0f - fw) / 2;
                it.scissor[1] = cover ? 0.0f : (1.0f - fh) / 2;
                it.scissor[2] = cover ? 1.0f : (1.0f + fw) / 2;
                it.scissor[3] = cover ? 1.0f : (1.0f + fh) / 2;
                std::memcpy(it.model, m, sizeof m);
                it.first_index = std::uint32_t(is.size());
                B.items.push_back(it);
            }
            const std::uint32_t c = q.rgba;
            const auto half = [](std::uint32_t v) { return (v * 64U + 127U) / 255U; };
            std::uint32_t rgba = half(c & 0xFFU) | half(c >> 8 & 0xFFU) << 8 | half(c >> 16 & 0xFFU) << 16 | ((c >> 24) * 128U + 127U) / 255U << 24;
            if (colour_filter != a11y::ColourFilter::kOff) rgba = a11y::remap_rgba(filter_m, rgba);   // HUD COLOUR FILTER
            const std::uint32_t base = std::uint32_t(vs.size());
            for (int k = 0; k < 4; ++k) {
                b3gfx::Vertex v{};
                v.pos[0] = q.x[k];
                v.pos[1] = q.y[k];
                if (cover && (q.cover & 1)) v.pos[0] = q.x[k] <= 0.001f ? wl : q.x[k] >= W - 0.001f ? wr : q.x[k];
                if (cover && (q.cover & 2)) v.pos[1] = q.y[k] <= 0.001f ? wt : q.y[k] >= H - 0.001f ? wb : q.y[k];
                v.uv[0] = q.u[k];
                v.uv[1] = q.v[k];
                v.rgba = rgba;
                vs.push_back(v);
            }
            for (std::uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) is.push_back(base + k);
            B.items.back().index_count = std::uint32_t(is.size()) - B.items.back().first_index;
        }
        if (!vs.empty()) {
            dev.update_vertex_buffer(B.vb, vs.data(), vs.size());
            dev.update_index_buffer(B.ib, is.data(), is.size());
        }
        for (auto& it : B.items) { it.vertices = B.vb; it.indices = B.ib; }
        B.built = ui;
        B.aspect = aspect;
        B.h = out_h;
        B.w = out_w;
        B.filter = hud_colour_filter;
    }
    out.insert(out.end(), B.items.begin(), B.items.end());
}

// ---- the 2-player split screen ----------------------------------------------------------------------

void View::split_frame(b3gfx::Device& dev, const Frame& f, const std::vector<ModelHead>& heads,
                       const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& hud_textures, bool game_cull, bool fog,
                       bool spec, int out_w, int out_h, float view_aspect, float hud_aspect,
                       std::vector<b3gfx::Device::ViewPass>& views, b3gfx::FrameParams& ofp, std::vector<b3gfx::DrawItem>& overlay) {
    orbit_away[0] = f.orbit_away[0];
    orbit_away[1] = f.orbit_away[1];
    views.assign(2, b3gfx::Device::ViewPass{});
    const float shown = 2.0f * hud_aspect;   // a half as displayed: the output's width over half its height
    const float saved_aspect = render_aspect;
    // another layout places the views itself, projects each at its own shape and moves each player's 2D into its view
    const SplitLayout layout = split_layout_of(split_layout);
    const bool own_layout = layout != SplitLayout::kGame;
    SplitView sv[2];
    split_views(layout, hud_aspect > 0 ? hud_aspect : 4.0f / 3.0f, sv);
    float view_half_w[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        Frame fk = f;
        if (k == 0) {   // a fading-out copy removed within player 2's radius only is not in this view
            for (Vehicle& v : fk.vehicles)
                if (v.gone < 0.0f && v.gone2 >= 0.0f) v.since = fk.fx.now;   // (fade 0: not drawn, nor its shadow or lights)
        }
        if (k == 1) {
            fk.cam = f.cam2;
            fk.tick_cam = f.tick_cam2;
            if (!f.view2.track_valid) fk.env_car = 0;   // reflect-tunnel: no player 2 env inputs captured
            // RenderRaceCars(1) hides player 2's own car while its camera manager says so (the look-back camera);
            // RenderShadows(1) and the corona submits are view 2's
            for (Vehicle& v : fk.vehicles) {
                v.own_hidden = v.own_hidden2;
                v.shadow.cast = v.shadow.cast2;
                v.corona.submit = v.corona.submit2;
                v.corona.sort = v.corona.sort2;
                v.listings = v.listings2;
            }
            // view 2's post passes (viewport 2's params, player 2's blur inputs); captures without them: none
            if (f.view2.post.valid) {
                fk.post = f.view2.post;
                fk.blur = f.view2.blur;
            } else {
                fk.post.choice = 0;
            }
            if (f.view2.track_valid) {   // CB3World::Render(1) draws from streamed track 1
                const View2In& t2 = f.view2;
                std::memcpy(fk.slot_unit, t2.slot_unit, sizeof fk.slot_unit);
                std::memcpy(fk.slot_kind, t2.slot_kind, sizeof fk.slot_kind);
                std::memcpy(fk.vis, t2.vis, sizeof fk.vis);
                std::memcpy(fk.backdrops, t2.backdrops, sizeof fk.backdrops);
                std::memcpy(fk.env_unit, t2.env_unit, sizeof fk.env_unit);   // reflect-tunnel: player 2's env map
                fk.env_car = t2.env_car;
                fk.current_unit = t2.current_unit;
                fk.crash.barriers = t2.barriers;
                fk.crash.barrier_group = t2.barrier_group;
                for (Vehicle& v : fk.vehicles) {
                    v.cull = v.cull2;   // and CB3TrafficSystem::Draw(1)'s choice
                    // traffic-popin's fade in / out against player 2's own 275 m radius; a fading-out copy removed
                    // within player 1's radius only is not in this view
                    const bool other = v.gone >= 0.0f && v.gone2 < 0.0f;
                    v.since = other ? fk.fx.now : v.since2;
                    v.gone = other ? -1.0f : v.gone2;
                }
            }
            swap_view2();
        }
        b3gfx::Device::ViewPass& vp = views[std::size_t(k)];
        if (own_layout) {   // the view's rect and its own view window (Hor+ from the layout's vertical)
            std::memcpy(vp.rect, sv[k].rect, sizeof vp.rect);
            fk.cam.half_h = split_view_half_h(layout, fk.cam.half_w, fk.cam.half_h);
            fk.cam.half_w = fk.cam.half_h * sv[k].aspect;
            view_half_w[k] = fk.cam.half_w;
            b3view::frame_params(sky, fk.cam.m.r[3], fk.cam.m.r[2], fog, spec, vp.fp);
            game_view_proj(fk.cam, sv[k].aspect, vp.fp.view_proj);
            car_frame(vp.fp);
            post_frame(fk, sv[k].aspect, vp.fp);
            render_aspect = sv[k].aspect;
            // the game's visibility results are for its own top / bottom frustum, this view's is another: the
            // renderer's own culling (a window's default)
            draw_list(dev, fk, heads, false, vp.fp.eye, vp.items);
            if (k == 1) swap_view2();
            continue;
        }
        vp.rect[0] = 0.0f;
        vp.rect[1] = 0.5f * float(k);
        vp.rect[2] = 1.0f;
        vp.rect[3] = 0.5f * float(k + 1);
        b3view::frame_params(sky, fk.cam.m.r[3], fk.cam.m.r[2], fog, spec, vp.fp);
        game_view_proj(fk.cam, view_aspect > 0 ? view_aspect : fk.cam.half_w / fk.cam.half_h, vp.fp.view_proj);
        car_frame(vp.fp);
        post_frame(fk, view_aspect > 0 ? view_aspect : shown, vp.fp);
        render_aspect = view_aspect;
        draw_list(dev, fk, heads, game_cull, vp.fp.eye, vp.items);
        if (k == 1) swap_view2();
    }
    render_aspect = saved_aspect;
    ofp = views[0].fp;
    overlay.clear();
    // the 2D laid out at 4:3 over the whole output, then each draw moved into its view; an overlay of the front end's
    // panels over both views (the pause menu, the event intro: perf1's hud_overlay_panels) is one screen's
    if (own_layout && !(f.hud && hud_overlay_panels(*f.hud))) {
        const bool merge = hud_merge;   // split_hud indexes `overlay` as hud_items (one item per entry)
        hud_merge = false;
        hud_split_pass_ = true;   // promptround
        hud_list(dev, f.hud, hud_textures, 4.0f / 3.0f, overlay, out_h, out_w, nullptr);
        hud_split_pass_ = false;
        hud_merge = merge;
        if (f.hud) split_hud(*f.hud, f, views, view_half_w, out_w, out_h, overlay);
        return;
    }
    // markers at the game's own places
    hud_carousel = f.carousel; hud_tick = f.tick;
    hud_list(dev, f.hud, hud_textures, hud_aspect, overlay, out_h, out_w, nullptr);
}

// each item of a split frame's 2D (hud_list at 4:3 over the whole output: x_ndc = sx x - 1 + hx, y_ndc = 1 - hy - sy y,
// sx = 2 / width, sy = 2 / height) moved by its draw's placement (output pixels: x' = a x + b, y' = c y + d).
void View::split_hud(const HudFrame& hud, const Frame& f, const std::vector<b3gfx::Device::ViewPass>& views, const float half_w[2],
                     int out_w, int out_h, std::vector<b3gfx::DrawItem>& items) const {
    if (out_w <= 0 || out_h <= 0 || hud.width <= 0 || hud.height <= 0 || views.size() < 2) return;
    const float W = float(hud.width), H = float(hud.height), ow = float(out_w), oh = float(out_h);
    SplitView sv[2];
    for (int k = 0; k < 2; ++k) {
        std::memcpy(sv[k].rect, views[std::size_t(k)].rect, sizeof sv[k].rect);
        sv[k].aspect = (sv[k].rect[2] - sv[k].rect[0]) * ow / std::max(1.0f, (sv[k].rect[3] - sv[k].rect[1]) * oh);
    }
    const HudPlace place[2] = {split_hud_place(0, sv[0], out_w, out_h, hud.width, hud.height),
                               split_hud_place(1, sv[1], out_w, out_h, hud.width, hud.height)};
    const HudPlace whole = frame_hud_place(out_w, out_h, hud.width, hud.height);
    const auto apply = [&](b3gfx::DrawItem& it, const HudAffine& m, const float clip[4]) {
        split_hud_model(m, hud.width, hud.height, out_w, out_h, it.model);
        if (!split_hud_scissor(m, hud.width, hud.height, out_w, out_h, clip, it.scissor)) it.index_count = 0;
    };
    const std::size_t n = std::min(items.size(), hud_items.size());
    for (std::size_t k = 0; k < n; ++k) {
        b3gfx::DrawItem& it = items[k];
        const int di = k < hud_item_draw.size() ? hud_item_draw[k] : -1;
        const int mi = k < hud_item_marker.size() ? hud_item_marker[k] : -1;
        if (mi >= 0 && std::size_t(mi) < hud.markers.size()) {   // a rival marker: its point through its own view's camera
            const HudMarker& mk = hud.markers[std::size_t(mi)];
            const int v = mk.view == 1 ? 1 : 0;
            float w[3] = {mk.world[0], mk.world[1], mk.world[2]};
            if (mk.vehicle != 0)
                for (const Vehicle& veh : f.vehicles)
                    if (veh.id == mk.vehicle) { for (int i = 0; i < 3; ++i) w[i] = veh.main.r[3][i] + mk.offset[i]; break; }
            const float* vp = views[std::size_t(v)].fp.view_proj;
            float c[4];
            for (int i = 0; i < 4; ++i) c[i] = vp[i] * w[0] + vp[4 + i] * w[1] + vp[8 + i] * w[2] + vp[12 + i];
            if (!mk.valid || !(c[3] > std::max(1e-4f, mk.znear)) || !(half_w[v] > 0) || !(mk.k[2] > 0) || !(mk.z > 0)) {
                it.index_count = 0;
                continue;
            }
            const HudPlace& p = place[v];
            const float dw = p.dst[2] - p.dst[0], dh = p.dst[3] - p.dst[1];
            const float cx = hud_mirror ? -c[0] : c[0];   // the point mirrored in its view
            const float px = p.dst[0] + 0.5f * (cx / c[3] + 1.0f) * dw, py = p.dst[1] + 0.5f * (1.0f - c[1] / c[3]) * dh;
            // its size: the game's rule at this depth through this view's focal length, in output pixels per 2D unit of
            // the captured marker (the game's focal length: 0.5 sw / half_w = 0.5 sw x +0x50 2D units)
            const float focal = 0.5f * dw / half_w[v], game_focal = 0.5f * float(mk.sw > 0 ? mk.sw : hud.width) * mk.k[2];
            const float sigma = std::clamp(focal * hud_marker_size_rule(c[3]) / (game_focal * hud_marker_size_rule(mk.z)),
                                           0.25f * p.scale, 4.0f * p.scale);
            apply(it, HudAffine{sigma, px - sigma * mk.x, sigma, py - sigma * mk.y}, p.dst);
            continue;
        }
        if (di < 0 || std::size_t(di) >= hud.draws.size() || hud.draws[std::size_t(di)].tri.empty()) {
            apply(it, split_hud_affine(whole, 0.5f, 0.5f, false), whole.dst);
            continue;
        }
        const HudDraw& d = hud.draws[std::size_t(di)];
        float box[4] = {1e30f, 1e30f, -1e30f, -1e30f};
        for (const HudVertex& hv : d.tri) {
            box[0] = std::min(box[0], hv.x); box[1] = std::min(box[1], hv.y);
            box[2] = std::max(box[2], hv.x); box[3] = std::max(box[3], hv.y);
        }
        // its view: the band its box lies in; a draw over both bands (a menu over the race) is the frame's
        const float mid = 0.5f * H;
        const int v = box[1] < mid - 8.0f && box[3] > mid + 8.0f ? -1 : 0.5f * (box[1] + box[3]) >= mid ? 1 : 0;
        const HudPlace& p = v < 0 ? whole : place[v];
        float ax = 0.5f, ay = 0.5f;
        split_hud_anchor(p, box, &ax, &ay);
        if (d.object >= 0 && std::size_t(d.object) < hud.objects.size()) {   // a HUD component's: its EHUDAlign point
            const int ci = hud.objects[std::size_t(d.object)].component;
            if (ci >= 0 && std::size_t(ci) < hud.components.size() && hud.components[std::size_t(ci)].align >= 0 &&
                hud.components[std::size_t(ci)].align < 8) {
                ax = hud.components[std::size_t(ci)].fx;
                ay = hud.components[std::size_t(ci)].fy;
            }
        }
        // the edge pieces the game lays against the raster's sides go to the view's sides (both: stretched over it)
        const bool at_l = box[0] <= 0.5f, at_r = box[2] >= W - 0.5f;
        if (at_l != at_r) ax = at_l ? 0.0f : 1.0f;
        apply(it, split_hud_affine(p, ax, ay, at_l && at_r), p.dst);
    }
}

// ---- front-end frames ----------------------------------------------------------------------------------

void frontend_params(b3gfx::FrameParams& fp) {
    for (float& v : fp.view_proj) v = 0;
    fp.view_proj[0] = fp.view_proj[5] = fp.view_proj[10] = fp.view_proj[15] = 1;
    fp.clear[0] = fp.clear[1] = fp.clear[2] = 0;
    fp.clear[3] = 1;
    fp.present_scale = 255.0f / 128.0f;
}

namespace {

// fe2: CB3World::RenderFrontEnd's floor reflection [C matched 0x275EF0]: before its first CB3RaceCar::Draw it negates
// the car's up row (+0x10) and position y (+0x30) and sets lighting set A
Vehicle floor_reflection(const Vehicle& v) {
    Vehicle r = v;
    Mat34 m = v.main;
    for (int k = 0; k < 3; ++k) m.r[1][k] = -m.r[1][k];
    m.r[3][1] = -m.r[3][1];
    const Mat34 d = mul(inverse_affine(v.main), m);
    r.main = m;
    r.body = mul(v.body, d);
    for (int w = 0; w < v.nwheel && w < 6; ++w) if (v.wheel_state[w] != 3) r.wheel[w] = mul(v.wheel[w], d);
    for (int b = 0; b < v.nbit && b < 7; ++b) if (v.bit_state[b] < 3) r.bit[b] = mul(v.bit[b], d);
    static const float kSetA[9] = {0.625f, -0.4956515133f, -0.1862764955f, -0.3000000119f, 0.2937499881f, 0.1703812927f,
                                   -0.1570656002f, 0.237499997f, 0.131249994f};
    std::memcpy(r.sh, kSetA, sizeof r.sh);
    r.sh_count = 9;
    return r;
}

// The car file's shadow inputs at the offsets RenderFrontEndShadow reads from the vehicle data (+0x0D wheel count,
// +0xE80 / +0xE90 box, +0xBB0 + 0x40 k wheel records) [C 0x303750 asm]
bool file_shadow(const std::vector<std::uint8_t>& b, Vehicle::Shadow& s) {
    auto f32 = [&](std::size_t o) { float v = 0; if (o + 4 <= b.size()) std::memcpy(&v, b.data() + o, 4); return v; };
    if (b.size() < 0xEA0) return false;
    const int n = std::int8_t(b[0x0D]);
    if (n < 3 || n > 6) return false;
    s.radius = f32(0x18);
    for (int k = 0; k < 3; ++k) { s.sup[k] = f32(0xE80 + 4 * std::size_t(k)); s.inf[k] = f32(0xE90 + 4 * std::size_t(k)); }
    s.front_z = f32(0xBB0 + 0x40 * 1 + 8);
    s.rear_z = f32(0xBB0 + 0x40 * std::size_t(n - 2) + 8);
    return true;
}

}  // namespace

// view.h RoomCpu: the showroom's CPU half -- the route found by its fingerprint, its two files read, the backdrops
// decoded (read_track as showroom() always called it); any thread (it touches no View state)
std::shared_ptr<View::RoomCpu> View::room_cpu_make(const std::string& game, std::uint32_t size, int units, const b3gfx::Device* dev) {
    auto rc = std::make_shared<RoomCpu>();
    rc->size = size;
    rc->units = units;
    auto t = std::chrono::steady_clock::now();
    auto lap = [&t] {
        const auto n = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(n - t).count();
        t = n;
        return ms;
    };
    rc->route = find_route(game, size, units, {});
    rc->ms_find = lap();
    if (rc->route.empty()) return rc;
    std::vector<std::uint8_t> st, sm;
    b3asset::read_file(rc->route + "/STATIC.DAT", st);
    b3asset::read_file(rc->route + "/STREAMED.DAT", sm);
    rc->ms_read = lap();
    if (st.size() < 0x60) { rc->why = "STATIC.DAT too short"; return rc; }
    std::memcpy(rc->hdr, st.data(), sizeof rc->hdr);
    b3asset::GsMemory gs;
    b3asset::TrackOptions to;
    to.streamed = to.instances = to.props = false;   // RenderFrontEnd draws the backdrops alone
    to.lines = true;
    rc->ok = b3asset::read_track({st.data(), st.size()}, {sm.data(), sm.size()}, to, gs, rc->model, &rc->why);
    rc->ms_decode = lap();
    if (rc->ok && dev && !b3asset::hd_textures()) {   // the textures' CPU half
        rc->ready.resize(rc->model.textures.size());
        for (std::size_t i = 0; i < rc->model.textures.size(); ++i) {
            const auto& t = rc->model.textures[i];
            if (t.levels.empty() || t.levels[0].rgba.empty()) continue;
            std::vector<b3gfx::TextureLevel> lv;
            for (const auto& l : t.levels) lv.push_back({l.w, l.h, l.rgba.data()});
            b3gfx::Device::PreparedTex pt = dev->prepare_texture(lv);
            if (!pt) continue;
            for (const auto& l : t.levels) rc->ready[i].sizes.emplace_back(l.w, l.h);
            rc->ready[i].tex = std::move(pt);
        }
        rc->ms_tex = lap();
    }
    if (dev) {   // the sky, the car globals, the sun's table, the shadow's file
        rc->env_ok = b3view::read_route_enviro(rc->route, rc->enviro);
        if (b3asset::read_file(game + "/DATA/GLOBAL.TXD", rc->global_txd)) {
            rc->globals_read = true;
            rc->slots_n = b3view::decode_car_globals(rc->global_txd, rc->slots, &rc->slots_why);
            if (!b3asset::hd_textures()) {
                rc->slot_ready_ok = true;
                for (int s = 1; s <= rc->slots_n && s < 5; ++s) {
                    std::vector<b3gfx::TextureLevel> lv;
                    for (const auto& l : rc->slots[s].levels) lv.push_back({l.w, l.h, l.rgba.data()});
                    rc->slot_ready[s] = lv.empty() ? nullptr : dev->prepare_texture(lv);
                    if (!rc->slot_ready[s]) rc->slot_ready_ok = false;
                }
            }
        }
        rc->flare = b3view::Sun::read_flare(game);
        rc->flare_read = true;
        rc->ms_more = lap();
    }
    return rc;
}

#if defined(__vita__)
extern "C" int b3vita_mem_low() __attribute__((weak));   // vita_main.cpp: the low-memory state (B3VITA_MEM_FLOOR_MB)
#endif
// B3NATIVE_MEM_RETRY 1: a race route's fingerprint (16 units or more: live.cpp preload's own test; the front end's
// showroom is US/C5_V1, 4 units) is never made a showroom.
static bool room_race_route(int units) {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MEM_RETRY"); return e && *e && *e != '0'; }();
    if (!on || units < 16) return false;
    static bool told = false;
    if (!told) {
        told = true;
        std::printf("[b3live] REL-2 MEM-RETRY: no showroom of a race route (%d units)\n", units);
        std::fflush(stdout);
    }
    return true;
}
void View::room_prefetch(const b3gfx::Device* dev, std::uint32_t size, int units) {
    if (size == 0 || units <= 0 || room_race_route(units)) return;
#if defined(__vita__)
    // with memory low (B3VITA_MEM_FLOOR_MB + 4 MB) no worker (its thread's stack is user memory): the showroom made on
    // this thread when the page needs it, as without ROOM_AHEAD (said once)
    if (b3vita_mem_low && b3vita_mem_low() && !room_job_.valid()) {
        static bool told = false;
        if (!told) {
            told = true;
            std::printf("[b3live] MEM-1 showroom worker skipped (memory low): the showroom made on this thread\n");
        }
        return;
    }
#endif
    if (room_job_.valid()) {
        if (room_job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;   // (still running)
        std::shared_ptr<RoomCpu> rc;
        try { rc = room_job_.get(); } catch (...) { rc.reset(); }
        if (!room_job_drop_ && rc) room_cpu_ = rc;
        room_job_drop_ = false;
    }
    if (room.tried && room.size == size && room.units == units) return;   // (the showroom is made)
    if (room_cpu_ && room_cpu_->size == size && room_cpu_->units == units) return;   // (its CPU half is ready)
    room_job_size_ = size;
    room_job_units_ = units;
    // seen on device: "the renderer stopped with an exception: No more processes" at the crash walk's second front-end
    // visit, the process's memory used up -- the meter's free=-2M -- so this worker's thread could not be made
    try {
        room_job_ = std::async(std::launch::async, [g = game, size, units, dev] {
#if defined(__vita__)
            // below the render thread, the game, the movie and the feed (a front-end job that is ready long before it
            // is used)
            sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 165);
#endif
            return room_cpu_make(g, size, units, dev);
        });
    } catch (const std::exception& ex) {
        static bool told = false;
        if (!told) {
            told = true;
            std::printf("[b3live] PLAY-4 showroom worker not started (%s): the showroom made on this thread" "\n", ex.what());
        }
        return;
    }
    std::printf("[b3live] PLAY-3 showroom: its CPU half started on a worker (fingerprint %u / %d)\n", size, units);
}

void View::room_prefetch_drop() {
    room_cpu_.reset();
    if (room_job_.valid()) room_job_drop_ = true;   // (dropped by room_prefetch once done: no wait here)
}

View::Showroom* View::showroom(b3gfx::Device& dev, std::uint32_t size, int units) {
    if (size == 0 || units <= 0 || room_race_route(units)) return nullptr;
    if (room.tried && room.size == size && room.units == units) return room.route.empty() ? nullptr : &room;
    room = Showroom{};   // a different static track (never seen: the front end keeps US/C5_V1)
    room.tried = true;
    room.size = size;
    room.units = units;
    // B3NATIVE_ROOM_AHEAD: the CPU half from the worker's job (waited for if still running) or kept from before;
    // without it made here as always (and kept: the next visit after a race needs only the GPU half)
    const auto t0 = std::chrono::steady_clock::now();
    auto since = [](std::chrono::steady_clock::time_point a) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a).count(); };
    const char* src = "made here";
    double ms_wait = 0;
    if (room_job_.valid() && room_job_size_ == size && room_job_units_ == units && !room_job_drop_) {
        try { room_cpu_ = room_job_.get(); } catch (...) { room_cpu_.reset(); }
        ms_wait = since(t0);
        src = "the worker's";
    } else if (room_cpu_ && room_cpu_->size == size && room_cpu_->units == units) {
        src = "kept";
    }
    if (!room_cpu_ || room_cpu_->size != size || room_cpu_->units != units) {
        room_cpu_ = room_cpu_make(game, size, units, nullptr);
        src = "made here";
    }
    const RoomCpu& rc = *room_cpu_;
    const std::string r = rc.route;
    if (r.empty()) { std::fprintf(stderr, "showroom: no TRACKS/*/*/STATIC.DAT with size %u and %d units\n", size, units); return nullptr; }
    if (!rc.ok && rc.why == "STATIC.DAT too short") return nullptr;
    const auto t1 = std::chrono::steady_clock::now();
    std::string why = rc.why;
    int used_ready = 0;
    for (const auto& t : rc.ready) used_ready += t.tex ? 1 : 0;
    const int ntex = int(rc.model.textures.size());
    std::vector<b3view::ReadyTexture>* ready = used_ready ? &room_cpu_->ready : nullptr;   // (used once: build_scene releases them)
    if (!rc.ok || !(room_keep ? b3view::build_scene(dev, b3asset::Model(rc.model), true, room.hi, &why, nullptr, {}, {}, ready)
                              : b3view::build_scene(dev, std::move(room_cpu_->model), true, room.hi, &why, nullptr, {}, {}, ready))) {
        std::fprintf(stderr, "showroom %s: %s\n", r.c_str(), why.c_str());
        return nullptr;
    }
    const double ms_scene = since(t1);
    const auto t2 = std::chrono::steady_clock::now();
    // RenderAllBackdrops' ranges from the static data header [C asm 0x21D2E0]: 0 = [0, s8 +0x14), 1 = [s8 +0x14, s8
    // +0x15), 2 = [s8 +0x15, s16 +0x1C)
    std::int16_t end2 = 0;
    std::memcpy(&end2, rc.hdr + 0x1C, 2);
    const int bound[4] = {0, std::int8_t(rc.hdr[0x14]), std::int8_t(rc.hdr[0x15]), end2};
    for (std::size_t i = 0; i < room.hi.model.draws.size(); ++i) {
        int k = 0;
        const std::string& p = room.hi.model.draws[i].part;
        if (p.rfind("backdrop+", 0) == 0 || std::sscanf(p.c_str(), "backdrop %d", &k) != 1) continue;
        for (int g = 0; g < 3; ++g) if (k >= bound[g] && k < bound[g + 1]) room.range[g].push_back(int(i));
    }
    room.sky.prelit = true;
    const bool pre = rc.env_ok || rc.globals_read || rc.flare_read;   // the worker's reads
    if (rc.env_ok) {   // (add_enviro's two halves: the read on the worker)
        room.sky.enviro = rc.enviro;
        b3view::add_enviro(dev, room.sky);
    } else if (!b3view::add_enviro(dev, r, room.sky)) std::fprintf(stderr, "showroom %s: no ENVIRO.DAT (no sky)\n", r.c_str());
    const double ms_sky = since(t2);
    const auto t3 = std::chrono::steady_clock::now();
    std::string w;
    // load_car_globals' two halves (decode_car_globals on the worker; the same upload)
    const b3gfx::Device::PreparedTex* slot_ready = rc.slot_ready_ok ? rc.slot_ready : nullptr;
    auto globals = [&](b3view::CarGlobals& out, std::string* why) {
        if (!rc.globals_read) return b3view::load_car_globals(dev, game, out, why);
        b3view::upload_car_globals(dev, rc.slots, rc.slots_n, out, slot_ready);
        if (rc.slots_n != 4 && why) *why = rc.slots_why;
        return rc.slots_n == 4;
    };
    if (!globals(room.globals, &w)) std::fprintf(stderr, "cars: %s (slots 1-4 untextured)\n", w.c_str());
    if (!frontend_globals) {   // the car thumbnails' (render_car_picture) loaded with the room
        std::string why;
        if (!globals(car_globals, &why)) std::fprintf(stderr, "cars: %s (slots 1-4 untextured)\n", why.c_str());
        frontend_globals = true;
    }
    const double ms_glob = since(t3);
    const auto t4 = std::chrono::steady_clock::now();
    if (room.sky.has_enviro) {
        b3view::set_car_environment(dev, room.sky.enviro, room.globals);
        if (std::string sw; !(rc.flare_read ? room.sun.load(dev, room.sky.enviro, r, rc.flare, &sw) : room.sun.load(dev, room.sky.enviro, r, game, &sw)) ||
                            !sw.empty())
            std::fprintf(stderr, "showroom %s: %s\n", r.c_str(), sw.empty() ? "no sun corona" : sw.c_str());
    }
    const double ms_sun = since(t4);
    const auto t5 = std::chrono::steady_clock::now();
    if (!(rc.globals_read ? room.fx.load_txd(dev, rc.global_txd, &w) : room.fx.load(dev, game, &w)))
        std::fprintf(stderr, "showroom: %s (no shadow)\n", w.c_str());
    room.route = r;
    std::printf("[b3live] PLAY-3 showroom %s (load %llu): CPU half %s (find %.0f + read %.0f + decode %.0f + textures %.0f ms, %d of %d "
                "textures converted there; waited %.0f ms here); this thread: scene %.0f, sky %.0f, car globals %.0f, sun %.0f, shadow %.0f; "
                "%.0f ms in all here%s\n", r.c_str(), (unsigned long long)++room_loads_, src, rc.ms_find, rc.ms_read, rc.ms_decode, rc.ms_tex,
                used_ready, ntex, ms_wait, ms_scene, ms_sky, ms_glob, ms_sun, since(t5), since(t0),
                pre ? " (the sky / globals / flare / shadow file read and decoded on the worker)" : "");
    std::fflush(stdout);
    if (!room_keep) room_cpu_.reset();
    std::fprintf(stderr, "showroom %s: backdrop ranges [0, %d) [%d, %d) [%d, %d): %zu / %zu / %zu draws\n", r.c_str(), bound[1], bound[1],
                 bound[2], bound[2], bound[3], room.range[0].size(), room.range[1].size(), room.range[2].size());
    return &room;
}

void View::garage_prefetch(b3gfx::Device& dev, int file) {
    if (cars_job) cars_join();
    for (auto it = garage_jobs_.begin(); it != garage_jobs_.end();) {   // the done jobs handed over (their file's bytes too)
        if (it->fut.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { ++it; continue; }
        std::shared_ptr<std::pair<std::vector<std::uint8_t>, fastroute::CarReady>> r;
        try { r = it->fut.get(); } catch (...) { r.reset(); }
        if (r && r->second.how == 2) {
            CarFile& cf = cars[std::size_t(it->file)];
            if (cf.bytes.empty() && !cf.partial) cf.bytes = std::move(r->first);
            const fastroute::CarKey key{it->file, 0, r->second.block};
            if (!car_models.count(key)) car_ready_.emplace(key, std::move(r->second));
            ++garage_made_;
        } else {
            ++garage_failed_;
        }
        it = garage_jobs_.erase(it);
    }
    if (file < 0 || std::size_t(file) >= cars.size() || file == garage_last_) return;
    garage_last_ = file;
    // the neighbours: the same folder, CAR<n +- 1, 2> with the same extension
    auto split = [](const std::string& p, std::string& dir, std::string& stem, int& n, std::string& ext) {
        const std::size_t s = p.find_last_of("/\\");
        dir = s == std::string::npos ? std::string() : p.substr(0, s + 1);
        const std::string name = s == std::string::npos ? p : p.substr(s + 1);
        const std::size_t dot = name.find_last_of('.');
        ext = dot == std::string::npos ? std::string() : name.substr(dot);
        const std::string base = dot == std::string::npos ? name : name.substr(0, dot);
        std::size_t d = base.size();
        while (d > 0 && std::isdigit(static_cast<unsigned char>(base[d - 1]))) --d;
        if (d == base.size()) return false;
        stem = base.substr(0, d);
        n = std::atoi(base.c_str() + d);
        return true;
    };
    std::string dir, stem, ext;
    int n = 0;
    if (!split(cars[std::size_t(file)].path, dir, stem, n, ext)) return;
    const b3gfx::Device* devp = &dev;
    int started = 0;
    for (int dn : {1, -1, 2, -2}) {
        if (garage_jobs_.size() >= 4) break;
        const std::string want = dir + stem + std::to_string(n + dn) + ext;
        int nb = -1;
        for (std::size_t i = 0; i < cars.size(); ++i)
            if (cars[i].path == want) { nb = int(i); break; }
        if (nb < 0 || cars[std::size_t(nb)].partial || !garage_seen_.insert(nb).second) continue;
        bool loaded = false;
        for (auto it = car_models.lower_bound({nb, INT_MIN, INT_MIN}); it != car_models.end() && std::get<0>(it->first) == nb; ++it)
            if (std::get<1>(it->first) == 0 && it->second) { loaded = true; break; }
        if (loaded) continue;
        GarageJob j;
        j.file = nb;
        const std::string path = cars[std::size_t(nb)].path;
        const std::vector<std::uint8_t> have = cars[std::size_t(nb)].bytes;   // (a copy: the render thread keeps its own)
        try {
            j.fut = std::async(std::launch::async, [path, have, devp] {
#if defined(__vita__)
                sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 165);   // (below the game, the render thread, the movie)
#endif
                auto r = std::make_shared<std::pair<std::vector<std::uint8_t>, fastroute::CarReady>>();
                r->first = have;
                if (r->first.empty() && !b3asset::read_file(path, r->first)) return r;
                fastroute::CarReady& cr = r->second;
                int blk = -1;
                std::string why;
                if (!b3view::decode_car_model(r->first, 0, 3, cr.model, blk, &why) || cr.model.vertices.empty()) return r;
                cr.tex.resize(cr.model.textures.size());
                for (std::size_t i = 0; i < cr.model.textures.size(); ++i) {   // (fastroute's car job's texture half)
                    auto& t = cr.model.textures[i];
                    if (t.levels.empty() || t.levels[0].rgba.empty()) continue;
                    std::vector<b3gfx::TextureLevel> lv;
                    for (const auto& l : t.levels) lv.push_back({l.w, l.h, l.rgba.empty() ? nullptr : l.rgba.data()});
                    b3gfx::Device::PreparedTex pt = devp->prepare_texture(lv);
                    if (!pt) continue;
                    for (auto& l : t.levels) {
                        cr.tex[i].sizes.emplace_back(l.w, l.h);
                        std::vector<std::uint8_t>().swap(l.rgba);
                    }
                    cr.tex[i].tex = std::move(pt);
                }
                cr.block = blk;
                cr.how = 2;
                return r;
            });
        } catch (...) {   // (no thread: none ahead)
            continue;
        }
        garage_jobs_.push_back(std::move(j));
        ++started;
    }
    if (started)
        std::printf("[b3live] PLAY-3 garage ahead (B3NATIVE_GARAGE_AHEAD 1): car %s shown, %d neighbours' models started on workers (%llu made, %llu "
                    "failed so far)\n", cars[std::size_t(file)].path.c_str(), started, (unsigned long long)garage_made_,
                    (unsigned long long)garage_failed_);
}

void View::bake_room_env(b3gfx::Device& dev, Showroom& sr, const float centre[3]) {
    float dd = 0;
    for (int k = 0; k < 3; ++k) dd = std::max(dd, std::fabs(centre[k] - sr.env_centre[k]));
    if (dd < 0.01f && sr.env != b3gfx::kNone) return;
    std::memcpy(sr.env_centre, centre, sizeof sr.env_centre);
    static const bool bake_cache = [] { const char* e = std::getenv("B3NATIVE_ROOM_BAKE_CACHE"); return e && *e && *e != '0'; }();
    if (bake_cache) {   // view.h env_kept: a map baked at this centre (within 1 cm) before
        for (const auto& [c, img] : sr.env_kept) {
            float d = 0;
            for (int k = 0; k < 3; ++k) d = std::max(d, std::fabs(centre[k] - c[k]));
            // B3NATIVE_ROOM_BAKE_TOL_CM=<cm> (default 1: the bake's own reuse rule) -- a kept map baked within that
            // many cm of this centre is taken (one first-time car's centre within 1 cm of another's)
            static const float tol = [] { const char* e = std::getenv("B3NATIVE_ROOM_BAKE_TOL_CM"); return e && *e ? std::max(0.0f, float(std::atof(e))) * 0.01f : 0.01f; }();
            if (d >= std::max(tol, 1e-6f)) continue;
            dev.update_texture(sr.env, 256, 128, img.data());
            ++sr.env_hits;
            std::printf("[b3live] PLAY-3 showroom env (B3NATIVE_ROOM_BAKE_CACHE 1): %llu baked, %llu taken from the kept maps\n",
                        (unsigned long long)sr.env_bakes, (unsigned long long)sr.env_hits);
            return;
        }
    }
    // what RenderFrontEnd draws into its env-map cameras [C matched 0x275EF0]: RenderSkyToEnvironmentMap (the sky's env
    // components, here the main sky's draws [G]), RenderAllBackdrops ranges 0, 1, 2; no full-screen specular
    std::vector<b3gfx::DrawItem> items(sr.sky.items.begin(), sr.sky.items.end());
    for (int g = 0; g < 3; ++g) for (int k : sr.range[g]) items.push_back(sr.hi.items[std::size_t(k)]);
    constexpr int kFace = 128, kW = 256, kH = 128;
    const float dirs[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    const float ups[6][3] = {{0, 1, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 1}, {0, 1, 0}, {0, 1, 0}};
    float vp[6][16];
    std::vector<std::uint8_t> face[6];
    // L60 WP-8 B (the locked-60 plan: the garage's car switch 213-260 ms, of it the env bake 92-98 ms).
    static const int bake_par = [] { const char* e = std::getenv("B3NATIVE_ROOM_BAKE_PAR"); return e && *e ? std::clamp(std::atoi(e), 0, 4) : 0; }();
    static const bool bake_table = [] { const char* e = std::getenv("B3NATIVE_ROOM_BAKE_TABLE"); return e && *e && *e != '0'; }();
    static const bool bake_check = [] { const char* e = std::getenv("B3NATIVE_ROOM_BAKE_CHECK"); return e && *e && *e != '0'; }();
    static const bool bake_probe = [] { const char* e = std::getenv("B3NATIVE_WP8_PROBE"); return e && *e && *e != '0'; }();
    const auto bake_t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < 6; ++f) {
        b3gfx::FrameParams fp;
        b3view::frame_params(sr.sky, centre, dirs[f], true, false, fp);
        fp.present_scale = 1.0f;   // read back in frame units, the GS env map's range (the lights up to 255)
        float v[16], p[16];
        b3gfx::mat4_look(centre, dirs[f], ups[f], v);
        // a little wider than 90 degrees so every direction lands inside some face with a texel to spare
        b3gfx::mat4_perspective_reverse_z(2.0f * std::atan(1.02f), 1.0f, 0.05f, p);
        b3gfx::mat4_mul(p, v, vp[f]);
        std::memcpy(fp.view_proj, vp[f], sizeof fp.view_proj);
        if (!dev.draw_offscreen(kFace, kFace, fp, items, face[f])) { std::fprintf(stderr, "showroom env: offscreen draw failed\n"); return; }
    }
    const auto bake_t1 = std::chrono::steady_clock::now();
    // the dome mapping's inverse (car.frag env_sky): u = azimuth turns, v above the horizon 0.765625 - 0.75 h, below
    // 0.765625 + 0.25 h, h = 2e - e^2, |d.y| / |d.xz| = h / (1 - e^2)
    const auto dome_dir = [](int x, int y, float d[3]) {
        const float v = (float(y) + 0.5f) / float(kH);
        const bool up = v < 0.765625f;
        const float h = std::clamp(up ? (0.765625f - v) / 0.75f : (v - 0.765625f) / 0.25f, 0.0f, 0.999f);
        const float e = 1.0f - std::sqrt(1.0f - h);
        const float t = h / std::max(1.0f - e * e, 1e-4f);
        const float hor = 1.0f / std::sqrt(1.0f + t * t), dy = (up ? t : -t) * hor;
        const float az = (float(x) + 0.5f) / float(kW) * 6.2831853f;
        d[0] = std::cos(az) * hor;
        d[1] = dy;
        d[2] = std::sin(az) * hor;
    };
    // a dome texel's face, texel and weights as seen through the matrices m from the point at `at` (WP-8's table: the
    // origin with the translation-free matrices)
    struct Tap { int f = -1; int x0 = 0, y0 = 0; float ax = 0, ay = 0; };
    const auto tap_of = [](const float (*m)[16], const float at[3], const float d[3]) {
        Tap tp;
        for (int f = 0; f < 6; ++f) {
            float c[4];
            for (int i = 0; i < 4; ++i) c[i] = m[f][i] * (at[0] + d[0]) + m[f][4 + i] * (at[1] + d[1]) + m[f][8 + i] * (at[2] + d[2]) + m[f][12 + i];
            if (!(c[3] > 1e-6f)) continue;
            const float nx = c[0] / c[3], ny = c[1] / c[3];
            if (std::fabs(nx) > 1.0f || std::fabs(ny) > 1.0f) continue;
            const float fx = (nx * 0.5f + 0.5f) * kFace - 0.5f, fy = (0.5f - ny * 0.5f) * kFace - 0.5f;
            tp.f = f;
            tp.x0 = std::clamp(int(std::floor(fx)), 0, kFace - 2);
            tp.y0 = std::clamp(int(std::floor(fy)), 0, kFace - 2);
            tp.ax = std::clamp(fx - float(tp.x0), 0.0f, 1.0f);
            tp.ay = std::clamp(fy - float(tp.y0), 0.0f, 1.0f);
            return tp;
        }
        return tp;
    };
    const auto sample = [&face](const Tap& tp, std::uint8_t* o) {
        if (tp.f < 0) return;
        const int x0 = tp.x0, y0 = tp.y0;
        const float ax = tp.ax, ay = tp.ay;
        for (int ch = 0; ch < 3; ++ch) {
            auto px = [&](int xx, int yy) { return float(face[tp.f][4 * (std::size_t(yy) * kFace + std::size_t(xx)) + std::size_t(ch)]); };
            const float val = (px(x0, y0) * (1 - ax) + px(x0 + 1, y0) * ax) * (1 - ay) + (px(x0, y0 + 1) * (1 - ax) + px(x0 + 1, y0 + 1) * ax) * ay;
            o[ch] = std::uint8_t(std::clamp(int(val + 0.5f), 0, 255));
        }
    };
    const auto old_rows = [&](std::uint8_t* out, int ya, int yb) {
        for (int y = ya; y < yb; ++y)
            for (int x = 0; x < kW; ++x) {
                float d[3];
                dome_dir(x, y, d);
                sample(tap_of(vp, centre, d), out + 4 * (std::size_t(y) * kW + std::size_t(x)));
            }
    };
    static std::vector<Tap> table;   // B3NATIVE_ROOM_BAKE_TABLE: made at the first bake (the render thread's)
    if (bake_table && table.empty()) {
        float m[6][16];
        const float origin[3] = {0, 0, 0};
        for (int f = 0; f < 6; ++f) {
            float v[16], p[16];
            b3gfx::mat4_look(origin, dirs[f], ups[f], v);
            b3gfx::mat4_perspective_reverse_z(2.0f * std::atan(1.02f), 1.0f, 0.05f, p);
            b3gfx::mat4_mul(p, v, m[f]);
        }
        table.resize(std::size_t(kW) * kH);
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                float d[3];
                dome_dir(x, y, d);
                table[std::size_t(y) * kW + std::size_t(x)] = tap_of(m, origin, d);
            }
    }
    const auto new_rows = [&](std::uint8_t* out, int ya, int yb) {   // WP-8's: the table's taps, or the old way's
        if (!bake_table) return old_rows(out, ya, yb);
        for (int y = ya; y < yb; ++y)
            for (int x = 0; x < kW; ++x) {
                const std::size_t i = std::size_t(y) * kW + std::size_t(x);
                sample(table[i], out + 4 * i);
            }
    };
    std::vector<std::uint8_t> img(std::size_t(kW) * kH * 4, 255);
    const bool wp8 = bake_par >= 2 || bake_table;
    if (!wp8) {
        old_rows(img.data(), 0, kH);
    } else {
        const int nt = std::max(1, bake_par);
        std::vector<std::future<void>> parts;
        for (int k = 1; k < nt; ++k) {
            const int ya = kH * k / nt, yb = kH * (k + 1) / nt;
            try {
                parts.push_back(std::async(std::launch::async, [&new_rows, &img, ya, yb] { new_rows(img.data(), ya, yb); }));
            } catch (...) {   // (no thread: this one does those rows)
                new_rows(img.data(), ya, yb);
            }
        }
        new_rows(img.data(), 0, kH / nt);
        for (auto& f : parts) f.get();
    }
    const auto bake_t2 = std::chrono::steady_clock::now();
    std::size_t check_n = 0;
    int check_max = 0;
    if (wp8 && bake_check) {   // the old way's map: compared, and uploaded in its place
        std::vector<std::uint8_t> ref(img.size(), 255);
        old_rows(ref.data(), 0, kH);
        for (std::size_t i = 0; i < ref.size(); ++i)
            if (ref[i] != img[i]) {
                ++check_n;
                check_max = std::max(check_max, std::abs(int(ref[i]) - int(img[i])));
            }
        img.swap(ref);
    }
    const auto bake_t3 = std::chrono::steady_clock::now();
    dev.update_texture(sr.env, kW, kH, img.data());
    if (wp8 || bake_probe) {
        const auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        std::printf("[b3live] L60 WP-8 showroom env bake %llu: faces %.1f ms (6 draws read back), dome %.1f ms (PAR %d, TABLE %d), upload %.1f "
                    "ms; check: %s%zu bytes differ, max %d\n",
                    (unsigned long long)sr.env_bakes + 1, ms(bake_t0, bake_t1), ms(bake_t1, bake_t2), bake_par, bake_table ? 1 : 0,
                    ms(bake_t3, std::chrono::steady_clock::now()), wp8 && bake_check ? "" : "(off) ", check_n, check_max);
        std::fflush(stdout);
    }
    if (const char* dir = std::getenv("B3_ROOM_ENV_PNG")) b3asset::write_png_rgba(dir, kW, kH, img.data());
    ++sr.env_bakes;
    if (bake_cache) {   // kept for this centre
        if (sr.env_kept.size() >= 32) sr.env_kept.erase(sr.env_kept.begin());
        sr.env_kept.emplace_back(std::array<float, 3>{centre[0], centre[1], centre[2]}, std::move(img));
    }
}

// the CAR VIEWER's backgrounds (D-pad left steps through them; tools/native/car_viewer.h), RGB 0..1, given to the
// frame's clear (b3gfx scales it by the present scale's inverse, so it shows as given)
void car_viewer_background(int index, float clear[4]) {
    static const float kBg[15][3] = {{0, 0, 0},          {0.25f, 0.25f, 0.25f}, {0.5f, 0.5f, 0.5f},   {0.8f, 0.8f, 0.8f},
                                     {1, 1, 1},          {0.05f, 0.1f, 0.3f},   {0.35f, 0.6f, 0.9f},  {0.05f, 0.25f, 0.1f},
                                     {0.2f, 0.7f, 0.3f}, {0.35f, 0.05f, 0.05f}, {0.85f, 0.15f, 0.1f}, {0.4f, 0.15f, 0.55f},
                                     {0.95f, 0.5f, 0.1f}, {0.95f, 0.85f, 0.2f}, {0.1f, 0.5f, 0.5f}};
    const float* c = kBg[index >= 0 && index < 15 ? index : 0];
    for (int k = 0; k < 3; ++k) clear[k] = c[k];
    clear[3] = 1.0f;
}

void View::frontend_frame(b3gfx::Device& dev, const Frame& f, const std::vector<ModelHead>& heads,
                          const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, float aspect, int out_w, int out_h,
                          b3gfx::FrameParams& fp, std::vector<b3gfx::DrawItem>& out) {
    orbit_away[0] = orbit_away[1] = 0.0f;
    frontend_params(fp);
    hud_mirror = false;   // the front end is never mirrored
    frame_now = f.fx.now;   // traffic-popin (vehicle_draws' traffic_fade)
    fp.sun_sprites.clear();
    fp.blur = b3gfx::FrameParams::RadialBlur{};
    if (f.fe_car != 0 && f.cam.valid && show_frontend_car) {
        // CB3FrontEnd::Render draws the car (CB3World::RenderFrontEnd) before the menu pages' 2D [C asm 0x132FA4 per a
        // reading of it]: the race car path, the game camera (Hor+ at the output's aspect) gamemods1
        Showroom* sr = show_room && f.fe_viewer < 0 ? showroom(dev, f.route_size, f.route_units) : nullptr;
        if (!sr && !frontend_globals) {
            std::string w;
            if (!b3view::load_car_globals(dev, game, car_globals, &w)) std::fprintf(stderr, "cars: %s (slots 1-4 untextured)\n", w.c_str());
            frontend_globals = true;
        }
        const Vehicle* car = nullptr;
        for (const auto& v : f.vehicles) if (v.id == f.fe_car) car = &v;
        paint_fe_car = f.fe_car;   // the car on show takes its world slot's player's paint
        paint_fe_player = car && car->player >= 0 ? car->player : f.fe_player == 1 ? 1 : 0;
        if ((car_paint[0].on() || car_paint[1].on()) && paint_fe_logged != f.fe_player * 4 + paint_fe_player) {
            paint_fe_logged = f.fe_player * 4 + paint_fe_player;
            std::fprintf(stderr, "car paint: the front end's car (%s): player %d's paint\n",
                         car && car->player >= 0 ? "a player's car" : f.fe_player >= 0 ? "the car select's player" : "not the car select",
                         paint_fe_player + 1);
        }
        if (!sr) {   // menu1's frame: the car alone on black
            b3view::frame_params(sky, f.cam.m.r[3], f.cam.m.r[2], false, false, fp);
            frontend_params(fp);   // the game's frame model (half-intensity frame, doubled on present)
            game_view_proj(f.cam, aspect, fp.view_proj);
            car_frame(fp);
            if (f.fe_viewer >= 0) car_viewer_background(f.fe_viewer, fp.clear);
            if (std::getenv("B3_CARVIEWER_TRACE"))
                std::fprintf(stderr, "car viewer frame: fe_viewer %d clear %.2f %.2f %.2f\n", f.fe_viewer, double(fp.clear[0]), double(fp.clear[1]), double(fp.clear[2]));
            paint_frontend = true;   // carpaint
            vehicle_draws(dev, f.cam, f.vehicles, f.vehicles, heads, false, fp.eye, car_globals, out);
            paint_frontend = false;
        } else {
            // fe2: RenderFrontEnd's order [C matched 0x275EF0]: the environment's backdrop texture, sky, sun blob and
            // clouds; RenderAllBackdrops range 0; the car's floor reflection, the car
            b3view::CarGlobals globals = sr->globals;
            if (room_env && car && car->model >= 0 && std::size_t(car->model) < heads.size()) {
                // the env map around the car: BuildCustomCameraData(idx)'s centre, the car's box middle (+0xE80 /
                // +0xE90)
                Vehicle::Shadow box;
                static const bool garage_ahead = [] { const char* e = std::getenv("B3NATIVE_GARAGE_AHEAD"); return e && *e && *e != '0'; }();
                if (garage_ahead) garage_prefetch(dev, car_file(heads[std::size_t(car->model)]));
                if (const int file = car_file(heads[std::size_t(car->model)]); file >= 0 && file_shadow(car_bytes(cars[std::size_t(file)]), box)) {
                    float mid[3], c[3];
                    for (int k = 0; k < 3; ++k) mid[k] = 0.5f * (box.sup[k] + box.inf[k]);
                    for (int k = 0; k < 3; ++k) c[k] = mid[0] * car->main.r[0][k] + mid[1] * car->main.r[1][k] + mid[2] * car->main.r[2][k] + car->main.r[3][k];
                    const auto tb = std::chrono::steady_clock::now();
                    bake_room_env(dev, *sr, c);
                    pass_bake_ns += std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tb).count());
                }
                if (sr->env != b3gfx::kNone) {
                    globals.env_sky = sr->env;
                    globals.env_frame_units = true;
                    globals.sun_colour[3] = 0;   // the sun blob is in the baked map where the room lets it show
                }
            }
            b3view::frame_params(sr->sky, f.cam.m.r[3], f.cam.m.r[2], true, true, fp);
            game_view_proj(f.cam, aspect, fp.view_proj);
            std::memcpy(fp.sun_colour, globals.sun_colour, sizeof fp.sun_colour);
            out.insert(out.end(), sr->sky.items.begin(), sr->sky.items.end());
            for (int k : sr->range[0]) out.push_back(sr->hi.items[std::size_t(k)]);
            paint_frontend = true;   // the showroom's car (and its floor reflection) is player 1's
            if (room_reflection && car) {
                const std::vector<Vehicle> mirrored{floor_reflection(*car)};
                vehicle_draws(dev, f.cam, mirrored, mirrored, heads, false, fp.eye, globals, out);
            }
            vehicle_draws(dev, f.cam, f.vehicles, f.vehicles, heads, false, fp.eye, globals, out);
            paint_frontend = false;
            for (int g = 1; g < 3; ++g) for (int k : sr->range[g]) out.push_back(sr->hi.items[std::size_t(k)]);
            if (room_shadow && car && car->model >= 0 && std::size_t(car->model) < heads.size()) {
                Vehicle::Shadow s;
                s.ess = car->main;
                if (const int file = car_file(heads[std::size_t(car->model)]); file >= 0 && file_shadow(car_bytes(cars[std::size_t(file)]), s))
                    sr->fx.draw_frontend_shadow(dev, s, out);
            }
            if (show_sun && sr->sky.has_enviro) {   // RenderSunCorona (post_frame's sun part, the showroom's sun)
                const SunCam& c = f.sun;
                const float sa = c.valid && c.size[0] > 0 ? c.f200 * c.f20C * c.size[1] / c.size[0] : 0.0f;
                sr->sun.frame(fp, aspect, c.valid ? c.gm0 : 0, sa, f.sun_now);
                fp.sun_occlusion = sun_occlusion;
            }
        }
    }
    hud_carousel = f.carousel; hud_tick = f.tick;
    lag_relief_pass_ = true;   // hud_list's own build is a front-end 2D rebuild
    hud_list(dev, f.hud, textures, aspect, out, out_h, out_w, nullptr, fe_layout != 0);
    lag_relief_pass_ = false;
}

}  // namespace b3replay

namespace b3replay {

// FIELD OF VIEW / FOV CORRECTION applied to our view of the game's camera (the guest stays retail).
// docs/specs/settings-page.md. The view window's tangents scale by fov_scale.
std::uint32_t chase_target(const Camera& c, const std::vector<Vehicle>& vehicles, std::uint32_t car_id, float& best, float& best_rear) {
    constexpr float kChaseReach = 20.0f, kMinGap = 0.75f, kRearFraction = 0.85f, kSizeFraction = 0.4f;
    constexpr float kAxisSlope = 0.3f, kAxisMin = 1.5f, kDefaultRadius = 2.5f;
    best = -1.0f;
    best_rear = 0.0f;
    std::uint32_t id = 0;
    const float* eye = c.m.r[3];
    float at[3] = {c.m.r[2][0], c.m.r[2][1], c.m.r[2][2]};
    const float len = std::sqrt(at[0] * at[0] + at[1] * at[1] + at[2] * at[2]);
    if (!(len > 1e-6f)) return 0;
    for (float& a : at) a /= len;
    for (const Vehicle& v : vehicles) {
        if (v.kind != VehicleKind::kRaceCar || v.own_hidden || (car_id != 0 && v.id != car_id)) continue;
        const float rel[3] = {v.main.r[3][0] - eye[0], v.main.r[3][1] - eye[1], v.main.r[3][2] - eye[2]};
        const float along = rel[0] * at[0] + rel[1] * at[1] + rel[2] * at[2];
        if (!(along > 0.0f) || along > kChaseReach) continue;
        const float off[3] = {rel[0] - along * at[0], rel[1] - along * at[1], rel[2] - along * at[2]};
        const float axis = std::sqrt(off[0] * off[0] + off[1] * off[1] + off[2] * off[2]);
        if (axis > std::max(kAxisMin, kAxisSlope * along)) continue;
        const float radius = v.radius > 0.0f ? v.radius : kDefaultRadius;
        const float rear = along - kRearFraction * radius;
        if (rear < kMinGap) continue;
        if (best < 0.0f || along - kSizeFraction * radius < best) {
            best = along - kSizeFraction * radius;
            best_rear = rear;
            id = v.id;
        }
    }
    return id;
}

void View::apply_fov(Camera& c, const std::vector<Vehicle>& vehicles, std::uint32_t car_id) const {
    const float share = std::clamp(c.chase, 0.0f, 1.0f);
    const bool chase = (chase_distance != 1.0f || chase_height != 0.0f) && share > 0.0f;
    if (fov_scale != 1.0f && c.valid) {
        c.half_w *= fov_scale;
        c.half_h *= fov_scale;
    }
    const bool dolly = fov_scale != 1.0f && fov_correction && fov_scale > 0.0f;
    const bool any_offset = dolly || chase_distance != 1.0f || chase_height != 0.0f;
    if (!any_offset || !c.valid) return;
    constexpr float kClearance = 1.0f;
    float at[3] = {c.m.r[2][0], c.m.r[2][1], c.m.r[2][2]};
    const float len = std::sqrt(at[0] * at[0] + at[1] * at[1] + at[2] * at[2]);
    if (!(len > 1e-6f)) return;
    for (float& a : at) a /= len;
    float up[3] = {c.m.r[1][0], c.m.r[1][1], c.m.r[1][2]};
    const float ul = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    if (!(ul > 1e-6f)) return;
    for (float& u : up) u /= ul;
    // the weight (chase_clock; the header)
    ChaseEase& e = chase_ease;
    const bool easing = chase_clock >= 0.0;
    const double dt = easing && e.t >= 0.0 ? chase_clock - e.t : -1.0;
    // a jump in time (the first frame, a seek, a shot): no easing, the weight as the frame is; a cut
    const bool jump = e.t < 0.0 || !(dt >= -1.0 && dt <= 30.0);
    const float cosang = std::clamp(at[0] * e.at[0] + at[1] * e.at[1] + at[2] * e.at[2], -1.0f, 1.0f);
    const bool cut = !jump && std::acos(cosang) > 0.5235988f * float(std::max(1.0, dt));
    e.t = easing ? chase_clock : -1.0;
    for (int k = 0; k < 3; ++k) e.at[k] = at[k];
    float best = -1.0f, best_rear = 0.0f;
    static const bool any_car = [] { const char* v = std::getenv("B3_CHASE_ANY_CAR"); return v && *v == '1'; }();   // (checks)
    if (dolly || chase) chase_target(c, vehicles, any_car ? 0u : car_id, best, best_rear);
    const bool on = best >= 0.0f && (dolly || chase);
    if (!easing || jump) e.w = on ? 1.0f : 0.0f;
    else if (cut) e.w = 0.0f;   // a cut: no old offset carried over; a chased car's eases in from here
    else {
        const float step = float(std::max(0.0, dt) / kChaseEase);
        e.w = on ? std::min(1.0f, e.w + step) : std::max(0.0f, e.w - step);
    }
    if (on) {   // the full offsets for the chased car now
        float move = 0.0f;
        if (dolly) {
            move = best * (1.0f - 1.0f / fov_scale);
            if (move > 0.0f) move = std::min(move, std::max(0.0f, best_rear - kClearance));
        }
        float back = 0.0f;
        if (chase) {
            back = (best - move) * (chase_distance - 1.0f) * share;
            if (back < 0.0f) back = std::max(back, -std::max(0.0f, best_rear - move - kClearance));
        }
        e.move = move;
        e.back = back;
        e.up = chase ? chase_height * share : 0.0f;
        e.d = best;
    }
    const float w = e.w;
    if (!(w > 0.0f)) return;
    const float move = e.move * w, back = e.back * w, rise = e.up * w;
    for (int k = 0; k < 3; ++k) c.m.r[3][k] += at[k] * move;
    if (back == 0.0f && rise == 0.0f) return;
    const float d = e.d - move;    // the chased car's distance now
    float aim[3];                  // the point the camera looks at, d ahead
    for (int k = 0; k < 3; ++k) aim[k] = c.m.r[3][k] + at[k] * d;
    for (int k = 0; k < 3; ++k) c.m.r[3][k] += -at[k] * back + up[k] * rise;
    float to[3] = {aim[0] - c.m.r[3][0], aim[1] - c.m.r[3][1], aim[2] - c.m.r[3][2]};
    const float tl = std::sqrt(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
    if (!(tl > 1e-6f)) return;
    for (float& v : to) v /= tl;
    // the turn from `at` to `to` (Rodrigues), applied to the camera's three axes
    float axis[3] = {at[1] * to[2] - at[2] * to[1], at[2] * to[0] - at[0] * to[2], at[0] * to[1] - at[1] * to[0]};
    const float s = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
    const float cs = at[0] * to[0] + at[1] * to[1] + at[2] * to[2];
    if (!(s > 1e-6f)) return;
    for (float& v : axis) v /= s;
    for (int r = 0; r < 3; ++r) {
        float* v = c.m.r[r];
        const float kv[3] = {axis[1] * v[2] - axis[2] * v[1], axis[2] * v[0] - axis[0] * v[2], axis[0] * v[1] - axis[1] * v[0]};
        const float kd = axis[0] * v[0] + axis[1] * v[1] + axis[2] * v[2];
        for (int k = 0; k < 3; ++k) v[k] = v[k] * cs + kv[k] * s + axis[k] * kd * (1.0f - cs);
    }
}

}  // namespace b3replay

#include "view_resb.inc"
#include "view_gpu17.inc"   // B3_CAR_FRUSTUM, B3_TRACK_BFC: exact culls of what the PS2 never drew
#include "view_gpu20.inc"   // B3_PROP_FRUSTUM: the props beyond the frame not listed
