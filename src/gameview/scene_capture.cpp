// Scene capture for the native renderer (docs/native-renderer.md tools/render b3replay), backend-independent since pic1
// (include/b3gameview/gameview.h), with the guest memory (b3gv::Memory)
//   CB3Game frame fields 0x51BA80..0x51BAD0 (ticks per frame +0x2DA84 etc.) [C frame-rate.md]
//   gWorld 0x522660 [0, 0x60) (its CGtTimer)                                         [C retail literal 0x522660 in Draw__16CB3TrafficSystem]
//   graphics manager 0x665EC0 [0, 0x3C0): viewports +0x90 / +0x130 / +0x310, params +0x1D0 / +0x270, the open
//     viewport +0x3B0; and its four camera records +0x470 (0x230 each) [C OpenViewport 0x227360, DoUnitFrustumTesting]
//   each viewport's CGtCamera (+0x68): fov +0x4, quat +0x10
//   race cars: count gWorld+0x12AD1C, CB3RaceCar* [6] gWorld+0x12AD28 [C RenderRaceCars 0x199A20]
//     +0x101C[p] is set [C RenderVehicle 0x21E6F0 -> RenderDeformedObject 0x21F790]
//     vehicle data header [0, 0x70) (model fingerprint for the viewer), its raster tail [0xA0, 0xC8)
//   streamed track 0 gWorld+0x12A348 [0, 0x1CC)
//   split screen : streamed track 1 gWorld+0x12A514 the same way, player 2's (CB3World::Render(1))
//   split screen : player 2's camera manager's IsPlayerVisible inputs (0x4EE040 +
//     0x28E00 + 0xBB0, as player 1's below), and view 1's per-vehicle Draw results copied at CB3World::Render(1)'s
//     (on_world_render; the host record 'HSV1' at kHostView1Base, published at the next poll)
//   static track 0x64C990 [0, 0x10) and its data header [0, 0x60) (route fingerprint: file size +4, unit count +0x54)
//   traffic gWorld+0x4DE0: 254 CB3TrafficVehicle of 0x180 at +0x127D0
//     [0x120, 0x180) (wheel spin/steer, flags), vehicle data header [C/L Draw__16CB3TrafficSystem 0x3078F0]
//     and the per-race-car lists of traffic Draw walks [0x35C20, 0x36360), the player's race-car index
//     gWorld+0x12AD50+0x19AC (render6)                                               [L Draw 0x3078F0]
//   crashed vehicles: count 0x64517C, pointers gWorld+0x122A10
//   kRightAxis / kAtAxis 0x4B9D80 [0, 0x20) (the vehicle renderer's tilt axes) [C retail_data_names]
//   kXAxisVector / kYAxisVector 0x4C4950 [0, 0x20)
//   props : the prop manager 0x64A854 [0, 0x9C)
//   CB3PhysicsManager 0x55EF70: the prop-body and body-part masks +0xE9218 / +0xE9220, and each CB3PropPhysics in use
//     (+0xC3900 + 0x780 k) [0x200, 0x230) (+0x204 matrix pointer, +0x216, +0x220 its CB3Prop, +0x224 expiry time)
//   props on or off: D_0051BA88 -> +0x1B4 (the stage logic, CB3*Logic vtables [L names]) -> vtable slot 0xB8
//                                                                                    [C Render 0x2F99E0, Prepare 0x1B9F44, vtables in retail_data_names]
//   crash-mode game data (same version; readers detect it by its presence)
//     switch), player 1's camera manager CGtQuatPos gGame+0x29010 [C CB3GameData::Draw 0x14E8C0, Prepare 0x14F050]
//     and func_0021C010's inputs for the STATIC +0x28 barriers: D_00665E53, the view's race car +0x18EA, the stage
//     logic's vtable slots 0x98 / 0x9C / 0xAC with their code, logic +0x40 [C asm 0x21C010, 0x131E40, 0x1342F0]
//   animated track materials (same version; docs/native-renderer.md): the static track data's update list
//     (+0x10, s16[+0xE]) and each listed CB3TrackMaterial's [0x10, 0x20) [C CB3StaticTrack::Update 0x3329A0]
//   effects (version 3; docs/native-renderer.md docs/effects-survey.md -3.2), grab_effects below:
//     shadows (CB3ShadowMgr::RenderShadows 0x3033F0 -> RenderAmbientShadow 0x303170 -> CB3ShadowRenderer::
//     RenderAmbientVehicleShadow 0x303A40): race car +0x510 (ground normal xyz, distance w); traffic: the view's list
//     (s = gWorld+0x12AD50+0x19AC, count gWorld+0x4DE0+0x36350+s, indices +0x35C24+0xFE s), each one's EssentialParams
//     +0x60 (tv+0xD0) and its distance object (gWorld+0x4DE0+0x343F0)[tv+0x176] +0x18; crashed vehicles +0x1870 and
//     +0x13C0; per vehicle data its box +0xE80 / +0xE90 and wheel positions +0xBB0 + 0x40 k; krShadowDarkness
//     D_004E0FC0; the player camera manager's IsPlayerVisible inputs (0x4EE040+0x28E00: +0x9E0..+0xA10, +0xB80, and
//     the behaviour's +0x120 object +0xB88/+0xB8C)        [C drafts of 0x3033F0, 0x303170, 0x303A40, IsPlayerVisible 0x2E7340, GetTimeElapsed 0x373940]
//     skid marks (CB3TrailSystem at gEffectsManager 0x1D9D200 + 0x2600, rendered by func_002BD560 -> CB3TrailRenderer::
//     Render 0x2F3600): per type 0..4 the emitter list +0x13C0C + 0x208 t (count +0x200), each listed emitter [0, 0x14)
//     when a field other than its data pointers changed
//     + slot x 0x130: 16 x V4 point/time + 16 x 3 s8); mgaDefaultParams 0x49FFF0
//     (5 x 0x50) and the per-type VU params D_01E865E0
//   coronas (same version; readers detect them by their presence), grab_coronas below
//   post passes (same version; readers detect it by its presence), grab_post below: the bloom / blur choice inputs
//   HUD / 2D (same version; readers detect it by its presence)
//     and written here as the host-only region 0x40000000 (outside guest RAM) plus the rasters' guest bytes
//   u32 'TICK' (0x4B434954), u32 poll, u32 vblank, u32 run count, runs: { u32 address, u32 length, bytes[length] }
#include "b3live/core_mask.h"
#include "b3live/inproc.h"   // the record block handed over whole (B3NATIVE_FEED_HANDOVER)
#include "b3live/ring.h"
#include "b3live/game_waits.h"   // the joins' waits in the crash spans' game-thread meter (B3NATIVE_GAME_WAITS)
#include "b3live/memlog_quiet.h"   // DT-CUT2 #2: the race-on-screen flag (B3NATIVE_MEMLOG_QUIET)
#include "b3gameview/gameview.h"
#include "b3host/movie_pictures.h"   // b3r_share_movies
#include "b3host/movie_serial.h"
#include "grab_block.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#if defined(__vita__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#endif
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__vita__)
// vita/src/vita_loadarena.cpp, FEED-GAP's fallback: a user memblock of its own for a buffer the heap refuses; null: off
// or refused. The free returns 1 when the pointer was one of those blocks.
extern "C" void* b3vita_rec_ovf_alloc(std::size_t n) __attribute__((weak));
extern "C" int b3vita_rec_ovf_free(void* p) __attribute__((weak));
#endif

namespace {

b3gv::Host g_host;   // the adapter's callbacks (extra publishers)

// docs/native-renderer.md: view 1's per-vehicle results in a 2-player split screen. RenderTwoPlayer
// 0x276870 runs Render(0) then Render(1) [C B3WorldPS2.cpp matched]; CB3TrafficSystem::Draw(lePlayer) writes each
// listed traffic car's unit +0xCA, frustum +0xCB and camera-inside bit +0x17A and each crashed vehicle's +0x13BA /
// +0x13BB [L draft Draw__16CB3TrafficSystemFi]
constexpr std::uint32_t kHostView1Base = 0x41120000U;
std::vector<std::uint8_t> g_view1;   // the copy (header included); empty: none since the last poll

constexpr std::uint32_t kRamEnd = 0x02000000U;   // 32 MiB main RAM
constexpr std::uint32_t kPage = 0x1000U;
// the shadow's pages and every record / snapshot buffer's capacity (B3NATIVE_MEM_LOG's [B3SCENE] mem line)
std::atomic<std::size_t> g_shadow_pages{0}, g_bytes_cap{0};
// a device core dump: "[B3SCENE] out of memory" then abort in record_op via texture_grabs, the heap's arena at its 224
// MB reserve with 46 MB free in ~1800 holes, the largest 0.6-2 MB
std::atomic<std::uint64_t> g_grow_small{0}, g_grow_exact{0}, g_grow_ovf{0}, g_grow_ovf_live{0};

struct Scene {
    std::FILE* out = nullptr;
    // shadow image of what was written: page -> bytes + per-16-byte-block "written" bits
    struct Page { std::uint8_t bytes[kPage]; std::uint8_t valid[kPage / 16]; };
    // the pages in a flat two-level table (was a std::map<address, Page>): the address's top 10 bits pick a directory
    // of 1024 page pointers (4 MB of address space, made on first use)
    static constexpr std::uint32_t kDirs = 1024, kDirPages = 1024;
    Page** dir[kDirs] = {};
    Page* find(std::uint32_t a) const {
        Page* const* d = dir[a >> 22];
        return d ? d[(a >> 12) & (kDirPages - 1)] : nullptr;
    }
    Page& page(std::uint32_t a) {
        Page**& d = dir[a >> 22];
        if (d == nullptr) d = new Page*[kDirPages]();
        Page*& p = d[(a >> 12) & (kDirPages - 1)];
        if (p == nullptr) { p = new Page(); g_shadow_pages.fetch_add(1, std::memory_order_relaxed); }
        return *p;
    }
    // this poll's record, its 16-byte head first (written at the end of the poll) and then the body: written to the
    // file, hashed and handed over as one piece (the delta was copied into `key` behind a head before).
    struct Bytes {
        std::uint8_t* p = nullptr;
        std::size_t n = 0, cap = 0;
        // bytes kept in front of p in the same allocation (the record buffer's b3live::InprocRecord head with
        // B3NATIVE_FEED_HANDOVER, so the buffer is handed over whole); 0 elsewhere
        std::size_t front = 0;
        bool ovf = false;   // the block is a user memblock (b3vita_rec_ovf_alloc), not the heap's
        std::uint8_t* data() { return p; }
        const std::uint8_t* data() const { return p; }
        std::size_t size() const { return n; }
        void clear() { n = 0; }
        std::uint8_t* grow(std::size_t add) {
            if (n + add > cap) more(n + add);
            std::uint8_t* r = p + n;
            n += add;
            return r;
        }
        // the block's bytes (front + n) moved to a block of c + front bytes; false: refused (nothing changed)
        bool move_to(std::size_t c) {
            std::uint8_t* const base = p != nullptr ? p - front : nullptr;
            if (!ovf) {
                auto* q = static_cast<std::uint8_t*>(std::realloc(base, c + front));
                if (q == nullptr) return false;
                p = q + front;
                return true;
            }
            auto* q = static_cast<std::uint8_t*>(std::malloc(c + front));   // (a memblock's buffer: back to the heap when it can)
            if (q == nullptr) return false;
            std::memcpy(q, base, front + n);
            release_block(base);
            ovf = false;
            p = q + front;
            return true;
        }
        void release_block(std::uint8_t* base) {
#if defined(__vita__)
            if (ovf && b3vita_rec_ovf_free && b3vita_rec_ovf_free(base)) { g_grow_ovf_live.fetch_sub(1, std::memory_order_relaxed); return; }
#endif
            std::free(base);
        }
        void more(std::size_t want) {
            const std::size_t c = std::max<std::size_t>({want, cap * 2, std::size_t(1) << 16});
            std::size_t got = 0;
            if (move_to(c)) {
                got = c;
            } else {
                constexpr std::size_t kStep = std::size_t(1) << 16;
                const std::size_t small = (want + std::max(cap / 4, kStep) + kStep - 1) / kStep * kStep;
                if (small < c && move_to(small)) {
                    got = small;
                    g_grow_small.fetch_add(1, std::memory_order_relaxed);
                } else if (want < c && move_to(want)) {
                    got = want;
                    g_grow_exact.fetch_add(1, std::memory_order_relaxed);
                }
#if defined(__vita__)
                // a user memblock of its own (only a buffer with no head in front: a handed-over block is freed by the
                // queue with free(), so it stays the heap's)
                if (got == 0 && front == 0 && b3vita_rec_ovf_alloc) {
                    const std::size_t oc = std::max(small, want);
                    if (auto* q = static_cast<std::uint8_t*>(b3vita_rec_ovf_alloc(oc))) {
                        if (p != nullptr) {
                            std::memcpy(q, p, n);
                            release_block(p);
                        }
                        p = q;
                        ovf = true;
                        got = oc;
                        g_grow_ovf.fetch_add(1, std::memory_order_relaxed);
                        g_grow_ovf_live.fetch_add(1, std::memory_order_relaxed);
                    }
                }
#endif
                static std::atomic<bool> told{false};
                if (got != 0 && !told.exchange(true)) {
                    std::printf("[B3SCENE] MEMFIX-GROW: a record buffer of %zu KB could not double to %zu KB (the heap has no hole that "
                                "big); grown to %zu KB %s instead (the bytes unchanged; counted in the mem line)\n",
                                cap >> 10, c >> 10, got >> 10, ovf ? "in a user memblock" : "in the heap");
                    std::fflush(stdout);
                }
            }
            if (got == 0) { std::fprintf(stderr, "[B3SCENE] out of memory (%zu bytes; need %zu)\n", c, want); std::fflush(stderr); std::abort(); }
            g_bytes_cap.fetch_add(got - cap, std::memory_order_relaxed);
            cap = got;
        }
    };
    Bytes buf;                          // this poll's record: head (16) + body
    std::uint32_t runs = 0;
    std::uint64_t records = 0, bytes_written = 0;
    std::uint8_t (*read)(const void*, std::uint32_t) = nullptr;
    const void* memory = nullptr;
    // a const view of main RAM (checked by the adapter); null: the per-byte callback
    const std::uint8_t* ram = nullptr;
    std::uint32_t ram_size = 0;
    b3live::Mapping* live = nullptr;    // B3PORT_SCENE_LIVE: the live renderer's ring
    std::vector<std::uint8_t> key;      // keyframe body (live only)
    std::uint64_t live_dropped = 0;
    // B3PORT_RENDER: b3render.dll's C ABI
    struct Render {
        int (*want_key)() = nullptr;
        int (*submit)(std::uint32_t, const void*, std::size_t) = nullptr;
        int (*submit_at)(std::uint32_t, const void*, std::size_t, std::uint64_t) = nullptr;
        int (*close)(std::uint32_t) = nullptr;
        int (*perf_on)() = nullptr;   // B3_PERF_LOG's game-thread stages (b3r_perf_on / b3r_perf_add)
        void (*perf_add)(int, std::uint64_t) = nullptr;
        void (*game_poll)(std::uint32_t) = nullptr;   // the newest poll, from the game thread
        // optional; src/b3replay/live.h LiveFeed::direct_submit: the capture worker's record, decoded by this thread
        // into the feed's next tick when the renderer can take it so (else queued as submit_at)
        int (*submit_direct)(std::uint32_t, const void*, std::size_t, std::uint64_t) = nullptr;
    } render;
    bool inproc = false;
    std::uint64_t inproc_dropped = 0;
    // the game thread's cost of the handoff (body + b3r_submit), host steady clock only (never reaches the guest)
    std::uint64_t inproc_ns = 0, inproc_max_ns = 0, inproc_polls = 0, inproc_keys = 0;
    std::uint64_t hook_ns = 0, hook_max_ns = 0;   // the whole per-poll hook (guest reads + records), same clock
    std::uint64_t texture_grabs = 0;              // the HUD's rasters grabbed (hud_capture.cpp's report)
    // B3PORT_SCENE_TIMES=<csv> : per poll the whole hook's and the handoff's time and the record size, kept in memory
    // and written at the end (no I/O on the game thread meanwhile)
    struct Time { std::uint32_t poll, hook_ns, handover_ns, bytes; };
    std::vector<Time> times;
    bool time_polls = false;
    std::uint64_t last_handover_ns = 0;
    std::uint32_t inproc_max_poll = 0;
    // B3PORT_SCENE_HASH=1: a running FNV-1a 64 over exactly the bytes B3PORT_SCENE_OUT writes (the file header and
    // every record), whether or not a file is written: proves a change keeps the stream without an ~8 GB file
    bool hash_on = false;
    std::uint64_t hash = 0xCBF29CE484222325ULL, hash_bytes = 0;
    void hash_add(const void* p, std::size_t n) {
        const std::uint8_t* b = static_cast<const std::uint8_t*>(p);
        std::uint64_t h = hash;
        for (std::size_t k = 0; k < n; ++k) { h ^= b[k]; h *= 0x100000001B3ULL; }
        hash = h;
        hash_bytes += n;
    }
};

// loads B3PORT_RENDER and starts it with B3PORT_RENDER_ARGS. Aborts if it cannot (the run asked for it).
bool open_render(Scene::Render& r, const char* dll) {
#ifdef _WIN32
    const int wn = MultiByteToWideChar(CP_UTF8, 0, dll, -1, nullptr, 0);
    std::wstring w(wn > 0 ? std::size_t(wn) : 1, L'\0');
    if (wn > 0) MultiByteToWideChar(CP_UTF8, 0, dll, -1, w.data(), wn);
    {   // an absolute path: with the System32 search flag a relative one would be looked for in System32 only
        std::wstring full(32768, L'\0');
        const DWORD n = GetFullPathNameW(w.c_str(), DWORD(full.size()), full.data(), nullptr);
        if (n > 0 && n < full.size()) w.assign(full.c_str(), n);
    }
    // its dependencies are system DLLs only (SDL3 and the C++ runtime are static): from System32, never from the game
    // folder (dll1114: a stray version.dll there failed the load with 1114); 87: a Windows without the search flags
    HMODULE m = LoadLibraryExW(w.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (m == nullptr && GetLastError() == ERROR_INVALID_PARAMETER) m = LoadLibraryExW(w.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (m == nullptr) { std::fprintf(stderr, "[B3SCENE] B3PORT_RENDER: cannot load %s (%lu)\n", dll, GetLastError()); return false; }
    auto open = reinterpret_cast<int (*)(const char*)>(reinterpret_cast<void*>(GetProcAddress(m, "b3r_open")));
    r.want_key = reinterpret_cast<int (*)()>(reinterpret_cast<void*>(GetProcAddress(m, "b3r_want_key")));
    r.submit = reinterpret_cast<int (*)(std::uint32_t, const void*, std::size_t)>(reinterpret_cast<void*>(GetProcAddress(m, "b3r_submit")));
    r.close = reinterpret_cast<int (*)(std::uint32_t)>(reinterpret_cast<void*>(GetProcAddress(m, "b3r_close")));
    // the record with its schedule stamp (b3port_tick_stamp); a DLL without it gets b3r_submit
    r.submit_at = reinterpret_cast<int (*)(std::uint32_t, const void*, std::size_t, std::uint64_t)>(reinterpret_cast<void*>(GetProcAddress(m, "b3r_submit_at")));
    r.perf_on = reinterpret_cast<int (*)()>(reinterpret_cast<void*>(GetProcAddress(m, "b3r_perf_on")));
    r.perf_add = reinterpret_cast<void (*)(int, std::uint64_t)>(reinterpret_cast<void*>(GetProcAddress(m, "b3r_perf_add")));
    r.game_poll = reinterpret_cast<void (*)(std::uint32_t)>(reinterpret_cast<void*>(GetProcAddress(m, "b3r_game_poll")));
    r.submit_direct = reinterpret_cast<int (*)(std::uint32_t, const void*, std::size_t, std::uint64_t)>(reinterpret_cast<void*>(GetProcAddress(m, "b3r_submit_direct")));
    if (!open || !r.want_key || !r.submit || !r.close) { std::fprintf(stderr, "[B3SCENE] B3PORT_RENDER: %s lacks the b3r_ functions\n", dll); return false; }
    // the movie registries shared with the renderer (b3host/movie_pictures.h: one for both sides)
    if (auto share = reinterpret_cast<void (*)(void*, void*)>(reinterpret_cast<void*>(GetProcAddress(m, "b3r_share_movies"))))
        share(&b3host::movie_pictures(), &b3host::movie_serial_only());
    const char* args = std::getenv("B3PORT_RENDER_ARGS");
    if (open(args ? args : "") != 0) { std::fprintf(stderr, "[B3SCENE] B3PORT_RENDER: b3r_open failed\n"); return false; }
    std::fprintf(stderr, "[B3SCENE] in-process renderer %s\n", dll);
    return true;
#else
    // the same C ABI from libb3render.so (src/b3replay/inproc.cpp's ELF exports; the native backend on Linux)
    void* m = dlopen(dll, RTLD_NOW | RTLD_LOCAL);
    if (m == nullptr) { std::fprintf(stderr, "[B3SCENE] B3PORT_RENDER: cannot load %s (%s)\n", dll, dlerror()); return false; }
    auto open = reinterpret_cast<int (*)(const char*)>(dlsym(m, "b3r_open"));
    r.want_key = reinterpret_cast<int (*)()>(dlsym(m, "b3r_want_key"));
    r.submit = reinterpret_cast<int (*)(std::uint32_t, const void*, std::size_t)>(dlsym(m, "b3r_submit"));
    r.close = reinterpret_cast<int (*)(std::uint32_t)>(dlsym(m, "b3r_close"));
    r.submit_at = reinterpret_cast<int (*)(std::uint32_t, const void*, std::size_t, std::uint64_t)>(dlsym(m, "b3r_submit_at"));
    r.perf_on = reinterpret_cast<int (*)()>(dlsym(m, "b3r_perf_on"));
    r.perf_add = reinterpret_cast<void (*)(int, std::uint64_t)>(dlsym(m, "b3r_perf_add"));
    r.game_poll = reinterpret_cast<void (*)(std::uint32_t)>(dlsym(m, "b3r_game_poll"));
    r.submit_direct = reinterpret_cast<int (*)(std::uint32_t, const void*, std::size_t, std::uint64_t)>(dlsym(m, "b3r_submit_direct"));
    if (!open || !r.want_key || !r.submit || !r.close) { std::fprintf(stderr, "[B3SCENE] B3PORT_RENDER: %s lacks the b3r_ functions\n", dll); return false; }
    // the movie registries shared with the renderer (b3host/movie_pictures.h: one for both sides)
    if (auto share = reinterpret_cast<void (*)(void*, void*)>(dlsym(m, "b3r_share_movies"))) share(&b3host::movie_pictures(), &b3host::movie_serial_only());
    const char* args = std::getenv("B3PORT_RENDER_ARGS");
    if (open(args ? args : "") != 0) { std::fprintf(stderr, "[B3SCENE] B3PORT_RENDER: b3r_open failed\n"); return false; }
    std::fprintf(stderr, "[B3SCENE] in-process renderer %s\n", dll);
    return true;
#endif
}

// never destroyed. A static object is destroyed before an atexit handler registered while it was being built (or before
// it was built) runs, and finish_at_exit (atexit) still reads it at a normal exit (the game closed by Quit).
Scene& scene() {
    static Scene& s = *new Scene([] {
        Scene t;
        if (const char* path = std::getenv("B3PORT_SCENE_OUT"); path != nullptr && *path) {
            t.out = std::fopen(path, "wb");
            if (t.out == nullptr) {
                std::fprintf(stderr, "[B3SCENE] cannot write %s\n", path);
                std::fflush(stderr);
                std::abort();
            }
            static char buffer[1 << 20];
            std::setvbuf(t.out, buffer, _IOFBF, sizeof buffer);
            const char magic[8] = {'B', '3', 'S', 'C', 'E', 'N', 'E', 0};
            const std::uint32_t head[2] = {3U, 0U};   // version 3: props and effects (the record format is version 1's)
            std::fwrite(magic, 1, 8, t.out);
            std::fwrite(head, 4, 2, t.out);
            std::fprintf(stderr, "[B3SCENE] capturing to %s\n", path);
        }
        if (const char* name = std::getenv("B3PORT_SCENE_LIVE"); name != nullptr && *name) {
            static b3live::Mapping mapping;
            std::string why;
            if (!mapping.create(name, b3live::kDefaultCapacity, &why)) {
                std::fprintf(stderr, "[B3SCENE] live feed %s: %s\n", name, why.c_str());
                std::fflush(stderr);
                std::abort();
            }
            t.live = &mapping;
            std::fprintf(stderr, "[B3SCENE] live feed %s (%llu MB ring)\n", name,
                         static_cast<unsigned long long>(b3live::kDefaultCapacity >> 20));
        }
        if (const char* hp = std::getenv("B3PORT_SCENE_HASH"); hp != nullptr && *hp == '1') {
            t.hash_on = true;
            const char magic[8] = {'B', '3', 'S', 'C', 'E', 'N', 'E', 0};
            const std::uint32_t head[2] = {3U, 0U};
            t.hash_add(magic, 8);
            t.hash_add(head, 8);
            std::fprintf(stderr, "[B3SCENE] hashing the scene stream\n");
        }
        if (const char* tp = std::getenv("B3PORT_SCENE_TIMES"); tp != nullptr && *tp) { t.time_polls = true; t.times.reserve(1 << 18); }
        if (const char* dll = std::getenv("B3PORT_RENDER"); dll != nullptr && *dll) {
            if (!open_render(t.render, dll)) { std::fflush(stderr); std::abort(); }
            t.inproc = true;
        }
        return t;
    }());
    return s;
}

void put32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    const std::size_t n = b.size();
    b.resize(n + 4);
    std::memcpy(b.data() + n, &v, 4);
}

bool ram(std::uint32_t a, std::uint32_t n) { return a >= 0x00100000U && a < kRamEnd && n <= kRamEnd - a; }

// CAPHOOK FASTALL (B3PORT_SCENE_FASTALL=1, default 0; read at the first poll): CAP-CPU's FastGrab for every grab the
// game thread makes in a deferred poll, not only the traffic / props walks.
int g_fastall = 0;
std::atomic<bool> g_fa_on{false};
const std::uint8_t* g_fa_ram = nullptr;
std::uintptr_t g_fa_lo = 0;
constexpr std::uintptr_t kFaSpan = 256 * 1024;
std::uint64_t g_fa_calls = 0, g_fa_wrong = 0;
// CAPHOOK FASTALL_HELPER (B3PORT_SCENE_FASTALL_HELPER=1 with FASTALL, default 0; not with CAP-SPLIT / CAP-MORE): the
// capture helper's (coronas + contact effects) small grabs on a fast path too
int g_fah = 0;
std::atomic<bool> g_fah_on{false};
std::atomic<std::uintptr_t> g_fah_lo{0};
// CAPHOOK MIRROR_BITS (B3PORT_SCENE_MIRROR_BITS=1, default 0; read at the first poll): the mirror's blocks also as one
// bit per 16-byte block of RAM (256 KB)
int g_mirror_bits = 0;
inline std::uintptr_t fa_sp() {
#if defined(__arm__)
    std::uintptr_t sp;
    asm volatile("mov %0, sp" : "=r"(sp));
    return sp;
#else
    volatile char probe = 0;
    return reinterpret_cast<std::uintptr_t>(&probe);
#endif
}

std::uint32_t u32(std::uint32_t a) {
    if (g_fa_on.load(std::memory_order_relaxed)) {   // CAPHOOK FASTALL
        if (!ram(a, 4)) return 0;
        std::uint32_t v;
        std::memcpy(&v, g_fa_ram + a, 4);
        return v;
    }
    Scene& s = scene();
    if (!ram(a, 4)) return 0;
    std::uint32_t v = 0;
    if (s.ram) { std::memcpy(&v, s.ram + a, 4); return v; }   // (little-endian host, as the guest)
    for (std::uint32_t k = 0; k < 4; ++k) v |= std::uint32_t(s.read(s.memory, a + k)) << (8 * k);
    return v;
}
std::uint8_t u8(std::uint32_t a) {
    if (g_fa_on.load(std::memory_order_relaxed)) return ram(a, 1) ? g_fa_ram[a] : 0;   // CAPHOOK FASTALL
    Scene& s = scene();
    return ram(a, 1) ? (s.ram ? s.ram[a] : s.read(s.memory, a)) : 0; }
std::uint16_t u16(std::uint32_t a) { return std::uint16_t(u8(a) | (u8(a + 1) << 8)); }

// capc: byte compares for the diff and the large-range chunks. The Vita: NEON 64 bytes a step with the next lines
// prefetched (newlib's memcmp is a word loop that waits on every miss); the same answers as memcmp == 0.
inline bool same16(const std::uint8_t* a, const std::uint8_t* b) {
#if defined(__vita__) && defined(__ARM_NEON)
    const uint8x16_t x = veorq_u8(vld1q_u8(a), vld1q_u8(b));
    const uint32x2_t y = vorr_u32(vget_low_u32(vreinterpretq_u32_u8(x)), vget_high_u32(vreinterpretq_u32_u8(x)));
    return (vget_lane_u32(y, 0) | vget_lane_u32(y, 1)) == 0;
#else
    return std::memcmp(a, b, 16) == 0;
#endif
}
// B3NATIVE_CAPTURE_PF=<bytes> (set at the first poll; default 512 in native builds, 0 elsewhere)
std::uint32_t g_capture_pf = 0;
inline bool chunk_same(const std::uint8_t* a, const std::uint8_t* b, std::uint32_t n) {
#if defined(__vita__) && defined(__ARM_NEON)
    std::uint32_t k = 0;
    const std::uint32_t pf = g_capture_pf;
    for (; k + 64 <= n; k += 64) {
        if (pf != 0) {
            __builtin_prefetch(a + k + pf);
            __builtin_prefetch(a + k + pf + 32);
            __builtin_prefetch(b + k + pf);
            __builtin_prefetch(b + k + pf + 32);
        } else {
            __builtin_prefetch(a + k + 256);
            __builtin_prefetch(b + k + 256);
        }
        uint8x16_t x = veorq_u8(vld1q_u8(a + k), vld1q_u8(b + k));
        x = vorrq_u8(x, veorq_u8(vld1q_u8(a + k + 16), vld1q_u8(b + k + 16)));
        x = vorrq_u8(x, veorq_u8(vld1q_u8(a + k + 32), vld1q_u8(b + k + 32)));
        x = vorrq_u8(x, veorq_u8(vld1q_u8(a + k + 48), vld1q_u8(b + k + 48)));
        const uint32x2_t y = vorr_u32(vget_low_u32(vreinterpretq_u32_u8(x)), vget_high_u32(vreinterpretq_u32_u8(x)));
        if ((vget_lane_u32(y, 0) | vget_lane_u32(y, 1)) != 0) return false;
    }
    for (; k + 16 <= n; k += 16)
        if (!same16(a + k, b + k)) return false;
    return k == n || std::memcmp(a + k, b + k, n - k) == 0;
#else
    return std::memcmp(a, b, n) == 0;
#endif
}

// The diff (the shadow's side of grab): the 16-byte blocks of [lo, hi) whose bytes (src[0] is address lo) differ from
// the shadow, or were never written, appended to the record as runs, and the shadow updated.
void diff_append(Scene& s, std::uint32_t lo, std::uint32_t hi, const std::uint8_t* src) {
    std::uint32_t run_len = 0;
    std::size_t run_at = 0;
    auto close = [&]() {
        if (run_len == 0) return;
        std::memcpy(s.buf.data() + run_at + 4, &run_len, 4);
        ++s.runs;
        run_len = 0;
    };
    std::uint32_t retry_at = 0;
    for (std::uint32_t b = lo; b < hi;) {
        const std::uint32_t base = b & ~(kPage - 1);
        Scene::Page& pg = s.page(base);
        const std::uint32_t end = hi - base < kPage ? hi - base : kPage;   // this page's part: offsets [off, end)
        for (std::uint32_t off = b - base; off < end;) {
            const std::uint32_t at = base + off;
            const std::uint8_t* now = src + (at - lo);
            // an unchanged, already captured stretch (up to 256 bytes, within the page) skipped with one memcmp instead
            // of block by block: what the block loop would do there (nothing but close the run)
            if (at >= retry_at) {
                const std::uint32_t span = std::min<std::uint32_t>(256u, end - off);
                if (span >= 64u) {
                    if (std::memchr(pg.valid + off / 16, 0, span / 16) == nullptr && chunk_same(pg.bytes + off, now, span)) {
                        close();
                        off += span;
                        continue;
                    }
                    retry_at = at + 256u;
                }
            }
            if (pg.valid[off / 16] && same16(pg.bytes + off, now)) {
                close();
                off += 16;
                continue;
            }
            std::memcpy(pg.bytes + off, now, 16);
            pg.valid[off / 16] = 1;
            if (run_len == 0) {   // (within one grab a run is open only while the blocks before were all written)
                run_at = s.buf.size();
                std::uint8_t* h = s.buf.grow(8);
                std::memcpy(h, &at, 4);
                std::memset(h + 4, 0, 4);
            }
            std::memcpy(s.buf.grow(16), now, 16);
            run_len += 16;
            off += 16;
        }
        b = base + end;
    }
    close();
}

// ---- the deferred capture (header comment) ----
constexpr std::uint32_t kOpGrab = 1, kOpCond = 2, kOpSplice = 3;   // (kOpSplice, the snapshot's ops2 go here)
// {kOpGrabRef, address, length, index}: a grab whose bytes are in the snapshot's refs[index] (a host buffer never
// written again, from its offset) instead of after the head (b3scene_grab_host_ref: the movie picture)
constexpr std::uint32_t kOpGrabRef = 4;
// a conditional op's knowledge on the game side: the mirror proves the raster unchanged (only handed over with
// B3PORT_SCENE_DEFER_CHECK), proves it changed, or cannot tell
constexpr std::uint32_t kKnowNot = 0, kKnowSame = 1, kKnowDiff = 2;
// The two tests of the shadow on the game side, each a list of byte ranges from an address: 0, the HUD raster (b3scene_
// texture)
struct CondTest { std::uint32_t n, r[3][2]; };
constexpr CondTest kCondTest[2] = {{3, {{0x0CU, 0x1CU}, {0x90U, 0x10U}, {0xA8U, 0x20U}}}, {2, {{0x0U, 0x8U}, {0x10U, 0x4U}, {0U, 0U}}}};
constexpr std::uint32_t kCondTexture = 0, kCondEmitter = 1;

struct Snap {   // one poll's reads: the op list, and what its record's head and handoff need
    Scene::Bytes ops;
    // kOpGrabRef's buffers (held until the worker has made the record) and offsets
    std::vector<std::pair<std::shared_ptr<const std::vector<std::uint8_t>>, std::uint32_t>> refs;
    Scene::Bytes ops2;   // the capture helper's ops (coronas + contact effects), spliced in at ops' kOpSplice
    // B3NATIVE_CAPTURE_SPLIT 1: the second helper's ops (contact effects; ops2 then holds the coronas'), spliced in
    // right after ops2 at the same kOpSplice (today's order); empty with the switch off
    Scene::Bytes ops3;
    // B3NATIVE_CAPTURE_LATE_JOIN: the helper's run number for this poll's ops2 (the worker waits for it at the splice);
    // 0: ops2 complete when the snapshot is handed over (the helper joined in the poll)
    std::uint64_t helper_go = 0;
    // B3NATIVE_CAPTURE_SPLIT_DEFER 1: CAP-SPLIT's second helper's run number for this poll's ops3 (the worker waits for
    // it at the splice too); 0: ops3 complete when the snapshot is handed over
    std::uint64_t helper2_go = 0;
    // B3NATIVE_CAPTURE_MORE 1|2: the third helper's ops for the traffic vehicles, the props and the skid marks, each
    // spliced in at its own kOpSplice (h[1] 1 / 2 / 3: where those sections' ops were), and its run number
    Scene::Bytes ops4[3];
    std::uint64_t helper3_go = 0;
    std::uint32_t poll = 0, vblank = 0;
    std::uint64_t stamp = 0, hook_ns = 0;
};
// The game side's copy of the shadow at the raster tests' bytes: per 16-byte block the bytes it knows (mask) and those
// bytes, exactly the shadow's (the shadow's block is valid wherever a mask bit is set).
struct MirrorBlock { std::uint8_t bytes[16] = {}; std::uint16_t known = 0; };
struct Defer {
    bool decided = false, on = false, check = false;
    std::thread worker;
    std::mutex mu;
    std::condition_variable cv_full, cv_free;
    std::deque<Snap*> full, free;
    bool stop = false, busy = false, waiting = false;   // (waiting: the worker sleeps on cv_full)
    bool waiting_free = false;   // the game thread sleeps on cv_free
    bool wake = true;      // the game thread wakes a sleeping worker (0: the worker naps and looks, no wake-up call)
    int snaps = 4, snap_max = 4;   // snapshots made, and the most before the game thread waits
    Snap* rec = nullptr;   // game thread: the poll being recorded (null: synchronous capture)
    int cond = 0;          // game thread: inside a conditional op (kKnowDiff: its grabs are certain; 1: uncertain)
    bool after_splice = false;   // game thread, the helper's splice written and its ops not yet in the mirror
    std::unordered_map<std::uint32_t, MirrorBlock> mirror;   // block address -> the known bytes
    std::vector<std::uint64_t> mirror_pages;                 // one bit per 4 KB page of RAM with a mirrored block
    std::vector<std::uint64_t> mirror_blocks;                // CAPHOOK MIRROR_BITS: one bit per 16-byte block ever mirrored
    // game thread
    std::uint64_t polls = 0, op_bytes = 0, op_max = 0, waits = 0, wait_ns = 0, rec_same = 0, rec_diff = 0, rec_not = 0;
    std::uint64_t not_kind[2] = {0, 0}, diff_kind[2] = {0, 0}, phase_bytes[8] = {}, hand_poll_ns = 0, hand_push_ns = 0;
    std::size_t phase_at = 0;   // (B3PORT_SCENE_PHASES: the bytes copied per phase)
    // the large ranges' last copies (record_big): range -> its bytes when last handed over (or found equal) and the
    // poll
    struct Last { std::vector<std::uint8_t> bytes; std::uint64_t seq = 0; };
    std::unordered_map<std::uint32_t, Last> last;
    // the same for the ranges grabbed by reference (record_ref): the buffer last handed over is the copy
    struct LastRef { std::shared_ptr<const std::vector<std::uint8_t>> buf; std::uint64_t seq = 0; };
    std::unordered_map<std::uint32_t, LastRef> last_ref;
    std::uint64_t ref_ops = 0, ref_bytes = 0;   // kOpGrabRef ops and their bytes (not copied)
    std::uint64_t seq = 0;   // game thread: deferred polls so far (this poll's number among them, from 1)
    std::uint64_t big_bytes = 0, big_sent = 0;   // bytes of the large ranges, and of their chunks handed over
    // B3PORT_SCENE_BIG=1: per large range (by address) the polls, bytes and bytes handed over (printed at the end)
    struct BigStat { std::uint32_t len = 0; std::uint64_t polls = 0, bytes = 0, sent = 0; };
    std::unordered_map<std::uint32_t, BigStat> big_stat;
    bool big_on = [] { const char* e = std::getenv("B3PORT_SCENE_BIG"); return e && *e == '1'; }();
    // worker (read after it has stopped, or atomically)
    std::atomic<std::uint64_t> work_ns{0}, work_max_ns{0}, worked{0};
    std::uint64_t mismatches = 0, first_mismatch_poll = 0;
};
Defer& defer() {
    static Defer& d = *new Defer;   // never destroyed (as scene(): an exit without finish leaves the thread alone)
    return d;
}

// ---- the capture helper (B3NATIVE_CAPTURE_HELPER; default on in native builds, off elsewhere) ----
// The deferred capture's game-thread side (4-7 ms a poll on the Vita, a third of the race step, most of its growth in
// heavy stretches) spends most of its time reading the effect pools
//    covers to the guest's bytes, the same value whenever it is applied
//    between the splice and the join), so the helper only lists its ops' ranges and the game thread applies them at the
//    join, before the HUD's tests read the mirror;
//    is "poisoned" from then on: handed over whole on both sides (a superset of the changed chunks gives the worker's
//    diff the same output: an unchanged chunk equals the shadow and closes a run as its blocks would). Until the second
//    thread first sees it only one map has held it, so that map's copy equals the shadow there.
struct Helper {
    bool on = false;
    std::thread th;
    std::mutex mu;
    std::condition_variable cv_go, cv_done;
    std::uint64_t go = 0, done = 0;
    bool stop = false;
    Scene::Bytes* out = nullptr;                                   // the poll's ops2
    std::vector<std::uint32_t> ranges;                             // (lo, hi) of each op recorded: the mirror at the join
    std::unordered_map<std::uint32_t, Defer::Last> last;           // its large ranges' last copies
    std::unordered_map<std::uint32_t, Defer::BigStat> big_stat;    // (B3PORT_SCENE_BIG)
    std::uint64_t big_bytes = 0, big_sent = 0;                     // merged into Defer's at each join
    // its mirror effects in op order, triples (lo, hi, mode): mode 0 a grab, 1 a grab inside a conditional op's body
    // (the mirror forgets those blocks), 2 a conditional's tested bytes (lo = at, hi = kind: set as known)
    std::vector<std::uint32_t> ranges3;
    std::vector<std::uint64_t> desc;
    Snap* snap3 = nullptr;
    std::mutex key_mu;                                             // the two maps' new keys and the poisoned set
    std::unordered_set<std::uint32_t> poison;
    std::uint64_t collisions = 0;
    // stats: the helper's time, the game thread's waits at the join (count, time), polls
    std::atomic<std::uint64_t> work_ns{0};
    std::uint64_t waits = 0, wait_ns = 0, polls = 0;
    // B3NATIVE_CAPTURE_LATE_JOIN: the game thread joins the helper at the next poll's start (or the end), not before
    // the HUD section; `pending` is the snapshot whose ops2 the helper writes (null: none to join)
    bool late = false;
    Snap* pending = nullptr;
    // B3NATIVE_CAPTURE_JOIN_DEFER: joined at the poll's end (after the HUD section and the handoff), still inside the
    // poll (see on_poll)
    bool defer_join = false;
    std::uint64_t downgraded = 0;   // game thread: tests the mirror called changed between the splice and the join
    std::atomic<std::uint64_t> worker_waits{0}, worker_wait_ns{0};   // the capture worker at a splice before the helper was done
};
Helper& helper() {
    static Helper& h = *new Helper;
    return h;
}
// B3NATIVE_CAPTURE_SPLIT=1, default 0: a second helper thread takes the contact effects, the first keeps the coronas
//    this poll's bytes: the same mirror whichever order);
//    thread's map is poisoned (handed over whole from then on), as WP-G's two maps;
//    without a RAM view: never on a helper; trim_on / the CHECK switches are magic statics, set once).
Helper& helper2() {
    static Helper& h = *new Helper;
    return h;
}
bool g_split = false;   // CAP-SPLIT on (set at the first poll)
// B3NATIVE_CAPTURE_MORE=1|2, default 0: a third helper thread records those three sections while the game thread
// records the others
Helper& helper3() {
    static Helper& h = *new Helper;
    return h;
}
int g_more = 0;
bool g_more_poll = false;   // CAP-MORE in this poll (the helper running)
std::uint64_t g_more_checked = 0, g_more_differ = 0, g_more_first_differ = 0;
// the capture worker at a snapshot's splice: until the helper has finished run `go`; CRASH-STEP
// (B3NATIVE_CAPTURE_SPLIT_DEFER): also CAP-SPLIT's second helper
void helper_wait(std::uint64_t go, Helper& h = helper()) {
    std::unique_lock<std::mutex> l(h.mu);
    if (h.done >= go) return;
    const std::uint64_t t0 = b3live::now_ns();
    h.cv_done.wait(l, [&] { return h.done >= go; });
    h.worker_waits.fetch_add(1, std::memory_order_relaxed);
    h.worker_wait_ns.fetch_add(b3live::now_ns() - t0, std::memory_order_relaxed);
}
thread_local bool t_helper = false;   // on the helper thread
thread_local Helper* t_self = nullptr;   // on a helper thread, that helper (its ops, ranges, map, counters)
thread_local bool t_worker = false;   // on the capture worker (worker_main)
thread_local bool t_cond = false;   // on the third helper, inside a conditional op's body
thread_local std::vector<std::uint64_t>* t_desc = nullptr;   // CAP-MORE =2: grab calls listed here
thread_local bool t_dry = false;   // CAP-MORE =2: the game thread's dry walk (listed only, nothing recorded)
inline std::uint64_t fnv64(const std::uint8_t* p, std::size_t n) {
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t k = 0; k < n; ++k) h = (h ^ p[k]) * 1099511628211ull;
    return h;
}
// the record may be decoded by this thread (Render::submit_direct): the capture worker with no other snapshot waiting
// for it (a decode here then delays no queued poll; with one waiting the record goes through the queue)
bool direct_here() {
    if (!t_worker) return false;
    Defer& d = defer();
    std::lock_guard<std::mutex> l(d.mu);
    return d.full.empty();
}
// The large range at `lo`'s last copy in this thread's map (null: poisoned, hand it over whole).
Defer::Last* last_entry(Defer& d, std::uint32_t lo) {
    Helper& h = helper();
    if (!h.on) return &d.last[lo];
    auto& mine = t_helper ? t_self->last : d.last;
    // the other threads' maps (the second helper's too)
    std::unordered_map<std::uint32_t, Defer::Last>* const maps[4] = {&d.last, &h.last, g_split ? &helper2().last : nullptr,
                                                                     g_more ? &helper3().last : nullptr};
    std::lock_guard<std::mutex> l(h.key_mu);
    if (!h.poison.empty() && h.poison.count(lo) != 0) return nullptr;
    if (const auto it = mine.find(lo); it != mine.end()) return &it->second;
    for (auto* const other : maps)
        if (other != nullptr && other != &mine && other->count(lo) != 0) {
            h.poison.insert(lo);
            ++h.collisions;
            return nullptr;
        }
    return &mine[lo];   // (inserted under the lock: the other threads only look up this map under it)
}

// B3NATIVE_MEM_LOG=<seconds> (Vita default 5; elsewhere 0, off): every so many wall seconds the capture's heap parts,
// from the game thread
b3live::memlog_quiet::Side g_memq{"[B3SCENE]"};
void mem_log(const Defer& d) {
    static const double every = [] {
        const char* e = std::getenv("B3NATIVE_MEM_LOG");
#if defined(__vita__)
        return e && *e ? std::atof(e) : 5.0;
#else
        return e && *e ? std::atof(e) : 0.0;
#endif
    }();
    static std::uint64_t next = 0;
    if (every <= 0) return;
    const int mqm = b3live::memlog_quiet::mode();
    const std::uint64_t now = b3live::now_ns();
    if (now < next) {
        // DT-CUT2 #2 (=1): the race's deferred line at once when it is off the screen (the timer untouched)
        if (!(mqm == 1 && g_memq.deferred && !b3live::memlog_quiet::race_on())) return;
    } else {
        next = now + std::uint64_t(every * 1e9);
        if (mqm != 0) g_memq.banner();
        if (mqm == 1 && g_memq.skip()) return;   // DT-CUT2 #2: a race on screen
    }
    if (mqm == 1 && g_memq.take_deferred()) g_memq.deferred_line();
    if (mqm == 2) g_memq.begin();   // DT-CUT2 #2 =2: timed when a race is on screen
    std::size_t last = 0;
    for (const auto& kv : d.last) last += kv.second.bytes.capacity();
    const double M = 1.0 / 1048576.0;
    std::printf("[B3SCENE] mem: shadow %.1f MB (%zu pages), record buffers %.1f, snapshots %d, mirror %.1f (%zu blocks), large ranges %.1f; "
                "grow (MEMFIX-GROW): smaller %llu, exact %llu, memblock %llu (%llu live)\n",
                double(g_shadow_pages.load(std::memory_order_relaxed) * sizeof(Scene::Page)) * M, g_shadow_pages.load(std::memory_order_relaxed),
                double(g_bytes_cap.load(std::memory_order_relaxed)) * M, d.snaps, double(d.mirror.size() * 48) * M, d.mirror.size(), double(last) * M,
                (unsigned long long)g_grow_small.load(std::memory_order_relaxed), (unsigned long long)g_grow_exact.load(std::memory_order_relaxed),
                (unsigned long long)g_grow_ovf.load(std::memory_order_relaxed), (unsigned long long)g_grow_ovf_live.load(std::memory_order_relaxed));
    std::fflush(stdout);
    if (mqm == 2) g_memq.end();   // DT-CUT2 #2 =2
}

// A grab's effect on the mirror (record_op's second half): each mirrored 16-byte block of [lo, hi) set to the bytes
// (src[0] at lo) or, inside an uncertain conditional op, forgotten. also applied at the join for the helper's ops.
void mirror_after_op(std::uint32_t lo, std::uint32_t hi, const std::uint8_t* src) {
    Defer& d = defer();
    if (lo >= kRamEnd || d.mirror.empty()) return;
    for (std::uint32_t pg = lo >> 12; pg <= (hi - 1) >> 12; ++pg) {
        if (((d.mirror_pages[pg >> 6] >> (pg & 63U)) & 1U) == 0) continue;
        const std::uint32_t b0 = std::max(lo, pg << 12), b1 = std::min(hi, (pg + 1) << 12);
        const bool bits = g_mirror_bits != 0 && !d.mirror_blocks.empty();   // CAPHOOK MIRROR_BITS
        for (std::uint32_t b = b0; b < b1; b += 16) {
            if (bits && ((d.mirror_blocks[b >> 10] >> ((b >> 4) & 63U)) & 1U) == 0) continue;   // (never mirrored: no entry)
            const auto it = d.mirror.find(b);
            if (it == d.mirror.end()) continue;
            if (d.cond != 0 && d.cond != int(kKnowDiff)) { it->second.known = 0; continue; }
            std::memcpy(it->second.bytes, src + (b - lo), 16);
            it->second.known = 0xFFFFU;
        }
    }
}

void record_op(Scene::Bytes& ops, std::uint32_t lo, std::uint32_t hi, const std::uint8_t* src) {
    const std::uint32_t len = hi - lo;
    std::uint8_t* p = ops.grow(16 + std::size_t(len));
    const std::uint32_t h[4] = {kOpGrab, lo, len, 0};
    std::memcpy(p, h, 16);
    std::memcpy(p + 16, src, len);
    if (t_helper) {   // the game thread applies it to the mirror at the join
        Helper& hp = *t_self;
        if (&hp == &helper3()) {   // in op order, with the conditional body's mark
            hp.ranges3.push_back(lo);
            hp.ranges3.push_back(hi);
            hp.ranges3.push_back(t_cond ? 1U : 0U);
            return;
        }
        hp.ranges.push_back(lo);
        hp.ranges.push_back(hi);
        return;
    }
    mirror_after_op(lo, hi, src);
}

// A grab into the snapshot. Large ranges (the effect pools, the HUD's and movies' host records: most of the bytes, most
// of them unchanged) are compared with their copy from the last poll that grabbed the same range
void record(Scene::Bytes& ops, std::uint32_t lo, std::uint32_t hi, const std::uint8_t* src) {
    constexpr std::uint32_t kBig = 1024, kChunk = 1024;
    Defer& d = defer();
    const std::uint32_t len = hi - lo;
    if (len < kBig || (!t_helper && d.cond != 0) || (t_helper && t_cond)) { record_op(ops, lo, hi, src); return; }   // (a helper's conditional body)
    Helper& hp = t_helper ? *t_self : helper();   // (this helper's counters; hp used only on a helper)
    std::uint64_t& big_bytes = t_helper ? hp.big_bytes : d.big_bytes;
    std::uint64_t& big_sent = t_helper ? hp.big_sent : d.big_sent;
    big_bytes += len;
    struct StatAdd {   // (B3PORT_SCENE_BIG)
        bool on; std::unordered_map<std::uint32_t, Defer::BigStat>& map; const std::uint64_t& sent; std::uint32_t lo, len; std::uint64_t sent0;
        ~StatAdd() { if (!on) return; Defer::BigStat& b = map[lo]; b.len = len; ++b.polls; b.bytes += len; b.sent += sent - sent0; }
    } stat_add{d.big_on, t_helper ? hp.big_stat : d.big_stat, big_sent, lo, len, big_sent};
    Defer::Last* const ep = last_entry(d, lo);   // (by address: a new length starts afresh)
    if (ep == nullptr) {   // poisoned
        big_sent += len;
        record_op(ops, lo, hi, src);
        return;
    }
    Defer::Last& e = *ep;
    if (e.bytes.size() != len || e.seq + 1 < d.seq) {   // no copy of the last poll's: all of it
        e.bytes.assign(src, src + len);
        e.seq = d.seq;
        big_sent += len;
        record_op(ops, lo, hi, src);
        return;
    }
    e.seq = d.seq;
    std::uint32_t from = 0;   // the open stretch of changed chunks [from, k)
    bool open = false;
    for (std::uint32_t k = 0; k < len; k += kChunk) {
        const std::uint32_t n = std::min(kChunk, len - k);
        if (chunk_same(e.bytes.data() + k, src + k, n)) {
            if (open) {
                record_op(ops, lo + from, lo + k, src + from);
                big_sent += k - from;
                open = false;
            }
            continue;
        }
        std::memcpy(e.bytes.data() + k, src + k, n);
        if (!open) { from = k; open = true; }
    }
    if (open) {
        record_op(ops, lo + from, hi, src + from);
        big_sent += len - from;
    }
}

// record() for a host buffer that is never written again. The same decisions and the same ops in the same place as
// record() (hence the same record, byte for byte), with two copies fewer
void record_ref(Snap& r, std::uint32_t lo, std::uint32_t len, const std::shared_ptr<const std::vector<std::uint8_t>>& buf) {
    constexpr std::uint32_t kChunk = 1024;
    Defer& d = defer();
    const std::uint8_t* const src = buf->data();
    d.big_bytes += len;
    struct StatAdd {   // (B3PORT_SCENE_BIG, as record())
        bool on; std::unordered_map<std::uint32_t, Defer::BigStat>& map; const std::uint64_t& sent; std::uint32_t lo, len; std::uint64_t sent0;
        ~StatAdd() { if (!on) return; Defer::BigStat& b = map[lo]; b.len = len; ++b.polls; b.bytes += len; b.sent += sent - sent0; }
    } stat_add{d.big_on, d.big_stat, d.big_sent, lo, len, d.big_sent};
    {   // (record()'s copy of this address, if a plain grab ever took it, is no longer the shadow's)
        Helper& hp = helper();   // under the key lock while the helper may look this map up (late join)
        std::unique_lock<std::mutex> kl(hp.key_mu, std::defer_lock);
        if (hp.on) kl.lock();
        d.last.erase(lo);
    }
    auto ref_op = [&](std::uint32_t from, std::uint32_t to) {   // offsets [from, to) of the buffer
        const std::uint32_t h[4] = {kOpGrabRef, lo + from, to - from, std::uint32_t(r.refs.size())};
        r.refs.emplace_back(buf, from);
        std::memcpy(r.ops.grow(16), h, 16);
        mirror_after_op(lo + from, lo + to, src + from);   // (record_op's second half; nothing there above RAM)
        d.big_sent += to - from;
        ++d.ref_ops;
        d.ref_bytes += to - from;
    };
    Defer::LastRef& e = d.last_ref[lo];
    if (!e.buf || e.buf->size() != len || e.seq + 1 < d.seq) {   // no copy of the last poll's: all of it
        e.buf = buf;
        e.seq = d.seq;
        ref_op(0, len);
        return;
    }
    e.seq = d.seq;
    // the very buffer of the last poll (the same movie picture again): every chunk is the same (no buffer is written
    // while the capture holds it: last_ref holds this one), so no op, as the loop below would decide
    if (e.buf == buf) return;
    std::uint32_t from = 0;   // the open stretch of changed chunks [from, k)
    bool open = false;
    for (std::uint32_t k = 0; k < len; k += kChunk) {
        const std::uint32_t n = std::min(kChunk, len - k);
        if (chunk_same(e.buf->data() + k, src + k, n)) {
            if (open) {
                ref_op(from, k);
                open = false;
            }
            continue;
        }
        if (!open) { from = k; open = true; }
    }
    if (open) ref_op(from, len);
    e.buf = buf;
}

// Captures [a, a+n) (widened to 16-byte blocks): appends the runs of blocks that differ from the shadow. `host`: the
// bytes come from a host buffer (16-aligned a and n) instead of guest memory (the HUD region, hud_capture.cpp).
bool g_grabprof = false;          // CAP-CPU B3PORT_SCENE_GRABPROF (phases_decide; header at part_traffic)
std::uint64_t g_grab_calls = 0;   // the game thread's grab calls (GRABPROF only)
Snap* g_fa_snap = nullptr;   // CAPHOOK FASTALL: this poll's snapshot (the game thread's; set with g_fa_on)
// CAPHOOK FASTALL: grab()'s path for the game thread's deferred poll (header at g_fastall): the same op, as
// FastGrab::grab
void grab_fast(std::uint32_t a, std::uint32_t n) {
    if (g_grabprof) ++g_grab_calls;
    const std::uint32_t lo = a & ~15U, hi = (a + n + 15U) & ~15U;
    if (n == 0 || !ram(lo, hi - lo)) return;
    const std::uint8_t* const src = g_fa_ram + lo;
    const std::uint32_t len = hi - lo;
    Defer& d = defer();
    Snap& r = *g_fa_snap;
    if (len >= 1024 || d.cond != 0) { record(r.ops, lo, hi, src); return; }
    std::uint8_t* const p = r.ops.grow(16 + std::size_t(len));
    const std::uint32_t h[4] = {kOpGrab, lo, len, 0};
    std::memcpy(p, h, 16);
    std::memcpy(p + 16, src, len);
    if (d.mirror.empty() || d.mirror_pages.empty()) return;
    for (std::uint32_t pg = lo >> 12; pg <= (hi - 1) >> 12; ++pg)   // (mirror_after_op's page test)
        if ((d.mirror_pages[pg >> 6] >> (pg & 63U)) & 1U) { mirror_after_op(lo, hi, src); return; }
}
// CAPHOOK FASTALL_HELPER: grab() on the helper (header at g_fah)
void grab_fast_helper(std::uint32_t a, std::uint32_t n) {
    const std::uint32_t lo = a & ~15U, hi = (a + n + 15U) & ~15U;
    if (n == 0 || !ram(lo, hi - lo)) return;
    const std::uint8_t* const src = g_fa_ram + lo;
    const std::uint32_t len = hi - lo;
    Helper& hp = helper();
    if (len >= 1024) { record(*hp.out, lo, hi, src); return; }
    std::uint8_t* const p = hp.out->grow(16 + std::size_t(len));
    const std::uint32_t h[4] = {kOpGrab, lo, len, 0};
    std::memcpy(p, h, 16);
    std::memcpy(p + 16, src, len);
    hp.ranges.push_back(lo);
    hp.ranges.push_back(hi);
}
void grab(std::uint32_t a, std::uint32_t n, const std::uint8_t* host = nullptr) {
    if (host == nullptr && g_fah_on.load(std::memory_order_relaxed) &&
        fa_sp() - g_fah_lo.load(std::memory_order_relaxed) < kFaSpan) {   // CAPHOOK FASTALL_HELPER
        if (g_fastall == 2) {   // check (counted on the helper: its own counters would race the game thread's)
            static std::atomic<std::uint64_t> calls{0}, wrong{0};
            ++calls;
            if (!t_helper || t_self != &helper() || t_cond || t_desc != nullptr || t_dry) {
                if (wrong++ == 0) std::printf("[B3SCENE] FASTALL_HELPER check: a wrong call (the first)\n");
            }
            if (calls % 1000000 == 0)
                std::printf("[B3SCENE] FASTALL_HELPER check: %llu fast calls, %llu wrong\n", static_cast<unsigned long long>(calls.load()),
                            static_cast<unsigned long long>(wrong.load()));
        }
        grab_fast_helper(a, n);
        return;
    }
    if (host == nullptr && g_fa_on.load(std::memory_order_relaxed) && fa_sp() - g_fa_lo < kFaSpan) {   // CAPHOOK FASTALL
        if (g_fastall == 2) {   // check: the thread_locals say the same
            ++g_fa_calls;
            if (t_helper || t_dry || t_desc != nullptr || defer().rec != g_fa_snap) ++g_fa_wrong;
        }
        grab_fast(a, n);
        return;
    }
    if (g_grabprof && !t_helper) ++g_grab_calls;
    Scene& s = scene();
    const std::uint32_t lo = a & ~15U, hi = (a + n + 15U) & ~15U;
    if (n == 0 || (host == nullptr && !ram(lo, hi - lo))) return;
    // a host range whose length is not a multiple of 16 (the menu record 'HMN1', view 1's 'HSV1') padded with zeros to
    // its last block
    static std::vector<std::uint8_t> padded;
    if (host != nullptr && (n & 15U) != 0) {
        padded.assign(host, host + n);
        padded.resize(hi - lo, 0);
        host = padded.data();
    }
    const std::uint8_t* src =host != nullptr ? host : s.ram != nullptr ? s.ram + lo : nullptr;   // src[0]: address lo
    if (src == nullptr) {
        static std::vector<std::uint8_t> tmp;
        tmp.resize(hi - lo);
        for (std::uint32_t k = 0; k < hi - lo; ++k) tmp[k] = s.read(s.memory, lo + k);
        src = tmp.data();
    }
    if (t_desc != nullptr && host == nullptr) {   // CRASH-STEP CAP-MORE =2: the grab call and its bytes listed
        t_desc->push_back((std::uint64_t(a) << 32) | n);
        t_desc->push_back(fnv64(src, hi - lo));
    }
    if (t_dry) return;   // CAP-MORE =2: the game thread's dry walk
    if (t_helper) { record(*t_self->out, lo, hi, src); return; }   // guest RAM only there: no host / padded ranges
    if (Snap* r = defer().rec) { record(r->ops, lo, hi, src); return; }
    diff_append(s, lo, hi, src);
}

// True if every byte of [a, a+n) equals the shadow image. `src`: the bytes now, src[0] at address `src_at`; null: guest
// memory. cap1: per 16-byte block (one table lookup and one compare), not per byte.
bool same_bytes(const Scene& s, std::uint32_t a, std::uint32_t n, std::uint32_t src_at, const std::uint8_t* src) {
    for (std::uint32_t k = 0; k < n;) {
        const std::uint32_t b = a + k;
        const std::uint32_t m = std::min<std::uint32_t>(n - k, 16U - (b & 15U));   // to the block's end
        const Scene::Page* pg = s.find(b);
        const std::uint32_t off = b & (kPage - 1);
        if (pg == nullptr || !pg->valid[off / 16]) return false;
        if (src != nullptr) {
            if (std::memcmp(pg->bytes + off, src + (b - src_at), m) != 0) return false;
        } else if (s.ram) {
            if (std::memcmp(pg->bytes + off, s.ram + b, m) != 0) return false;
        } else {
            for (std::uint32_t j = 0; j < m; ++j)
                if (pg->bytes[off + j] != s.read(s.memory, b + j)) return false;
        }
        k += m;
    }
    return true;
}
// True if every byte of [a, a+n) outside [a+skip_lo, a+skip_hi) equals the shadow image (guest memory now).
bool same_except(std::uint32_t a, std::uint32_t n, std::uint32_t skip_lo, std::uint32_t skip_hi) {
    const Scene& s = scene();
    if (skip_lo >= skip_hi) return same_bytes(s, a, n, 0, nullptr);
    const std::uint32_t x = std::min(skip_lo, n), y = std::min(skip_hi, n);
    return same_bytes(s, a, x, 0, nullptr) && same_bytes(s, a + y, n - y, 0, nullptr);
}

// hud_capture.cpp's raster (b3scene_texture): the header [0, 0xC8), its upload block at +0x24 ({transfers, ...} + 4 qw
// per transfer) and each transfer's source; all of it only when a tested field (kTexRange) changed.
void texture_grabs(std::uint32_t t) {
    grab(t, 0xC8);
    const std::uint32_t up = u32(t + 0x24) & 0x0FFFFFFFU;
    if (!ram(up, 16)) return;
    const std::uint32_t n = u32(up);
    if (n == 0 || n > 16 || !ram(up, 16 + 64 * n)) return;
    grab(up, 16 + 64 * n);
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::uint32_t ref = u32(up + 16 + 64 * k + 48), src = u32(up + 16 + 64 * k + 52) & 0x0FFFFFFFU;
        const std::uint32_t qwc = ref & 0xFFFFU;
        if (((ref >> 28) & 7U) == 3U && qwc && ram(src, qwc * 16)) grab(src, qwc * 16);
    }
}
// What the mirror knows of test `kind`'s bytes at `at` against guest memory now.
std::uint32_t mirror_knows(const Scene& s, std::uint32_t kind, std::uint32_t at) {
    Defer& d = defer();
    bool unknown = false;
    const CondTest& c = kCondTest[kind];
    for (std::uint32_t k = 0; k < c.n; ++k) {
        const std::uint32_t lo = at + c.r[k][0], hi = lo + c.r[k][1];
        for (std::uint32_t a = lo; a < hi;) {
            const std::uint32_t e = std::min(hi, (a & ~15U) + 16U);
            const auto it = d.mirror.find(a & ~15U);
            for (; a < e; ++a) {
                if (it == d.mirror.end() || (it->second.known & (1U << (a & 15U))) == 0) unknown = true;
                else if (it->second.bytes[a & 15U] != s.ram[a]) return kKnowDiff;   // one known byte differs: changed
            }
        }
    }
    return unknown ? kKnowNot : kKnowSame;
}
// True if test `kind`'s bytes at `at` equal the shadow (the worker's decision; src: the bytes now from src_at; null:
// guest memory, the synchronous capture's)
bool cond_same(const Scene& s, std::uint32_t kind, std::uint32_t at, std::uint32_t src_at, const std::uint8_t* src) {
    const CondTest& c = kCondTest[kind];
    for (std::uint32_t k = 0; k < c.n; ++k)
        if (!same_bytes(s, at + c.r[k][0], c.r[k][1], src_at, src)) return false;
    return true;
}
// The grabs `body` makes, only when test `kind`'s bytes at `at` changed (the test's first grab covers them).
void mirror_tested(std::uint32_t kind, std::uint32_t at) {
    Scene& s = scene();
    Defer& d = defer();
    if (d.mirror_pages.empty()) d.mirror_pages.assign((kRamEnd >> 12) / 64, 0);
    const CondTest& c = kCondTest[kind];
    if (g_mirror_bits != 0) {   // CAPHOOK MIRROR_BITS: a block looked up once (the same bytes / masks set), its bit set
        if (d.mirror_blocks.empty()) d.mirror_blocks.assign((kRamEnd >> 4) / 64, 0);
        for (std::uint32_t k = 0; k < c.n; ++k)
            for (std::uint32_t a = at + c.r[k][0], e = at + c.r[k][0] + c.r[k][1]; a < e;) {
                const std::uint32_t blk = a & ~15U, end = std::min(e, blk + 16U);
                MirrorBlock& m = d.mirror[blk];
                for (; a < end; ++a) {
                    m.bytes[a & 15U] = s.ram[a];
                    m.known = std::uint16_t(m.known | (1U << (a & 15U)));
                }
                d.mirror_pages[blk >> 18] |= std::uint64_t(1) << ((blk >> 12) & 63U);
                d.mirror_blocks[blk >> 10] |= std::uint64_t(1) << ((blk >> 4) & 63U);
            }
        return;
    }
    for (std::uint32_t k = 0; k < c.n; ++k)
        for (std::uint32_t a = at + c.r[k][0]; a < at + c.r[k][0] + c.r[k][1]; ++a) {
            MirrorBlock& m = d.mirror[a & ~15U];
            m.bytes[a & 15U] = s.ram[a];
            m.known = std::uint16_t(m.known | (1U << (a & 15U)));
            d.mirror_pages[a >> 18] |= std::uint64_t(1) << ((a >> 12) & 63U);
        }
}
template <class F>
void conditional(std::uint32_t kind, std::uint32_t at, F&& body) {
    if (t_dry) {   // CRASH-STEP CAP-MORE =2: the game thread's dry walk: the test's place listed, its body walked
        if (t_desc != nullptr) t_desc->push_back(0xC0DE000000000000ull | (std::uint64_t(kind) << 32) | at);
        body();
        return;
    }
    if (t_helper) {   // on the third helper a conditional op the mirror cannot decide (kKnowNot: the worker decides)
        if (t_desc != nullptr) t_desc->push_back(0xC0DE000000000000ull | (std::uint64_t(kind) << 32) | at);
        Scene::Bytes& ops = *t_self->out;
        const std::size_t op_at = ops.size();
        std::uint32_t h[4] = {kOpCond | (kind << 8), at, kKnowNot, 0};
        std::memcpy(ops.grow(16), h, 16);
        t_cond = true;
        body();
        t_cond = false;
        h[3] = std::uint32_t(ops.size() - op_at - 16);
        std::memcpy(ops.data() + op_at, h, 16);
        t_self->ranges3.push_back(at);   // the tested bytes set in the mirror at the join (as below, in either fate)
        t_self->ranges3.push_back(kind);
        t_self->ranges3.push_back(2U);
        return;
    }
    Scene& s = scene();
    Defer& d = defer();
    if (d.rec == nullptr || s.ram == nullptr) {   // synchronous (the deferred capture has a RAM view)
        if (cond_same(s, kind, at, 0, nullptr)) return;
        if (kind == kCondTexture) ++s.texture_grabs;
        body();
        return;
    }
    std::uint32_t know = mirror_knows(s, kind, at);
    // B3NATIVE_CAPTURE_LATE_JOIN: between the splice and the join the helper's grabs are not in the mirror yet.
    if (know == kKnowDiff && d.after_splice) {
        know = kKnowNot;
        ++helper().downgraded;
    }
    if (know == kKnowSame) ++d.rec_same; else if (know == kKnowDiff) ++d.rec_diff, ++d.diff_kind[kind]; else ++d.rec_not, ++d.not_kind[kind];
    if (know == kKnowSame && !d.check) return;   // the worker would find them unchanged too
    Scene::Bytes& ops = d.rec->ops;
    const std::size_t op_at = ops.size();
    std::uint32_t h[4] = {kOpCond | (kind << 8), at, know, 0};
    std::memcpy(ops.grow(16), h, 16);
    d.cond = know == kKnowDiff ? int(kKnowDiff) : 1;
    body();
    d.cond = 0;
    h[3] = std::uint32_t(ops.size() - op_at - 16);   // the conditional ops' bytes (skipped when unchanged)
    std::memcpy(ops.data() + op_at, h, 16);
    mirror_tested(kind, at);
}
void texture(std::uint32_t t) {
    if (ram(t, 0xC8)) conditional(kCondTexture, t, [t] { texture_grabs(t); });
}

// B3PORT_SCENE_FASTGRAB / B3PORT_SCENE_GRABPROF: the walks that share one source for both grabbers. SlowGrab: grab() /
// u8 / u32 (every thread, every mode: today's path).
inline void grab_any(std::uint32_t a, std::uint32_t n) { grab(a, n); }
struct SlowGrab {
    void grab(std::uint32_t a, std::uint32_t n) { grab_any(a, n); }
    std::uint8_t r8(std::uint32_t a) const { return u8(a); }
    std::uint16_t r16(std::uint32_t a) const { return u16(a); }
    std::uint32_t r32(std::uint32_t a) const { return u32(a); }
    void prefetch(std::uint32_t) const {}
};
// one payload variant {s8 count, ..., +8 its items (0x50 each: +0xC the C list, +0x10 a local matrix)} [C draft
// RenderVehicle 0x21E6F0; CB3TrafficSystem::Draw 0x3078F0]
template <class G>
void payload_g(G& g, std::uint32_t pl) {
    if (!ram(pl, 0xC)) return;
    g.grab(pl, 0xC);
    const std::uint32_t n = g.r8(pl), items = g.r32(pl + 8);
    if (n >= 1 && n <= 32 && ram(items, 0x50 * n)) g.grab(items, 0x50 * n);
}
void grab_payload(std::uint32_t pl) {
    SlowGrab g;
    payload_g(g, pl);
}

// The vehicle renderer's inputs for one EssentialParams + VehicleParams pair.
void grab_vehicle(std::uint32_t ep, std::uint32_t vp) {
    grab(ep, 0x80);   // [0x5C, 0x80): the 9 SH coefficients (race cars had them, traffic / crashed only L00)
    const std::uint32_t vd = u32(ep + 0x40);
    if (ram(vd, 0x70)) {
        grab(vd, 0x70);
        const std::uint32_t raster = u32(vd + 0x60);
        if (ram(raster, 0xC8)) grab(raster + 0xA0, 0x28);
    }
    if (ram(vd, 0x16CC)) grab(vd + 0x16C0, 0xC);   // the payload variants (+0x16C0) and their count (+0x16C8)
    if (vp == 0) return;
    if (u32(vd + 0x16C0) != 0) grab_payload(u32(vp + 0x1024));   // (VehicleParams +0x1024: the vehicle's own variant)
    grab(vp, 0x380);
    grab(vp + 0x4A0, 0x60);
    grab(vp + 0x1000, 0x30);
    bool deformed = u8(vp + 0x101B) != 0;
    for (std::uint32_t p = 0; p < 6; ++p) deformed = deformed || u8(vp + 0x101C + p) != 0;
    if (deformed) grab(vp + 0x500, 0x780);
}

// The poll's record into the live ring: the delta (s.buf: head + body), or a keyframe when the ring has none yet or the
// reader asked for one
std::pair<const std::uint8_t*, std::size_t> build_body(Scene& s, const std::uint32_t head[4], bool key) {
    if (!key) return {s.buf.data(), s.buf.size()};
    std::vector<std::uint8_t>& body = s.key;
    body.clear();
    body.resize(16);
    std::uint32_t runs = 0, run_start = 0, run_end = 0;
    std::size_t run_at = 0;
    for (std::uint32_t d = 0; d < Scene::kDirs; ++d) {
        if (s.dir[d] == nullptr) continue;
        for (std::uint32_t p = 0; p < Scene::kDirPages; ++p) {
            const Scene::Page* pg = s.dir[d][p];
            if (pg == nullptr) continue;
            const std::uint32_t base = (d << 22) | (p << 12);
            for (std::uint32_t k = 0; k < kPage / 16; ++k) {
                if (!pg->valid[k]) continue;
                const std::uint32_t b = base + 16 * k;
                if (runs == 0 || b != run_end) {
                    run_at = body.size();
                    run_start = b;
                    put32(body, b);
                    put32(body, 0);
                    ++runs;
                }
                body.insert(body.end(), pg->bytes + 16 * k, pg->bytes + 16 * k + 16);
                run_end = b + 16;
                const std::uint32_t len = run_end - run_start;
                std::memcpy(body.data() + run_at + 4, &len, 4);
            }
        }
    }
    const std::uint32_t kh[4] = {head[0], head[1], head[2], runs};
    std::memcpy(body.data(), kh, 16);
    return {body.data(), body.size()};
}

void live_publish(Scene& s, const std::uint32_t head[4]) {
    b3live::Header* h = s.live->header();
    h->polls.fetch_add(1, std::memory_order_relaxed);
    const bool key = h->key_at.load(std::memory_order_relaxed) == b3live::kNoKey || h->want_key.exchange(0) != 0;
    const auto [data, size] = build_body(s, head, key);
    if (!b3live::publish(*s.live, key ? b3live::kKeyframe : b3live::kDelta, data, size)) ++s.live_dropped;
}

// ---- the record handed over whole (B3NATIVE_FEED_HANDOVER; default off) ----
// Before: the capture worker built each record in s.buf and b3r_submit_at copied it into a new block of the in-process
// queue (a malloc and a memcpy of the whole record every poll), which the decoder freed after decoding.
struct Handover {
    bool decided = false, on = false, check = false;
    b3live::Inproc* q = nullptr;
    std::uint64_t blocks = 0, reused = 0, fresh = 0, copied = 0, dropped = 0;
};
Handover& handover() {
    static Handover& h = *new Handover;
    return h;
}
// The capture worker, before its first record: on when switched on and the queue is reachable here.
void handover_decide(Scene& s) {
    Handover& ho = handover();
    if (ho.decided) return;
    ho.decided = true;
    const char* e = std::getenv("B3NATIVE_FEED_HANDOVER");
    if (!(e && *e == '1')) return;
    ho.q = b3live::inproc_instance();
    const char* why = !s.inproc ? "no in-process renderer" : ho.q == nullptr ? "the renderer's queue is in another module (b3render.dll)"
                      : s.render.game_poll == nullptr ? "the renderer has no b3r_game_poll" : nullptr;
    if (why != nullptr) {
        std::printf("[B3SCENE] L60 WP-6 feed handover (B3NATIVE_FEED_HANDOVER 1): off (%s); records copied as before\n", why);
        std::fflush(stdout);
        return;
    }
    ho.on = true;
    const char* c = std::getenv("B3_FEED_HANDOVER_CHECK");
    ho.check = c && *c == '1';
    if (s.buf.p != nullptr) {   // (the buffer had no head room: a fresh one with it)
        s.buf.release_block(s.buf.p - s.buf.front);   // (a memblock back to its allocator)
        s.buf.ovf = false;
        g_bytes_cap.fetch_sub(s.buf.cap, std::memory_order_relaxed);
        s.buf.p = nullptr;
        s.buf.n = s.buf.cap = 0;
    }
    s.buf.front = sizeof(b3live::InprocRecord);
    std::printf("[B3SCENE] L60 WP-6 feed handover (B3NATIVE_FEED_HANDOVER 1): on (the record buffer is the queue's block)%s\n",
                ho.check ? "; B3_FEED_HANDOVER_CHECK 1" : "");
    std::fflush(stdout);
}
// The delta in s.buf (head + body) handed over whole; s.buf then holds a released block (or none: grow() makes one).
bool handover_push(Scene& s, std::uint32_t kind, std::uint32_t poll, std::uint64_t stamp) {
    Handover& ho = handover();
    const std::size_t n = s.buf.size();
    auto* r = reinterpret_cast<b3live::InprocRecord*>(s.buf.p - s.buf.front);
    r->block = std::uint32_t(std::min<std::size_t>(s.buf.cap, 0xFFFFFFFFu));
    r->check = ho.check ? b3live::record_fnv(s.buf.p, n) : 0;
    s.render.game_poll(poll);   // (b3r_submit_at's note_game_poll for this TICK head: the same calls)
    g_bytes_cap.fetch_sub(s.buf.cap, std::memory_order_relaxed);
    s.buf.p = nullptr;
    s.buf.n = s.buf.cap = 0;
    const bool ok = ho.q->push_block(r, kind, n, stamp);
    ++ho.blocks;
    ho.dropped += !ok;
    if (b3live::InprocRecord* b = ho.q->reuse_block()) {
        s.buf.p = reinterpret_cast<std::uint8_t*>(b) + s.buf.front;
        s.buf.cap = b->block;
        g_bytes_cap.fetch_add(s.buf.cap, std::memory_order_relaxed);
        ++ho.reused;
    } else {
        ++ho.fresh;
    }
    return ok;
}

// the same record to the in-process renderer (a keyframe only first, or after a dropped record). `stamp`: the record's
// schedule stamp, taken on the game thread at the poll.
void inproc_publish(Scene& s, const std::uint32_t head[4], std::uint64_t stamp) {
    const std::uint64_t t0 = b3live::now_ns();
    const bool key = s.render.want_key() != 0;
    const auto [data, size] = build_body(s, head, key);
    const std::uint32_t kind = key ? b3live::kKeyframe : b3live::kDelta;
    // the host time the input of the tick this record shows was latched (the renderer's schedule clock)
    const bool direct = s.render.submit_direct && direct_here();
    const bool whole = !direct && !key && t_worker && handover().on && s.render.submit_at;
    if (handover().on && !whole && t_worker) ++handover().copied;
    const bool ok = direct                                            ? s.render.submit_direct(kind, data, size, stamp) != 0
                    : whole                                           ? handover_push(s, kind, head[1], stamp)
                    : s.render.submit_at                              ? s.render.submit_at(kind, data, size, stamp) != 0
                                                                      : s.render.submit(kind, data, size) != 0;
    if (!ok) ++s.inproc_dropped;
    const std::uint64_t dt = b3live::now_ns() - t0;
    s.inproc_ns += dt;
    ++s.inproc_polls;
    s.inproc_keys += key;
    s.last_handover_ns = dt;
    if (dt > s.inproc_max_ns) { s.inproc_max_ns = dt; s.inproc_max_poll = head[1]; }
    if (s.render.perf_add && s.render.perf_on && s.render.perf_on()) s.render.perf_add(3, dt);
}


// B3PORT_SCENE_PHASES_SUB=1 (with B3PORT_SCENE_PHASES=1; default 0; stats only, the record unchanged)
bool g_sub = false;   // phases_decide
constexpr int kSubs = 11;
const char* const kSubShort[kSubs] = {"cars.rc",    "cars.trk",  "cars.tr", "cars.crash", "cars.props", "cars.parts",
                                      "cars.logic", "fx.shadow", "fx.trv",  "fx.crash",   "fx.skid"};
std::uint64_t g_sub_ns[kSubs] = {}, g_sub_win_ns[kSubs] = {}, g_sub_bytes[kSubs] = {}, g_sub_win_bytes[kSubs] = {}, g_sub_t = 0;
std::size_t g_sub_at = 0;
std::uint64_t g_sub_win_grabs[kSubs] = {}, g_sub_grab_at = 0;   // grab calls a sub-phase, this window
void sub_start() {
    if (!g_sub) return;
    g_sub_t = b3live::now_ns();
    g_sub_grab_at = g_grab_calls;
    if (const Defer& d = defer(); d.rec != nullptr) g_sub_at = d.rec->ops.size();
}
void sub_mark(int k) {
    if (!g_sub) return;
    const std::uint64_t t = b3live::now_ns();
    g_sub_ns[k] += t - g_sub_t;
    g_sub_win_ns[k] += t - g_sub_t;
    g_sub_t = t;
    g_sub_win_grabs[k] += g_grab_calls - g_sub_grab_at;
    g_sub_grab_at = g_grab_calls;
    if (const Defer& d = defer(); d.rec != nullptr) {
        const std::size_t at = d.rec->ops.size();
        g_sub_bytes[k] += at - g_sub_at;
        g_sub_win_bytes[k] += at - g_sub_at;
        g_sub_at = at;
    }
}
void sub_line(std::FILE* f, const char* what, std::uint64_t first, std::uint64_t polls, const std::uint64_t ns[kSubs],
              const std::uint64_t bytes[kSubs]) {
    const double d = polls ? double(polls) : 1.0;
    std::fprintf(f, "[B3SCENE] subphases %s: %llu polls from %llu: us/poll |", what, static_cast<unsigned long long>(polls),
                 static_cast<unsigned long long>(first));
    for (int k = 0; k < kSubs; ++k) std::fprintf(f, " %s %.1f", kSubShort[k], double(ns[k]) / d / 1e3);
    std::fprintf(f, " | KB/poll:");
    for (int k = 0; k < kSubs; ++k) std::fprintf(f, " %s %.1f", kSubShort[k], double(bytes[k]) / d / 1024.0);
    std::fprintf(f, "\n");
    std::fflush(f);
}
// the large ranges over the window (B3PORT_SCENE_BIG=1 and SUB): read and handed over, KB a poll, the top 12 by bytes
// read
void big_window(std::uint64_t first, std::uint64_t polls) {
    const Defer& d = defer();
    if (!d.big_on) return;
    static std::unordered_map<std::uint32_t, Defer::BigStat> prev;
    struct Row { std::uint32_t lo, len; std::uint64_t polls, bytes, sent; };
    std::vector<Row> v;
    v.reserve(d.big_stat.size());
    std::uint64_t all_b = 0, all_s = 0;
    for (const auto& kv : d.big_stat) {
        Defer::BigStat p{};
        if (const auto it = prev.find(kv.first); it != prev.end()) p = it->second;
        const Row r{kv.first, kv.second.len, kv.second.polls - p.polls, kv.second.bytes - p.bytes, kv.second.sent - p.sent};
        if (r.polls == 0) continue;
        all_b += r.bytes;
        all_s += r.sent;
        v.push_back(r);
    }
    std::sort(v.begin(), v.end(), [](const Row& x, const Row& y) { return x.bytes > y.bytes; });
    const double n = polls ? double(polls) * 1024.0 : 1.0;
    std::printf("[B3SCENE] big window: %llu polls from %llu: %zu ranges, %.1f KB/poll read, %.1f handed over | top (addr len polls read sent):",
                static_cast<unsigned long long>(polls), static_cast<unsigned long long>(first), v.size(), double(all_b) / n, double(all_s) / n);
    for (std::size_t k = 0; k < v.size() && k < 12; ++k)
        std::printf(" %08X %u %llu %.1f %.1f;", v[k].lo, v[k].len, static_cast<unsigned long long>(v[k].polls), double(v[k].bytes) / n,
                    double(v[k].sent) / n);
    std::printf("\n");
    std::fflush(stdout);
    prev = d.big_stat;
}

// ---- the traffic / props walks' game-thread cost ----
// Profiled: UpdatePort [capture] the game thread's first self entry on Coastal S (11.1 %); the sub-phases a poll:
// traffic 400-500 us (345 in the menus, with no vehicle active: 254 flag grabs alone), props 220-260.
int g_fastgrab = 0;        // phases_decide (g_grabprof / g_grab_calls: above grab())
std::uint64_t g_fg_checked = 0, g_fg_differ = 0, g_fg_first_differ = 0;
// the traffic walk's split this window (ns, slots, grabs)
std::uint64_t g_tr_probe_ns = 0, g_tr_walk_ns = 0, g_tr_active = 0, g_tr_grabs = 0, g_tr_walks = 0;
struct FastGrab {
    Defer& d;
    Snap& r;
    const std::uint8_t* const ramv;
    const bool mirror;   // the mirror holds blocks (no conditional op runs in these walks, so fixed for the walk)
    const bool pf;
    std::vector<std::uint64_t>* const desc;   // =2: grab calls listed here (nothing recorded)
    FastGrab(Defer& dd, const Scene& s, bool pf_, std::vector<std::uint64_t>* list)
        : d(dd), r(*dd.rec), ramv(s.ram), mirror(!dd.mirror.empty() && !dd.mirror_pages.empty()), pf(pf_), desc(list) {}
    std::uint8_t r8(std::uint32_t a) const { return ram(a, 1) ? ramv[a] : 0; }
    std::uint16_t r16(std::uint32_t a) const { return std::uint16_t(r8(a) | (r8(a + 1) << 8)); }
    std::uint32_t r32(std::uint32_t a) const {
        if (!ram(a, 4)) return 0;
        std::uint32_t v;
        std::memcpy(&v, ramv + a, 4);
        return v;
    }
    void prefetch(std::uint32_t a) const {
#if defined(__GNUC__)
        if (pf && ram(a, 32)) __builtin_prefetch(ramv + a);
#else
        (void)a;
#endif
    }
    void grab(std::uint32_t a, std::uint32_t n) {   // grab() -> record() -> record_op() for the game thread's deferred poll
        if (g_grabprof) ++g_grab_calls;
        const std::uint32_t lo = a & ~15U, hi = (a + n + 15U) & ~15U;
        if (n == 0 || !ram(lo, hi - lo)) return;
        const std::uint8_t* const src = ramv + lo;
        const std::uint32_t len = hi - lo;
        if (desc != nullptr) {
            desc->push_back((std::uint64_t(a) << 32) | n);
            desc->push_back(fnv64(src, len));
            return;
        }
        if (len >= 1024 || d.cond != 0) { record(r.ops, lo, hi, src); return; }
        std::uint8_t* const p = r.ops.grow(16 + std::size_t(len));
        const std::uint32_t h[4] = {kOpGrab, lo, len, 0};
        std::memcpy(p, h, 16);
        std::memcpy(p + 16, src, len);
        if (!mirror) return;
        for (std::uint32_t pg = lo >> 12; pg <= (hi - 1) >> 12; ++pg)   // (mirror_after_op's page test)
            if ((d.mirror_pages[pg >> 6] >> (pg & 63U)) & 1U) { mirror_after_op(lo, hi, src); return; }
    }
};

// The traffic vehicles' blocks (on_poll's cars.tr loop; on the third helper)
template <class G>
void traffic_g(G& g, std::uint64_t* active = nullptr) {
    constexpr std::uint32_t kWorld = 0x522660U;
    const std::uint32_t tv0 = kWorld + 0x4DE0U + 0x127D0U;
    for (std::uint32_t v = 0; v < 0xFE; ++v) {
        const std::uint32_t tv = tv0 + 0x180U * v;
        if (v + 4 < 0xFE) g.prefetch(tv + 4 * 0x180U + 0x170);   // the flag line 4 slots ahead (FastGrab only)
        g.grab(tv + 0x170, 0x10);             // every vehicle's flags block, so the reader sees vehicles go inactive
        if ((g.r8(tv + 0x174) & 1U) == 0) continue;
        if (active != nullptr) ++*active;
        for (std::uint32_t o : {0x70U, 0x90U, 0xB0U, 0xD0U, 0x110U, 0x130U, 0x150U}) g.prefetch(tv + o);   // (the A9's 32-byte lines)
        g.grab(tv + 0x70, 0x80);              // EssentialParams with the 9 SH coefficients
        g.grab(tv + 0x120, 0x50);
        const std::uint32_t vd = g.r32(tv + 0xB0);
        if (ram(vd, 0x16CC)) g.prefetch(vd + 0x16C0);
        if (ram(vd, 0x70)) g.grab(vd, 0x70);
        // Draw's VehicleParams +0x1024 for a traffic vehicle: variant +0x171 of the data's (+0x16C8 > 0)
        if (ram(vd, 0x16CC)) {
            g.grab(vd + 0x16C0, 0xC);
            static const bool all = std::getenv("B3_PAYLOAD_VARIANT") != nullptr;   // (every variant, b3replay capture.cpp)
            if (const int nvar = std::int8_t(g.r8(vd + 0x16C8)); g.r32(vd + 0x16C0) != 0 && nvar > 0)
                for (int k = all ? 0 : g.r8(tv + 0x171); k < (all ? nvar : g.r8(tv + 0x171) + 1); ++k)
                    payload_g(g, g.r32(vd + 0x16C0) + 0xC * std::uint32_t(k));
        }
    }
}
// The prop manager, its per-unit CB3Prop lists and the dynamic props' placements (on_poll's cars.props; on the third
// helper)
template <class G>
void props_g(G& gg) {
    constexpr std::uint32_t kProps = 0x64A854U;
    gg.grab(kProps, 0x9C);
    {
        const std::uint32_t place = gg.r32(kProps + 4), counts = gg.r32(kProps + 0x14), lists = gg.r32(kProps + 0x18);
        const std::uint32_t nplace = gg.r16(kProps + 0x10), ntypes = gg.r8(kProps + 0x12), ndyn = gg.r32(kProps + 0xC);
        const std::uint32_t g = gg.r32(0x64C994U);
        const std::uint32_t nunits = ram(g, 0x60) ? gg.r16(g + 0x54) : 0;
        if (nunits > 0 && nunits < 0x400 && ntypes > 0 && ram(counts, 4 * nunits) && ram(lists, 4 * nunits)) {
            gg.grab(counts, 4 * nunits);
            gg.grab(lists, 4 * nunits);
            for (std::uint32_t u = 0; u < nunits; ++u) {
                const std::uint32_t cu = gg.r32(counts + 4 * u), lu = gg.r32(lists + 4 * u);
                if (!ram(cu, ntypes) || !ram(lu, 4 * ntypes)) continue;
                gg.grab(cu, ntypes);
                gg.grab(lu, 4 * ntypes);
                for (std::uint32_t t = 0; t < ntypes; ++t)
                    if (const std::uint32_t c = gg.r8(cu + t), e = gg.r32(lu + 4 * t); c > 0 && ram(e, 4 * c)) gg.grab(e, 4 * c);
            }
        }
        for (std::uint32_t q = 0; q < ndyn && q < 32; ++q)
            if (const std::uint32_t idx = gg.r16(kProps + 0x1C + 4 * q); idx < nplace && ram(place, 0x40 * nplace)) gg.grab(place + 0x40 * idx, 0x40);
    }
}
// FastGrab here? (the game thread's deferred poll with a RAM view; never on a helper or in a dry walk)
bool fast_here() {
    if (g_fastgrab == 0 || t_helper || t_dry || t_desc != nullptr) return false;
    const Defer& d = defer();
    return d.rec != nullptr && d.cond == 0 && scene().ram != nullptr;
}
// =2: both grabbers' lists of one walk, compared (nothing recorded)
template <class Walk>
void fast_check(Walk&& walk) {
    std::vector<std::uint64_t> a, b;
    {
        FastGrab g(defer(), scene(), false, &a);
        walk(g);
    }
    {
        SlowGrab g;
        t_dry = true;
        t_desc = &b;
        walk(g);
        t_desc = nullptr;
        t_dry = false;
    }
    ++g_fg_checked;
    const bool differ = a != b;
    if (differ && g_fg_differ++ == 0) {
        g_fg_first_differ = defer().seq;
        std::printf("[B3SCENE] FASTGRAB check: first difference at deferred poll %llu (%zu vs %zu entries)\n",
                    static_cast<unsigned long long>(g_fg_first_differ), a.size(), b.size());
        std::fflush(stdout);
    }
    if (g_fg_checked % 1800 == 0) {
        std::printf("[B3SCENE] FASTGRAB check: %llu polls, %llu differ (first at %llu)\n", static_cast<unsigned long long>(g_fg_checked),
                    static_cast<unsigned long long>(g_fg_differ), static_cast<unsigned long long>(g_fg_first_differ));
        std::fflush(stdout);
    }
}
void part_traffic() {
    const bool fast = fast_here();
    const bool prof = g_grabprof && !t_helper && !t_dry;
    std::uint64_t t0 = 0, calls0 = 0, active = 0;
    if (prof) {   // the flag lines' read pass, timed apart from the walk
        t0 = b3live::now_ns();
        unsigned acc = 0;
        for (std::uint32_t v = 0; v < 0xFE; ++v) acc += u8(0x522660U + 0x4DE0U + 0x127D0U + 0x180U * v + 0x174);
        static volatile unsigned sink;
        sink = acc;
        const std::uint64_t t1 = b3live::now_ns();
        g_tr_probe_ns += t1 - t0;
        t0 = t1;
        calls0 = g_grab_calls;
    }
    if (fast) {
        if (g_fastgrab == 2) fast_check([](auto& g) { traffic_g(g); });
        FastGrab g(defer(), scene(), g_fastgrab != 3, nullptr);
        traffic_g(g, prof ? &active : nullptr);
    } else {
        SlowGrab g;
        traffic_g(g, prof ? &active : nullptr);
    }
    if (prof) {
        g_tr_walk_ns += b3live::now_ns() - t0;
        g_tr_active += active;
        g_tr_grabs += g_grab_calls - calls0;
        ++g_tr_walks;
    }
}
void part_props() {
    if (fast_here()) {
        if (g_fastgrab == 2) fast_check([](auto& g) { props_g(g); });
        FastGrab g(defer(), scene(), g_fastgrab != 3, nullptr);
        props_g(g);
        return;
    }
    SlowGrab g;
    props_g(g);
}
// skid marks: the trail system's per-type emitter lists, the emitters and their point data (grab_effects' last part; on
// the third helper)
void part_skid() {
    constexpr std::uint32_t kTrails = 0x1D9D200U + 0x2600U;
    grab(0x49FFF0U, 5 * 0x50);                              // CB3TrailSystem::mgaDefaultParams
    grab(0x1E865E0U, 5 * 0x30);                             // the per-type VU parameters
    grab(kTrails + 0x14630U, 0x10);                         // +0x14634 half index
    for (std::uint32_t t = 0; t < 5; ++t) {
        const std::uint32_t list = kTrails + 0x13C0CU + 0x208U * t;
        grab(list + 0x200, 4);
        const std::uint32_t n = u32(list + 0x200);
        if (n == 0 || n > 0x80) continue;
        grab(list, 4 * n);
        for (std::uint32_t j = 0; j < n; ++j) {
            const std::uint32_t e = u32(list + 4 * j);
            if (!ram(e, 0x14)) continue;
            // func_002BD560 swaps every emitter's two data pointers (+0x8 / +0xC) each rendered frame and copies the
            // drawn half into the other
            conditional(kCondEmitter, e, [e] { grab(e, 0x14); });   // (was same_except(e, 0x14, 0x8, 0x10))
            if (const std::uint32_t d = u32(e + 8) & ~0x30000000U; ram(d, 0x130)) grab(d, 0x130);
        }
    }
}
// Effects (version 3): the inputs of the car shadows and the skid marks (header comment).
void grab_effects() {
    sub_start();   // CRASH60-C B3PORT_SCENE_PHASES_SUB
    constexpr std::uint32_t kWorld = 0x522660U, kTraffic = kWorld + 0x4DE0U;
    std::uint32_t datas[80];
    std::uint32_t ndatas = 0;
    auto note_data = [&](std::uint32_t vd) {
        if (!ram(vd, 0xEA0) || ndatas == 80) return;
        for (std::uint32_t k = 0; k < ndatas; ++k) if (datas[k] == vd) return;
        datas[ndatas++] = vd;
    };
    // shadows: race cars (+0x510 ground normal / distance; +0x60 is in the car's [0x60, 0x80) grab)
    grab(0x4E0FC0U, 4);                                     // krShadowDarkness
    const std::uint32_t ncars = u32(kWorld + 0x12AD1CU);
    for (std::uint32_t i = 0; i < ncars && i < b3gv::kMaxRaceCars; ++i) {
        const std::uint32_t car = u32(b3gv::race_car_slot(i));
        if (!ram(car, 0x27D0)) continue;
        grab(car + 0x510, 0x10);
        note_data(u32(car + 0x40));
    }
    // IsPlayerVisible of view 0's player camera manager (D_004EE040[0] + 0x28E00)
    constexpr std::uint32_t kPcm = 0x4EE040U + 0x28E00U;
    grab(kPcm + 0x9E0, 0x30);
    grab(kPcm + 0xB80, 0x10);
    if (const std::uint32_t o = u32(kPcm + 0x9E0); ram(o, 0xB90)) grab(o + 0xB80, 0x10);
    grab(kPcm + 0x4, 4);   // its CGtFSM's current state and that state's vtable (+0xC)
    if (const std::uint32_t st = u32(kPcm + 0x4); ram(st, 0x10)) grab(st + 0xC, 4);
    sub_mark(7);   // fx.shadow
    // traffic: view 0's list
    grab(kWorld + 0x12AD50U + 0x19ACU, 1);
    const std::uint32_t s = u8(kWorld + 0x12AD50U + 0x19ACU);
    if (s < 0xFE) {
        grab(kTraffic + 0x36350U + s, 1);
        const std::uint32_t n = u8(kTraffic + 0x36350U + s), list = kTraffic + 0x35C24U + 0xFEU * s;
        grab(list, n);
        for (std::uint32_t j = 0; j < n; ++j) {
            const std::uint32_t k = u8(list + j);
            if (k >= 0xFE) continue;
            const std::uint32_t tv = kTraffic + 0x127D0U + 0x180U * k;
            grab(tv + 0x70, 0x70);                              // EssentialParams [0, 0x70) (+0x60 darkness)
            const std::uint32_t slot = kTraffic + 0x343F0U + 4 * std::uint32_t(u8(tv + 0x176));
            grab(slot, 4);
            if (const std::uint32_t q = u32(slot); ram(q, 0x1C)) grab(q + 0x18, 4);
            note_data(u32(tv + 0xB0));
        }
    }
    sub_mark(8);   // fx.trv
    // crashed vehicles
    const std::uint32_t nph = u32(0x64517CU);
    for (std::uint32_t k = 0; k < nph && k < 67; ++k) {
        const std::uint32_t ph = u32(kWorld + 0x122A10U + 4 * k);
        if (!ram(ph, 0x2410)) continue;
        grab(ph + 0x13C0, 0x10);
        grab(ph + 0x1870, 0x10);
        note_data(u32(ph + 0x13A0));
    }
    for (std::uint32_t k = 0; k < ndatas; ++k) {
        const std::uint32_t vd = datas[k];
        grab(vd + 0xE80, 0x20);
        const std::uint32_t nw = u8(vd + 0x0D);
        for (std::uint32_t w = 0; w < nw && w < 6; ++w) grab(vd + 0xBB0 + 0x40 * w, 0x10);
    }
    sub_mark(9);   // fx.crash
    if (g_more_poll) {   // the skid marks on the third helper, spliced in here
        const std::uint32_t sp[4] = {kOpSplice, 3, 0, 0};
        std::memcpy(defer().rec->ops.grow(16), sp, 16);
        defer().after_splice = true;
    } else {
        part_skid();
    }
    sub_mark(10);   // fx.skid
}

// Coronas (docs/native-renderer.md; same version, readers detect them by their presence): the inputs of the three
// CB3CoronaDynamicArray the effects manager fills while the cars draw
//   race cars: CB3RaceCar::Draw 0x151A40 -> ActuallyRenderRaceCarImmediateEffects 0x2621D0
//     index +0x27C0 that RenderRaceCars 0x199A20 compares with IsPlayerVisible's view)
//   traffic / crashed vehicles: RenderTrafficImmediateEffects 0x2621A0 (+0x58 is in their EssentialParams grabs)
//   per vehicle data its light groups +0x1664[7] / counts +0x16AC[7] and exhaust items +0x1684 / count +0x16B4 (0x30
//     each), the traffic system's lights (track traffic data +0x38 / +0xAC / +0xB0, lights +0x117CC, +0x36320 mask,
//     +0x363BA), the effects manager's +0x1F810 (camera point, func_002622A0) and +0x1F820 (the seed EndUpdate 0x2623F0
//     writes), its randomiser state D_01D9D190, the corona textures +0x1F830
//                                                   [C BeginUpdate 0x307500, EndUpdate 0x307440; L ConstructDMAData 0x3076D0]
void grab_corona_tables(std::uint32_t vd) {
    grab(vd + 0x1660, 0x60);
    for (std::uint32_t k = 0; k < 7; ++k)
        if (const std::uint32_t t = u32(vd + 0x1664 + 4 * k), n = u8(vd + 0x16AC + k); n > 0 && ram(t, 0x30 * n)) grab(t, 0x30 * n);
    if (const std::uint32_t t = u32(vd + 0x1684), n = u8(vd + 0x16B4); n > 0 && ram(t, 0x30 * n)) grab(t, 0x30 * n);
}

void grab_coronas() {
    constexpr std::uint32_t kWorld = 0x522660U, kFx = 0x1D9D200U, kTraffic = kWorld + 0x4DE0U;
    static const bool check = [] { const char* e = std::getenv("B3PORT_SCENE_CORONA_CHECK"); return e != nullptr && *e == '1'; }();
    grab(kFx + 0x1F810U, 0x30);        // camera point, seed, RNG, the three CGtTexture*
    grab(0x1D9D190U, 0x10);            // gEffectsRandomiserScales (B3EffectsManager.cpp's)
    grab(0x4BC8D0U, 0x60);             // the texture names and _gaCoronaParams 0x4BC900
    grab(0x4BBFE0U, 0x60);             // light colours D_004BBFE0..D_004BC030
    grab(0x4C4980U, 0x50);             // traffic-light colours / offsets D_004C4980..D_004C49C0
    grab(0x4C4A10U, 0x20);             // boost colours (static init 0x4D6DF0)
    grab(0x4E09E0U, 0x10);             // D_004E09E4
    grab(0x4E0C60U, 0x10);             // D_004E0C6C
    grab(0x4E0E90U, 0x10);             // D_004E0E94
    grab(0x4E0F40U, 0x20);             // D_004E0F44..D_004E0F54
    for (std::uint32_t k = 0; k < 3; ++k)
        if (const std::uint32_t t = u32(kFx + 0x1F830U + 4 * k); ram(t, 0x50)) grab(t, 0x50);
    std::uint32_t datas[96];
    std::uint32_t ndatas = 0;
    auto note_data = [&](std::uint32_t vd) {
        if (!ram(vd, 0x16C0) || ndatas == 96) return;
        for (std::uint32_t k = 0; k < ndatas; ++k) if (datas[k] == vd) return;
        datas[ndatas++] = vd;
    };
    const std::uint32_t ncars = u32(kWorld + 0x12AD1CU);
    for (std::uint32_t i = 0; i < ncars && i < b3gv::kMaxRaceCars; ++i) {
        const std::uint32_t car = u32(b3gv::race_car_slot(i));
        if (!ram(car, 0x27D0)) continue;
        grab(car + 0x118C, 0x20);
        grab(car + 0x580, 0x200);
        grab(car + 0x27C0, 4);
        note_data(u32(car + 0x40));
    }
    for (std::uint32_t v = 0; v < 0xFE; ++v) {
        const std::uint32_t tv = kTraffic + 0x127D0U + 0x180U * v;
        if ((u8(tv + 0x174) & 1U) != 0) note_data(u32(tv + 0xB0));
    }
    const std::uint32_t nph = u32(0x64517CU);
    for (std::uint32_t k = 0; k < nph && k < 67; ++k)
        if (const std::uint32_t ph = u32(kWorld + 0x122A10U + 4 * k); ram(ph, 0x2410)) note_data(u32(ph + 0x13A0));
    for (std::uint32_t k = 0; k < ndatas; ++k) grab_corona_tables(datas[k]);
    grab(kTraffic, 4);
    if (const std::uint32_t td = u32(kTraffic); ram(td, 0xB4)) {
        grab(td + 0x38, 4);
        grab(td + 0xAC, 8);
        const std::uint32_t nl = u32(td + 0x38), nc = u32(td + 0xB0), co = u32(td + 0xAC);
        if (nc > 0 && nc < 0x1000 && ram(co, 0x20 * nc)) grab(co, 0x20 * nc);
        if (nl > 0 && nl <= 0xA9) {
            grab(kTraffic + 0x117CCU, 0x18 * nl);
            for (std::uint32_t j = 0; j < nl; ++j)
                if (const std::uint32_t lt = u32(kTraffic + 0x117CCU + 0x18 * j); ram(lt, 0x18)) grab(lt + 0x10, 8);
        }
        if (nc > 0 && nc < 0x1000) grab(kTraffic + 0x36320U, 4 * ((nc + 30) / 31));
        grab(kTraffic + 0x363BAU, 1);
    }
    if (!check) return;
    for (std::uint32_t a = 0; a < 3; ++a) {
        const std::uint32_t arr = kFx + 0x0CU + 0x34U * a;
        grab(arr, 0x34);
        const std::uint32_t half = u8(arr + 0x2E) & 1U, n = u16(arr + 0x2A);
        const std::uint32_t buf = u32(arr + 0x10 + 4 * half) & ~0x30000000U;
        if (n > 0 && n <= 126 && ram(buf, 0x20 * n)) grab(buf, 0x20 * n);
    }
}

// Contact effects (docs/native-renderer.md; same version, readers detect each part by its presence):
//   scrapes: CB3ScrapeSystem (gEffectsManager 0x1D9D200 + 0x16C80), drawn by CB3EffectsManager::RenderPreFogEffects
//     0x2620C0 -> CB3ScrapeSystem::Render 0x375AA0 -> CB3ScrapeRenderer::Render 0x375F90 while the view's race car
// B3PORT_SCENE_SPARK_CHECK=1 (proof runs only) captures the camera history on every tick. capf (native mode; capture
// trim): the effect pools' record ranges only while the renderer can draw them.
//     +0x18EA is set (in the car's [0x18E0, 0x19A0) grab): the type-0 emitter list +0x8A8C (32 pointers, count
//     +0x8B0C), and while the gate is set each listed emitter [0, 0x20)
//     index), its two segment-buffer pointers +0x440 / +0x444
//     +0x0 count, 0x20 per segment from +0x10: position, side vector) and the other one's count
//     +0x0 / +0x10, texture name +0x20, widths +0x34 / +0x38
//   sparks: the six CB3SparkArray gEffectsManager + 0x21F0
//     +0x98), each one's CB3SparkArrayParams (0x7C, CB3SparkArrayBase::mgaArrayParams 0x4C7710), each bank's allocation
//     (the static DMA head [+0x48, slot 0 base) and every ring's record blocks: 0x90 per 4 sparks, 4 spawn times +
//     4 x {position, velocity}); CB3SparkRenderer's statics 0x4E2A00 (mnNumRenderableArrays, mnRenderPlayer,
//     mrMaxMotionBlurTime, mbIsCrash), D_01E31A20, D_00667050, and player 0's camera history D_01E31A30 (18 x
//     CSparkFrameData 0x60, shifted by every render: so only on ticks where a spark array is renderable by
//     RenderSparkArray 0x2637F0's rule
//   popcorn: the four CB3PopcornArray gEffectsManager + 0x20F0 (0x40 each: records +0x1C, capacity +0x24, write
//     index +0x28) and their record blocks (0x90 per 4)
bool trim_on() {
    static const bool on = [] {
        if (const char* e = std::getenv("B3NATIVE_CAPTURE_TRIM"); e != nullptr && *e != 0) return *e != '0';
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        return true;
#else
        return false;
#endif
    }();
    return on;
}
// The spark array test's superset: last > now - life, in doubles, with a margin for the PS2 float ops' rounding
bool spark_may_render(float now, float life, float last) {
    const double lim = double(now) - double(life);
    if (!std::isfinite(lim) || !std::isfinite(last)) return true;
    return double(last) > lim - (1e-3 * (std::fabs(double(now)) + std::fabs(double(life))) + 1e-3);
}

void grab_contact_effects() {
    constexpr std::uint32_t kFx = 0x1D9D200U;
    static const bool check = [] { const char* e = std::getenv("B3PORT_SCENE_SPARK_CHECK"); return e != nullptr && *e == '1'; }();
    auto strip = [](std::uint32_t a) { return a & ~0x30000000U; };
    auto f32 = [](std::uint32_t a) { const std::uint32_t w = u32(a); float f; std::memcpy(&f, &w, 4); return f; };
    // scrapes
    constexpr std::uint32_t kScrape = kFx + 0x16C80U;
    grab(0x1EA4910U, 0x50);
    grab(0x4C8FF0U, 0x20);
    grab(kScrape + 0x8A80U, 0x90);                          // +0x8A8C list, +0x8B0C count
    // the emitters only while the view's race car +0x18EA is set (player 0; RenderPreFogEffects draws them only then):
    // each one's header, its buffer pointers, the buffer Render drew last (+0x444) and the other's count
    if (const std::uint32_t n = u32(kScrape + 0x8B0CU); n <= 32 && u8(0x522660U + 0x12AD50U + 0x18EAU) != 0) {
        for (std::uint32_t j = 0; j < n; ++j) {
            const std::uint32_t e = strip(u32(kScrape + 0x8A8CU + 4 * j));
            if (!ram(e, 0x448)) continue;
            grab(e, 0x20);
            grab(e + 0x440, 8);
            if (const std::uint32_t b = strip(u32(e + 0x440)); ram(b, 0x10)) grab(b, 0x10);
            if (const std::uint32_t b = strip(u32(e + 0x444)); ram(b, 0x210)) {
                const std::uint32_t c = u32(b);
                grab(b, 0x10 + 0x20 * (c <= 16 ? c : 0));
            }
        }
    }
    // sparks
    grab(0x4E2A00U, 0x10);
    grab(0x1E31A20U, 0x10);
    grab(0x667050U, 4);
    const float now = f32(0x1E31A30U + 0x50U);   // the last render's time (CSparkFrameData f[0] row 5.x)
    bool live = false;
    for (std::uint32_t a = 0; a < 6; ++a) {
        const std::uint32_t arr = kFx + 0x21F0U + 0xA8U * a;
        grab(arr, 0xA8);
        const std::uint32_t prm = strip(u32(arr + 0x98));
        if (!ram(prm, 0x7C)) continue;
        grab(prm, 0x7C);
        float life = 0;
        for (std::uint32_t k = 0; k < 4; ++k) life = std::max(life, f32(prm + 0x40 + 4 * k));
        if (f32(arr + 0x44) > now - life || f32(arr + 0x90) > now - life) live = true;   // RenderSparkArray's test
        if (trim_on() && !check && !spark_may_render(now, life, f32(arr + 0x44)) && !spark_may_render(now, life, f32(arr + 0x90)))
            continue;   // not drawn at this poll: its chain and records are not read
        for (std::uint32_t bank : {0x0U, 0x4CU}) {
            const std::uint32_t bk = arr + bank, alloc = strip(u32(bk + 0x48)), base0 = strip(u32(bk));
            if (ram(alloc, 0x10) && base0 > alloc && base0 - alloc <= 0x1000) grab(alloc, base0 - alloc);
            for (std::uint32_t k = 0; k < 4; ++k) {
                const std::uint32_t base = strip(u32(bk + 0x10 * k)), cap = u32(bk + 0x10 * k + 4);
                if (cap > 0 && cap <= 0x1000 && ram(base, cap / 4 * 0x90)) grab(base, cap / 4 * 0x90);
            }
        }
    }
    grab(0x1E31A30U, (live || check) ? 18 * 0x60 : 0x60);
    // popcorn
    grab(0x4A4DB0U, 4 * 0x50);
    for (std::uint32_t a = 0; a < 4; ++a) {
        const std::uint32_t arr = kFx + 0x20F0U + 0x40U * a;
        grab(arr, 0x40);
        const std::uint32_t base = strip(u32(arr + 0x1C)), cap = u32(arr + 0x24);
        if (cap > 0 && cap <= 0x1000 && ram(base, (cap + 3) / 4 * 0x90)) grab(base, (cap + 3) / 4 * 0x90);
    }
    // particles (docs/native-renderer.md)
    grab(0x49C570U, 24 * 0x80);
    grab(0x4E29E0U, 0x10);
    grab(0x46D750U, 0x1980);
    for (std::uint32_t a = 0; a < 24; ++a) {
        const std::uint32_t arr = kFx + 0x170U + 0x150U * a;
        grab(arr, 0x150);
        if (const std::uint32_t prm = strip(u32(arr + 0xE4U)); ram(prm, 0x80))
            if (const std::uint32_t nm = strip(u32(prm)); ram(nm, 16)) grab(nm, 16);
        for (std::uint32_t bank : {0xE8U, 0x114U}) {
            const std::uint32_t rec = strip(u32(arr + bank + 8U)), cap = u32(arr + bank + 0x14U);
            const std::uint32_t bytes = cap * 28U + (cap + 59U) / 60U * 4U;
            if (cap > 0 && cap <= 0x400 && ram(rec, bytes) && (!trim_on() || u32(arr + bank + 0x28U) != 0))   // live mask
                grab(rec, bytes);
        }
    }
}

}  // namespace

// The HUD capture (hud_capture.cpp) writes through these, from b3hud_publish inside b3scene_poll. Post passes
// (docs/native-renderer.md; same version, readers detect each part by its presence):
//   CB3World::Render 0x276300 ends with CB3Bloom::Render(D_00666274 + 0x50, D_0051BA94 != -1, D_005179E6[idx x 0xBB0])
//   and `if (CB3DirectionalBlurBase::UpdateCamera(D_00666274 + 0x60, idx)) CB3DirectionalBlur::Render ...; else if (the
//   view's car +0x18EA == 0) CB3RadialBlur::Render`. D_00666274 points at the open viewport's params (graphics manager
//   +0x1D0 for view 1), so the bloom's params (+0x220) and UpdateCamera's state and outputs (+0x230..+0x257) are in the
//   graphics manager block above.
//     amount x func_0030A990; +0x26 = D_005179E6, the bloom's reset), the player block gWorld + 0x12AD50 + 0x27D0 idx:
//     its CB3BoostEffectParams +0x118C [0, 0x60) (+0x1C / +0x20 func_0030A990's terms, +0x52 the boost switch) and the
//     pointer +0x2430 with that object's +0x3534 (the crash time of the pulse)
//                                       [C asm 0x4256C0 (loads at 0x4256F4, 0x425A24..0x425A68), func_0030A990 matched]
//   the bloom's screen size: ourGlobals 0x670BD0 -> +0x60 (the camera's frame raster) [0, 0x20): width +0xC, height
//     +0x10, offsets +0x1C / +0x1E                                 [C CB3Bloom::Render 0x2659C0 matched; L RW layouts]
void grab_post() {
    constexpr std::uint32_t kWorld = 0x522660U;
    grab(0x4F50A0U, 0x10);
    grab(0x4D1540U, 0x20);
    for (std::uint32_t idx = 0; idx < 2; ++idx) {
        grab(0x5179C0U + 0xBB0U * idx, 0x30);
        const std::uint32_t pl = kWorld + 0x12AD50U + 0x27D0U * idx;
        grab(pl + 0x118C, 0x60);
        grab(pl + 0x2430, 4);
        if (const std::uint32_t c = u32(pl + 0x2430); ram(c, 0x3540)) grab(c + 0x3530, 0x10);
    }
    grab(0x670BD0U, 4);
    if (const std::uint32_t g = u32(0x670BD0U); ram(g, 0x64))
        if (const std::uint32_t r = u32(g + 0x60); ram(r, 0x20)) { grab(g + 0x60, 4); grab(r, 0x20); }
}

void b3hud_publish();
void b3hud_report();
bool b3hud_overridden();   // the replay's publish override is set
void b3scene_grab(std::uint32_t a, std::uint32_t n) { grab(a, n); }
void b3scene_grab_host(std::uint32_t a, const std::uint8_t* p, std::uint32_t n) { grab(a, n, p); }
void b3scene_grab_host_ref(std::uint32_t a, std::shared_ptr<const std::vector<std::uint8_t>> buf, std::uint32_t n) {
    if (!buf || n == 0) return;
    n = std::min<std::uint32_t>(n, std::uint32_t(buf->size()));
    Defer& d = defer();
    // by reference only where record() would compare whole chunks: a deferred poll's plain grab (not the helper's, not
    // inside a conditional op) of a large, 16-byte aligned host range
    if (d.rec != nullptr && !t_helper && d.cond == 0 && (a & 15U) == 0 && (n & 15U) == 0 && n >= 1024U && buf->size() == n) {
        record_ref(*d.rec, a, n, buf);
        return;
    }
    d.last_ref.erase(a);   // (a copy this path no longer keeps)
    grab(a, n, buf->data());
}
bool b3scene_unchanged(std::uint32_t a, std::uint32_t n) {   // (synchronous capture only: the shadow is the worker's)
    if (defer().rec != nullptr) {
        static bool said = false;
        if (!said) { said = true; std::fprintf(stderr, "[B3SCENE] b3scene_unchanged in a deferred poll: use b3scene_texture\n"); }
        return false;
    }
    return same_except(a, n, 0, 0);
}
void b3scene_texture(std::uint32_t t) { texture(t); }
// b3live/hud_prewarm.h: guest bytes [a, a+n) (false: outside RAM); the game thread's, in a poll
bool b3scene_read(std::uint32_t a, std::uint8_t* out, std::uint32_t n) {
    Scene& s = scene();
    if (!ram(a, n)) return false;
    if (s.ram) { std::memcpy(out, s.ram + a, n); return true; }
    for (std::uint32_t k = 0; k < n; ++k) out[k] = s.read(s.memory, a + k);
    return true;
}
std::uint64_t b3scene_texture_grabs() { return scene().texture_grabs; }
void b3scene_poll_ns(std::uint64_t* hook, std::uint64_t* handover) { *hook = scene().hook_ns; *handover = scene().inproc_ns; }
std::uint32_t b3scene_u32(std::uint32_t a) { return u32(a); }
// docs/native-renderer.md: the front end's car (hud_capture.cpp's FECAR event), with the race cars' grab
void b3scene_grab_vehicle(std::uint32_t ep, std::uint32_t vp) { grab_vehicle(ep, vp); }

void b3gv::on_world_render(int idx, const b3gv::Memory& m) {
    if (idx != 1 || !b3gv::active()) return;
    auto rd = [&](std::uint32_t a, std::uint32_t n) -> const std::uint8_t* {
        return a >= 0x00100000U && a < kRamEnd && n <= kRamEnd - a ? m.bytes(a, n) : nullptr;
    };
    auto r32 = [&](std::uint32_t a) { std::uint32_t v = 0; if (const std::uint8_t* p = rd(a, 4)) std::memcpy(&v, p, 4); return v; };
    auto r8 = [&](std::uint32_t a) { const std::uint8_t* p = rd(a, 1); return p ? *p : std::uint8_t(0); };
    if (r32(0x51BA88U) != 0x51AEC0U) return;   // Is2PlayerSplitScreen
    constexpr std::uint32_t kWorld = 0x522660U, kTraffic = kWorld + 0x4DE0U;
    std::vector<std::uint8_t> out(16);
    std::uint32_t n = 0;
    auto put = [&](std::uint32_t a, std::uint8_t u, std::uint8_t f, std::uint8_t x) {
        const std::uint8_t e[8] = {std::uint8_t(a), std::uint8_t(a >> 8), std::uint8_t(a >> 16), std::uint8_t(a >> 24), u, f, x, 0};
        out.insert(out.end(), e, e + 8);
        ++n;
    };
    const std::uint32_t ncars = r32(kWorld + 0x12AD1CU);
    for (std::uint32_t i = 0; i < ncars && i < b3gv::kMaxRaceCars; ++i)
        if (const std::uint32_t car = r32(b3gv::race_car_slot(i)); rd(car, 0x27D0)) put(car, r8(car + 0x5A), r8(car + 0x5B), r8(car + 0x10A2));
    for (std::uint32_t k = 0; k < 0xFE; ++k) {
        const std::uint32_t tv = kTraffic + 0x127D0U + 0x180U * k;
        if ((r8(tv + 0x174) & 1) != 0) put(tv, r8(tv + 0xCA), r8(tv + 0xCB), r8(tv + 0x17A));
    }
    const std::uint32_t nph = r32(0x64517CU);
    for (std::uint32_t k = 0; k < nph && k < 67; ++k)
        if (const std::uint32_t ph = r32(kWorld + 0x122A10U + 4 * k); rd(ph, 0x2410)) put(ph, r8(ph + 0x13BA), r8(ph + 0x13BB), 0);
    const std::uint32_t head[4] = {0x31565348U, 0U, n, 0U};   // 'HSV1'; the poll is set when published
    std::memcpy(out.data(), head, 16);
    g_view1 = std::move(out);
}

void b3gv::set_host(const b3gv::Host& h) { g_host = h; }
const b3gv::Host& b3gv::host() { return g_host; }
const std::uint8_t* b3gv::record_so_far(std::size_t* bytes, std::uint32_t* runs) {
    const Scene& s = scene();
    const bool any = s.buf.size() >= 16;   // the body after the head
    *bytes = any ? s.buf.size() - 16 : 0;
    *runs = s.runs;
    return any ? s.buf.data() + 16 : s.buf.data();
}
bool b3gv::active() { const Scene& s = scene(); return s.out != nullptr || s.live != nullptr || s.inproc || s.hash_on; }

// Called once per retail poll with the guest memory (the adapter checked any RAM view it passes).
namespace {
// read at the first poll (phases_decide, from on_poll), not at static initialisation: the Vita sets its env.txt values
// after that (B3PORT_SCENE_PHASES=1 once printed nothing)
bool g_phases = false, g_phases_decided = false;
std::uint64_t g_phases_every = 1800;
void phases_decide() {
    g_phases_decided = true;
    const char* e = std::getenv("B3PORT_SCENE_PHASES");
    g_phases = e && *e == '1';
    if (const char* w = std::getenv("B3PORT_SCENE_PHASES_EVERY"); w && *w) g_phases_every = std::strtoull(w, nullptr, 10);
    const char* sb = std::getenv("B3PORT_SCENE_PHASES_SUB");
    g_sub = g_phases && sb && *sb == '1';
    const char* gp = std::getenv("B3PORT_SCENE_GRABPROF");
    g_grabprof = g_sub && gp && *gp == '1';
    if (const char* fa = std::getenv("B3PORT_SCENE_FASTALL"); fa && (*fa == '1' || *fa == '2')) {   // CAPHOOK
        g_fastall = *fa - '0';
        std::printf("[B3SCENE] CAPHOOK FASTALL %d (every game-thread grab of a deferred poll on the fast path)\n", g_fastall);
        std::fflush(stdout);
    }
    if (const char* fh = std::getenv("B3PORT_SCENE_FASTALL_HELPER"); fh && *fh == '1' && g_fastall != 0) {   // CAPHOOK
        g_fah = 1;
        std::printf("[B3SCENE] CAPHOOK FASTALL_HELPER 1 (the capture helper's small grabs on the fast path)\n");
        std::fflush(stdout);
    }
    if (const char* mb = std::getenv("B3PORT_SCENE_MIRROR_BITS"); mb && *mb == '1') {   // CAPHOOK
        g_mirror_bits = 1;
        std::printf("[B3SCENE] CAPHOOK MIRROR_BITS 1 (the mirror's blocks as bits: lookups only where it holds one)\n");
        std::fflush(stdout);
    }
    if (const char* fg = std::getenv("B3PORT_SCENE_FASTGRAB"); fg && *fg >= '1' && *fg <= '3') {
        g_fastgrab = *fg - '0';
        std::printf("[B3SCENE] CAP-CPU FASTGRAB %d (traffic / props walks on the game thread)\n", g_fastgrab);
        std::fflush(stdout);
    }
}
std::uint64_t g_phase_ns[8] = {}, g_phase_t = 0, g_phase_polls = 0, g_phase_first = 0;
std::uint64_t g_window_ns[8] = {}, g_window_polls = 0, g_window_first = 0;
std::uint64_t g_poll_vb = 0, g_window_first_vb = 0;   // the window's VBlanks (log only)
const char* const kPhaseNames[8] = {"cameras", "cars + track + traffic + props", "effects", "coronas", "contacts + post",
                                    "crash data + rest", "HUD (2D) publish", "hand-over"};
std::uint64_t g_window_grabs[8] = {}, g_phase_grab_at = 0;   // grab calls a phase, this window
void phase_mark(int k) {
    if (!g_phases) return;
    const std::uint64_t t = b3live::now_ns();
    if (k > 0) { g_phase_ns[k - 1] += t - g_phase_t; g_window_ns[k - 1] += t - g_phase_t; }
    g_phase_t = t;
    if (k > 0) g_window_grabs[k - 1] += g_grab_calls - g_phase_grab_at;
    g_phase_grab_at = g_grab_calls;
    if (Defer& d = defer(); d.rec != nullptr) {   // the bytes each phase copied
        if (k > 0) d.phase_bytes[k - 1] += d.rec->ops.size() - d.phase_at;
        d.phase_at = d.rec->ops.size();
    }
}
// one line: the polls covered, the mean whole capture per poll and each phase's mean per poll (us)
void phase_line(std::FILE* f, const char* what, std::uint64_t first, std::uint64_t polls, const std::uint64_t ns[8]) {
    static const char* const kShort[8] = {"cam", "cars", "fx", "cor", "cont", "crash", "hud", "hand"};
    std::uint64_t all = 0;
    for (int k = 0; k < 8; ++k) all += ns[k];
    const double d = polls ? double(polls) * 1e3 : 1.0;
    std::fprintf(f, "[B3SCENE] phases %s: %llu polls from %llu: %.1f us/poll |", what, static_cast<unsigned long long>(polls),
                 static_cast<unsigned long long>(first), double(all) / d);
    for (int k = 0; k < 8; ++k) std::fprintf(f, " %s %.1f", kShort[k], double(ns[k]) / d);
    std::fprintf(f, "\n");
    std::fflush(f);
}
void phase_poll_done(std::uint64_t poll) {
    if (!g_phases) return;
    if (g_phase_polls++ == 0) g_phase_first = poll;
    if (g_window_polls++ == 0) { g_window_first = poll; g_window_first_vb = g_poll_vb; }
    if (g_phases_every != 0 && g_window_polls >= g_phases_every) {
        phase_line(stdout, "window", g_window_first, g_window_polls, g_window_ns);
        std::printf("[B3SCENE] phases window vblanks: %llu-%llu\n", static_cast<unsigned long long>(g_window_first_vb),
                    static_cast<unsigned long long>(g_poll_vb));   // the window's first / last poll's VBlank
        if (g_fastall == 2)   // CAPHOOK FASTALL check
            std::printf("[B3SCENE] FASTALL check: %llu fast calls, %llu wrong\n", static_cast<unsigned long long>(g_fa_calls),
                        static_cast<unsigned long long>(g_fa_wrong));
        if (g_sub) {   // CRASH60-C B3PORT_SCENE_PHASES_SUB: the sub-phases and (B3PORT_SCENE_BIG=1) the large ranges
            sub_line(stdout, "window", g_window_first, g_window_polls, g_sub_win_ns, g_sub_win_bytes);
            if (g_grabprof) {   // CAP-CPU B3PORT_SCENE_GRABPROF: grab calls a poll per phase / sub-phase
                static const char* const kShort[8] = {"cam", "cars", "fx", "cor", "cont", "crash", "hud", "hand"};
                const double np = double(g_window_polls), nw = g_tr_walks ? double(g_tr_walks) : 1.0;
                std::printf("[B3SCENE] grabs window: %llu polls from %llu: grab calls/poll |", static_cast<unsigned long long>(g_window_polls),
                            static_cast<unsigned long long>(g_window_first));
                for (int k = 0; k < 8; ++k) std::printf(" %s %.1f", kShort[k], double(g_window_grabs[k]) / np);
                std::printf(" |");
                for (int k = 0; k < kSubs; ++k) std::printf(" %s %.1f", kSubShort[k], double(g_sub_win_grabs[k]) / np);
                std::printf(" | traffic a walk: probe %.1f us, walk %.1f us, active %.1f, grabs %.1f (%llu walks)\n",
                            double(g_tr_probe_ns) / nw / 1e3, double(g_tr_walk_ns) / nw / 1e3, double(g_tr_active) / nw,
                            double(g_tr_grabs) / nw, static_cast<unsigned long long>(g_tr_walks));
                std::fflush(stdout);
                for (int k = 0; k < 8; ++k) g_window_grabs[k] = 0;
                for (int k = 0; k < kSubs; ++k) g_sub_win_grabs[k] = 0;
                g_tr_probe_ns = g_tr_walk_ns = g_tr_active = g_tr_grabs = g_tr_walks = 0;
            }
            for (int k = 0; k < kSubs; ++k) g_sub_win_ns[k] = g_sub_win_bytes[k] = 0;
            big_window(g_window_first, g_window_polls);
        }
        if (const Defer& d = defer(); d.on) {   // the worker's side over the same window (polls it finished)
            static std::uint64_t ns0 = 0, n0 = 0, copied0 = 0, polls0 = 0, big0 = 0, sent0 = 0, ph0[8] = {};
            const std::uint64_t ns = d.work_ns.load(), n = d.worked.load();
            const double np = d.polls > polls0 ? double(d.polls - polls0) * 1024.0 : 1.0;
            // also the large ranges read / handed over and each phase's bytes copied, over the window
            std::printf("[B3SCENE] worker window: %llu polls: %.1f us/poll; the game thread copied %.1f KB/poll; large ranges "
                        "read %.1f, handed over %.1f KB/poll; KB/poll per phase:",
                        static_cast<unsigned long long>(n - n0), n > n0 ? double(ns - ns0) / double(n - n0) / 1e3 : 0.0,
                        double(d.op_bytes - copied0) / np, double(d.big_bytes - big0) / np, double(d.big_sent - sent0) / np);
            for (int k = 0; k < 8; ++k) std::printf(" %.1f", double(d.phase_bytes[k] - ph0[k]) / np);
            if (const Helper& h = helper(); h.on) {   // the helper's time and the game thread's wait for it
                static std::uint64_t hw0 = 0, hp0 = 0, hwait0 = 0;
                const std::uint64_t hw = h.work_ns.load(), hpn = h.polls > hp0 ? h.polls - hp0 : 1;
                std::printf("; helper %.1f us/poll, the game thread waited for it %.1f us/poll", double(hw - hw0) / double(hpn) / 1e3,
                            double(h.wait_ns - hwait0) / double(hpn) / 1e3);
                if (g_split) {   // the second helper (contact effects; the first's time above is the coronas')
                    static std::uint64_t h2w0 = 0;
                    const std::uint64_t h2w = helper2().work_ns.load();
                    std::printf("; CAP-SPLIT second helper %.1f us/poll", double(h2w - h2w0) / double(hpn) / 1e3);
                    h2w0 = h2w;
                }
                hw0 = hw;
                hp0 = h.polls;
                hwait0 = h.wait_ns;
            }
            std::printf("\n");
            std::fflush(stdout);
            ns0 = ns;
            n0 = n;
            copied0 = d.op_bytes;
            polls0 = d.polls;
            big0 = d.big_bytes;
            sent0 = d.big_sent;
            for (int k = 0; k < 8; ++k) ph0[k] = d.phase_bytes[k];
        }
        for (std::uint64_t& v : g_window_ns) v = 0;
        g_window_polls = 0;
    }
}
}  // namespace

// ---- the deferred capture's worker and handoff ----
namespace {
// The record (s.buf: head + body) to every output: the file, the hash, the ring, the in-process renderer.
void output(Scene& s, const std::uint32_t head[4], std::uint64_t stamp) {
    std::memcpy(s.buf.data(), head, 16);   // the record is s.buf whole
    if (s.out != nullptr) {
        std::fwrite(s.buf.data(), 1, s.buf.size(), s.out);
        ++s.records;
        s.bytes_written += s.buf.size();
        if (head[1] % 600U == 0U) std::fflush(s.out);
    }
    if (s.hash_on) s.hash_add(s.buf.data(), s.buf.size());
    // B3PORT_SCENE_HASH_LOG=<file>: each record's poll and FNV-1a 64 (where two streams first differ), and with
    // B3PORT_SCENE_HASH_RUNS=<poll> that record's runs (address, length, hash)
    static std::FILE* const hlog = [] { const char* e = std::getenv("B3PORT_SCENE_HASH_LOG"); return e && *e ? std::fopen(e, "w") : nullptr; }();
    if (hlog != nullptr) {
        auto fnv = [](const std::uint8_t* b, std::size_t n) {
            std::uint64_t h = 0xCBF29CE484222325ULL;
            for (std::size_t k = 0; k < n; ++k) { h ^= b[k]; h *= 0x100000001B3ULL; }
            return h;
        };
        std::fprintf(hlog, "%u %zu %016llx\n", head[1], s.buf.size(), static_cast<unsigned long long>(fnv(s.buf.data(), s.buf.size())));
        static const unsigned long runs_poll = [] { const char* e = std::getenv("B3PORT_SCENE_HASH_RUNS"); return e ? std::strtoul(e, nullptr, 10) : 0UL; }();
        if (runs_poll != 0 && head[1] == runs_poll)
            for (std::size_t at = 16; at + 8 <= s.buf.size();) {
                std::uint32_t ra, rl;
                std::memcpy(&ra, s.buf.data() + at, 4);
                std::memcpy(&rl, s.buf.data() + at + 4, 4);
                std::fprintf(hlog, "run %08x %u %016llx\n", ra, rl, static_cast<unsigned long long>(fnv(s.buf.data() + at + 8, rl)));
                at += 8 + rl;
            }
        if (head[1] % 600U == 0U) std::fflush(hlog);
    }
    if (s.live != nullptr) live_publish(s, head);
    if (s.inproc) inproc_publish(s, head, stamp);
}

// The ops [p, end) in order (process; also a third-helper list at its splice)
void walk_ops(Scene& s, Defer& d, const Snap& sn, const std::uint8_t* p, const std::uint8_t* const end) {
    while (p < end) {
        std::uint32_t h[4];
        std::memcpy(h, p, 16);
        if (h[0] == kOpGrab) {
            diff_append(s, h[1], h[1] + h[2], p + 16);
            p += 16 + std::size_t(h[2]);
            continue;
        }
        if (h[0] == kOpGrabRef) {   // the bytes from the referenced buffer, as kOpGrab's from the op list
            const auto& ref = sn.refs[h[3]];
            diff_append(s, h[1], h[1] + h[2], ref.first->data() + ref.second);
            p += 16;
            continue;
        }
        if (h[0] == kOpSplice && h[1] >= 1 && h[1] <= 3) {   // the third helper's list in its place
            if (sn.helper3_go != 0) helper_wait(sn.helper3_go, helper3());
            const Scene::Bytes& o = sn.ops4[h[1] - 1];
            walk_ops(s, d, sn, o.data(), o.data() + o.size());
            p += 16;
            continue;
        }
        if (h[0] == kOpSplice) {   // the helper's ops (plain grabs) in their place
            if (sn.helper_go != 0) helper_wait(sn.helper_go);   // the late join's ops2 complete first
            if (sn.helper2_go != 0) helper_wait(sn.helper2_go, helper2());   // CRASH-STEP SPLIT_DEFER: and ops3
            for (const std::uint8_t *q = sn.ops2.data(), *e2 = q + sn.ops2.size(); q < e2;) {
                std::uint32_t g[4];
                std::memcpy(g, q, 16);
                diff_append(s, g[1], g[1] + g[2], q + 16);
                q += 16 + std::size_t(g[2]);
            }
            // the second helper's ops (contact effects) right after the first's (coronas): today's order
            for (const std::uint8_t *q = sn.ops3.data(), *e3 = q + sn.ops3.size(); q < e3;) {
                std::uint32_t g[4];
                std::memcpy(g, q, 16);
                diff_append(s, g[1], g[1] + g[2], q + 16);
                q += 16 + std::size_t(g[2]);
            }
            p += 16;
            continue;
        }
        // a conditional op: decided on its first grab's copy (which covers the tested bytes)
        const std::uint32_t kind = h[0] >> 8;
        const std::uint8_t* q = p + 16;
        std::uint32_t g[4] = {0, 0, 0, 0};
        if (h[3] >= 16) std::memcpy(g, q, 16);
        const bool same = g[0] == kOpGrab && cond_same(s, kind, h[1], g[1], q + 16);
        if ((h[2] == kKnowSame && !same) || (h[2] == kKnowDiff && same))
            if (d.mismatches++ == 0) d.first_mismatch_poll = sn.poll;
        if (same) {
            p = q + h[3];
            continue;
        }
        if (kind == kCondTexture) ++s.texture_grabs;
        p = q;
    }
}
// One poll's snapshot into its record (the worker): the ops in order, as grab() would have run them at the poll.
void process(Scene& s, Defer& d, const Snap& sn) {
    const std::uint64_t t0 = b3live::now_ns();
    s.last_handover_ns = 0;
    s.buf.clear();
    s.buf.grow(16);
    s.runs = 0;
    walk_ops(s, d, sn, sn.ops.data(), sn.ops.data() + sn.ops.size());
    const std::uint32_t head[4] = {0x4B434954U, sn.poll, sn.vblank, s.runs};
    const std::size_t rec_bytes = s.buf.size();   // (the handoff may take the buffer itself)
    output(s, head, sn.stamp);
    if (s.time_polls)
        s.times.push_back({sn.poll, std::uint32_t(std::min<std::uint64_t>(sn.hook_ns, 0xFFFFFFFFu)),
                           std::uint32_t(std::min<std::uint64_t>(s.last_handover_ns, 0xFFFFFFFFu)), std::uint32_t(rec_bytes)});
    const std::uint64_t dt = b3live::now_ns() - t0;
    d.work_ns.fetch_add(dt, std::memory_order_relaxed);
    if (dt > d.work_max_ns.load(std::memory_order_relaxed)) d.work_max_ns.store(dt, std::memory_order_relaxed);
    d.worked.fetch_add(1, std::memory_order_relaxed);
}

// the worker must never take the game thread's core or time.
int env_int(const char* name, int dflt) {
    const char* e = std::getenv(name);
    return e != nullptr && *e != 0 ? std::atoi(e) : dflt;
}
// capc (the worker at priority 191 on core 2 beside the audio worker): B3NATIVE_CAPTURE_CORE=3 (the Vita default now)
// is the fourth core (SCE_KERNEL_CPU_MASK_USER_3, as livefeed.cpp's feed decoder; refused: core 2)
void worker_place() {
#if defined(__vita__)
#ifndef SCE_KERNEL_CPU_MASK_USER_3
#define SCE_KERNEL_CPU_MASK_USER_3 0x00080000   // (helper_place below)
#endif
    const b3live::CoreSpec spec = b3live::core_spec(std::getenv("B3NATIVE_CAPTURE_CORE"), "3");
    unsigned mask = spec.mask;
    const int down = env_int("B3NATIVE_CAPTURE_PRIO", 2);
    int at = env_int("B3NATIVE_CAPTURE_PRIO_AT", (mask & 0x20000u) ? 161 : (mask & 0x80000u) ? 159 : 0);
    if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) {
        const unsigned alt = (mask & 0x80000u) ? ((mask & ~0x80000u) | 0x40000u) : 0u;
        std::printf("[B3SCENE] capture worker: mask 0x%x refused, 0x%x instead\n", mask, alt);
        mask = alt && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(alt)) >= 0 ? alt : 0u;
        if (!(mask & 0x20000u)) at = 0;
    }
    if (at >= 64 && at <= 0xBF) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, at);
    else if (down > 0) {   // (a larger number is a lower priority; the user range ends at 0xBF)
        const int p = sceKernelGetThreadCurrentPriority();
        if (p > 0) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, std::min(p + down, 0xBF));
    }
    char ctext[16];
    std::printf("[B3SCENE] capture worker: core %s, priority %d\n", b3live::core_text(mask, ctext), sceKernelGetThreadCurrentPriority());
    b3live::thread_label("capture");   // the meter's thread map
#endif
}

void worker_main() {
    Scene& s = scene();
    Defer& d = defer();
    worker_place();
    t_worker = true;
    handover_decide(s);
    for (;;) {
        Snap* r = nullptr;
        if (!d.wake) {   // nap until a snapshot or the stop
            bool idle;
            {
                std::lock_guard<std::mutex> l(d.mu);
                idle = d.full.empty() && !d.stop;
            }
            if (idle) {
                std::this_thread::sleep_for(std::chrono::microseconds(500));
                continue;
            }
        }
        {
            std::unique_lock<std::mutex> l(d.mu);
            d.waiting = true;
            d.cv_full.wait(l, [&] { return !d.full.empty() || d.stop; });
            d.waiting = false;
            if (d.full.empty()) return;   // stopped, and every snapshot done
            r = d.full.front();
            d.full.pop_front();
            d.busy = true;
        }
        process(s, d, *r);
        r->refs.clear();   // the referenced buffers released
        {
            std::lock_guard<std::mutex> l(d.mu);
            d.free.push_back(r);
            d.busy = false;
        }
        if (d.wake || d.waiting_free) d.cv_free.notify_all();   // (a call only when the game thread waits)
    }
}

// the helper's core and priority on the Vita: B3NATIVE_CAPTURE_HELPER_CORE=<0..3> (default 3, the fourth core: the most
// room there in tests; refused: core 2; -1: no pin)
void helper_place(int k) {
#if defined(__vita__)
    // (the second helper, k 1, B3NATIVE_CAPTURE_SPLIT_CORE default 2 / B3NATIVE_CAPTURE_SPLIT_PRIO default 100) (the
    // third, k 2, B3NATIVE_CAPTURE_MORE_CORE default 3 / B3NATIVE_CAPTURE_MORE_PRIO default 100)
    int core = k == 0 ? env_int("B3NATIVE_CAPTURE_HELPER_CORE", 3) : k == 1 ? env_int("B3NATIVE_CAPTURE_SPLIT_CORE", 2)
                                                                       : env_int("B3NATIVE_CAPTURE_MORE_CORE", 3);
    const int prio = k == 0 ? env_int("B3NATIVE_CAPTURE_HELPER_PRIO", 100) : k == 1 ? env_int("B3NATIVE_CAPTURE_SPLIT_PRIO", 100)
                                                                             : env_int("B3NATIVE_CAPTURE_MORE_PRIO", 100);
    if (core == 3 && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, SCE_KERNEL_CPU_MASK_USER_3) < 0) core = 2;
    if (core >= 0 && core <= 2)
        sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, core == 0 ? SCE_KERNEL_CPU_MASK_USER_0
                                                                         : core == 1 ? SCE_KERNEL_CPU_MASK_USER_1
                                                                                     : SCE_KERNEL_CPU_MASK_USER_2);
    if (prio >= 64 && prio <= 0xBF) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio);
    if (k == 0) std::printf("[B3SCENE] capture helper (WP-G): core %d, priority %d\n", core, sceKernelGetThreadCurrentPriority());
    else if (k == 1) std::printf("[B3SCENE] CAP-SPLIT second capture helper (contact effects): core %d, priority %d\n", core, sceKernelGetThreadCurrentPriority());
    else std::printf("[B3SCENE] CAP-MORE third capture helper (traffic, props, skid marks): core %d, priority %d\n", core, sceKernelGetThreadCurrentPriority());
    b3live::thread_label(k == 0 ? "cap_helper" : k == 1 ? "cap_helper2" : "cap_helper3");   // the meter's thread map
#else
    (void)k;
#endif
}
// k 0: the helper (coronas + contact effects; the coronas only); k 1: CAP-SPLIT's second (contact effects)
void helper_main(int k) {
    Helper& h = k == 0 ? helper() : k == 1 ? helper2() : helper3();
    helper_place(k);
    t_helper = true;
    t_self = &h;
    std::uint64_t seen = 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> l(h.mu);
            h.cv_go.wait(l, [&] { return h.go != seen || h.stop; });
            if (h.stop) return;
            seen = h.go;
        }
        const std::uint64_t t0 = b3live::now_ns();
        if (k == 2) {   // the three sections, each into its own list
            Snap& r = *h.snap3;
            t_desc = g_more == 2 ? &h.desc : nullptr;
            h.out = &r.ops4[0];
            part_traffic();
            h.out = &r.ops4[1];
            part_props();
            h.out = &r.ops4[2];
            part_skid();
            t_desc = nullptr;
        } else {
            // CAPHOOK FASTALL_HELPER: this run's grabs on the fast path (the first helper alone)
            const bool fah = g_fah != 0 && g_fastall != 0 && k == 0 && !g_split && g_more == 0 && g_fa_ram != nullptr;
            if (fah) {
                g_fah_lo.store(fa_sp() - (kFaSpan - 4096), std::memory_order_relaxed);
                g_fah_on.store(true, std::memory_order_relaxed);
            }
            if (k == 0) grab_coronas();
            if (k == 1 || !g_split) grab_contact_effects();
            if (fah) g_fah_on.store(false, std::memory_order_relaxed);
        }
        h.work_ns.fetch_add(b3live::now_ns() - t0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> l(h.mu);
            h.done = seen;
        }
        h.cv_done.notify_all();   // (the game thread and, with the late join, the capture worker may wait)
    }
}
// The game thread: the helper on this poll's ops2 (after take_snap and ++seq); CAP-SPLIT: the second on its ops3.
void helper_go(Snap& r) {
    Helper& h = helper();
    r.helper2_go = 0;
    r.helper3_go = 0;
    for (auto& o : r.ops4) o.clear();
    if (g_more_poll) {   // the third helper on the traffic / props / skid marks
        Helper& h3 = helper3();
        h3.snap3 = &r;
        h3.ranges3.clear();
        h3.desc.clear();
        std::uint64_t go3;
        {
            std::lock_guard<std::mutex> l(h3.mu);
            go3 = ++h3.go;
        }
        r.helper3_go = go3;   // (the worker waits for it at its splices: the snapshot may be handed over before the join)
        h3.cv_go.notify_one();
    }
    if (g_split) {   // the second helper first (the contact effects: the longer part as a rule)
        Helper& h2 = helper2();
        r.ops3.clear();
        h2.out = &r.ops3;
        h2.ranges.clear();
        std::uint64_t go2;
        {
            std::lock_guard<std::mutex> l(h2.mu);
            go2 = ++h2.go;
        }
        if (h.defer_join) r.helper2_go = go2;   // CRASH-STEP SPLIT_DEFER: the worker waits for this run at the splice too
        h2.cv_go.notify_one();
    }
    r.ops2.clear();
    h.out = &r.ops2;
    h.ranges.clear();
    std::uint64_t go;
    {
        std::lock_guard<std::mutex> l(h.mu);
        go = ++h.go;
    }
    r.helper_go = h.late || h.defer_join ? go : 0;   // the worker waits for this run at the splice
    h.cv_go.notify_one();
}
// The helper's large-range counters into Defer's (at the join)
void helper_merge_stats(Helper& h) {
    Defer& d = defer();
    d.big_bytes += h.big_bytes;
    d.big_sent += h.big_sent;
    h.big_bytes = h.big_sent = 0;
    if (d.big_on)
        for (const auto& kv : h.big_stat) {
            Defer::BigStat& b = d.big_stat[kv.first];
            b.len = kv.second.len;
            b.polls += kv.second.polls;
            b.bytes += kv.second.bytes;
            b.sent += kv.second.sent;
        }
    h.big_stat.clear();
}
// The game thread, before the HUD section: wait for the helper (both), then its ops' mirror effects and its counters.
void helper_join() {
    Helper& h = helper();
    Helper* const h2 = g_split ? &helper2() : nullptr;
    bool waited = false;
    std::uint64_t t0 = 0;
    {
        std::unique_lock<std::mutex> l(h.mu);
        if (h.done != h.go) {
            waited = true;
            t0 = b3live::now_ns();
            h.cv_done.wait(l, [&] { return h.done == h.go; });
        }
    }
    if (h2 != nullptr) {
        std::unique_lock<std::mutex> l(h2->mu);
        if (h2->done != h2->go) {
            const std::uint64_t t1 = b3live::now_ns();
            if (!waited) {
                waited = true;
                t0 = t1;
            }
            h2->cv_done.wait(l, [&] { return h2->done == h2->go; });
            ++h2->waits;
            h2->wait_ns += b3live::now_ns() - t1;
        }
    }
    if (g_more_poll) {   // the third helper
        Helper& h3 = helper3();
        std::unique_lock<std::mutex> l(h3.mu);
        if (h3.done != h3.go) {
            const std::uint64_t t1 = b3live::now_ns();
            if (!waited) {
                waited = true;
                t0 = t1;
            }
            h3.cv_done.wait(l, [&] { return h3.done == h3.go; });
            ++h3.waits;
            h3.wait_ns += b3live::now_ns() - t1;
        }
    }
    if (waited) {
        ++h.waits;
        const std::uint64_t w = b3live::now_ns() - t0;
        h.wait_ns += w;
        if (b3live::game_waits::on()) b3live::game_waits::add(b3live::game_waits::kCapJoin, w);
    }
    ++h.polls;
    Scene& s = scene();
    for (std::size_t k = 0; k + 1 < h.ranges.size(); k += 2) mirror_after_op(h.ranges[k], h.ranges[k + 1], s.ram + h.ranges[k]);
    helper_merge_stats(h);
    if (h2 != nullptr) {   // the second's after the first's (each a grab of this poll's bytes)
        ++h2->polls;
        for (std::size_t k = 0; k + 1 < h2->ranges.size(); k += 2) mirror_after_op(h2->ranges[k], h2->ranges[k + 1], s.ram + h2->ranges[k]);
        helper_merge_stats(*h2);
    }
    if (g_more_poll) {   // the third's mirror effects in op order (after the others': its sections come first
        Helper& h3 = helper3();   // in the op list, but the guest is stopped
        ++h3.polls;
        Defer& d = defer();
        for (std::size_t k = 0; k + 2 < h3.ranges3.size(); k += 3) {
            const std::uint32_t lo = h3.ranges3[k], hi = h3.ranges3[k + 1], mode = h3.ranges3[k + 2];
            if (mode == 2) {
                mirror_tested(hi, lo);
                continue;
            }
            const int cond0 = d.cond;
            d.cond = mode == 1 ? 1 : 0;   // (1: an uncertain conditional's body: the blocks forgotten)
            mirror_after_op(lo, hi, s.ram + lo);
            d.cond = cond0;
        }
        helper_merge_stats(h3);
        if (g_more == 2) {   // =2: the three sections walked again here, dry, and compared with the helper's walk
            std::vector<std::uint64_t> mine;
            mine.reserve(h3.desc.size());
            t_desc = &mine;
            t_dry = true;
            part_traffic();
            part_props();
            part_skid();
            t_dry = false;
            t_desc = nullptr;
            ++g_more_checked;
            if (mine != h3.desc && g_more_differ++ == 0) g_more_first_differ = d.seq;
        }
    }
}
// B3NATIVE_CAPTURE_LATE_JOIN: the join of the poll before, at the next poll's start (its ++seq and the helper's next
// run) or at the end.
void helper_join_late() {
    Helper& h = helper();
    Snap* const r = h.pending;
    if (r == nullptr) return;
    h.pending = nullptr;
    {
        std::unique_lock<std::mutex> l(h.mu);
        if (h.done != h.go) {
            ++h.waits;
            const std::uint64_t t0 = b3live::now_ns();
            h.cv_done.wait(l, [&] { return h.done == h.go; });
            const std::uint64_t w = b3live::now_ns() - t0;
            h.wait_ns += w;
            if (b3live::game_waits::on()) b3live::game_waits::add(b3live::game_waits::kCapJoin, w);
        }
    }
    ++h.polls;
    Defer& d = defer();
    d.after_splice = false;
    for (const std::uint8_t *q = r->ops2.data(), *e = q + r->ops2.size(); q < e;) {   // (plain grabs only: record_op's)
        std::uint32_t g[4];
        std::memcpy(g, q, 16);
        mirror_after_op(g[1], g[1] + g[2], q + 16);
        q += 16 + std::size_t(g[2]);
    }
    d.op_bytes += r->ops2.size();   // (the snapshot's ops were counted at its handoff)
    d.op_max = std::max<std::uint64_t>(d.op_max, r->ops.size() + r->ops2.size());
    if (g_phases) d.phase_bytes[3] += r->ops2.size();
    d.big_bytes += h.big_bytes;
    d.big_sent += h.big_sent;
    h.big_bytes = h.big_sent = 0;
    if (d.big_on)
        for (const auto& kv : h.big_stat) {
            Defer::BigStat& b = d.big_stat[kv.first];
            b.len = kv.second.len;
            b.polls += kv.second.polls;
            b.bytes += kv.second.bytes;
            b.sent += kv.second.sent;
        }
    h.big_stat.clear();
}

// At the first poll: deferred unless B3PORT_SCENE_DEFER=0, the replay's override is set, the adapter gives no RAM view
// (the mirror reads it) or the renderer cannot take the poll number on the game thread (photo mode's game time).
void defer_start(const Scene& s) {
    Defer& d = defer();
    d.decided = true;
    const char* e = std::getenv("B3PORT_SCENE_DEFER");
    const char* why = e && *e == '0'                                 ? "B3PORT_SCENE_DEFER=0"
                      : b3hud_overridden()                           ? "the HUD publish is overridden (replay)"
                      : s.ram == nullptr                             ? "no RAM view"
                      : s.inproc && s.render.game_poll == nullptr    ? "the renderer has no b3r_game_poll"
                                                                     : nullptr;
    if (why != nullptr) {
        std::fprintf(stderr, "[B3SCENE] synchronous capture (%s)\n", why);
        return;
    }
    const char* c = std::getenv("B3PORT_SCENE_DEFER_CHECK");
    d.check = c && *c == '1';
    for (int k = 0; k < 4; ++k) d.free.push_back(new Snap);
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
    d.wake = env_int("B3NATIVE_CAPTURE_WAKE", 0) != 0;
    d.snap_max = std::clamp(env_int("B3NATIVE_CAPTURE_SNAPS", 6), 4, 16);
#else
    d.wake = env_int("B3NATIVE_CAPTURE_WAKE", 1) != 0;
    d.snap_max = std::clamp(env_int("B3NATIVE_CAPTURE_SNAPS", 4), 4, 16);
#endif
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
    constexpr int kHelperDefault = 1, kPfDefault = 512;
#else
    constexpr int kHelperDefault = 0, kPfDefault = 0;
#endif
    g_capture_pf = std::uint32_t(std::clamp(env_int("B3NATIVE_CAPTURE_PF", kPfDefault), 0, 4096)) & ~31U;
    Helper& h = helper();
    h.on = env_int("B3NATIVE_CAPTURE_HELPER", kHelperDefault) != 0;
    h.late = h.on && env_int("B3NATIVE_CAPTURE_LATE_JOIN", 0) != 0;   // L60 WP-6 (default off)
    // B3NATIVE_CAPTURE_SPLIT_DEFER=1, default 0: CAP-SPLIT and PILEUP-B's join deferral together (each alone
    // record-exact; together the worker's splice waits for both helpers' runs: Snap::helper2_go)
    const bool split_defer = env_int("B3NATIVE_CAPTURE_SPLIT_DEFER", 0) != 0;
    const bool split_asked = split_defer || env_int("B3NATIVE_CAPTURE_SPLIT", 0) != 0;   // default off
    g_split = h.on && !h.late && split_asked;
    // default off: not with LATE_JOIN (the join a poll later) nor CAP-SPLIT unless SPLIT_DEFER asks for both
    const bool defer_asked = split_defer || env_int("B3NATIVE_CAPTURE_JOIN_DEFER", 0) != 0;
    h.defer_join = h.on && !h.late && (!g_split || split_defer) && defer_asked;
    // default 0: not with LATE_JOIN (its join a poll later)
    const int more_asked = std::clamp(env_int("B3NATIVE_CAPTURE_MORE", 0), 0, 2);
    g_more = h.on && !h.late ? more_asked : 0;
    d.worker = std::thread(worker_main);
    if (h.on) h.th = std::thread(helper_main, 0);
    if (g_more) {
        Helper& h3 = helper3();
        h3.on = true;
        h3.th = std::thread(helper_main, 2);
    }
    if (g_split) {
        Helper& h2 = helper2();
        h2.on = true;
        h2.th = std::thread(helper_main, 1);
    }
    d.on = true;
    std::fprintf(stderr, "[B3SCENE] deferred capture: the game thread copies, a worker diffs and hands over%s\n",
                 d.check ? " (B3PORT_SCENE_DEFER_CHECK: every test handed to the worker)" : "");
    std::printf("[B3SCENE] capture helper (WP-G, B3NATIVE_CAPTURE_HELPER): %s; prefetch (B3NATIVE_CAPTURE_PF) %u; L60 WP-6 late join"
                " (B3NATIVE_CAPTURE_LATE_JOIN) %d\n",
                h.on ? "on (coronas + contact effects on a helper thread during the poll)" : "off", unsigned(g_capture_pf), h.late ? 1 : 0);
    if (h.defer_join)
        std::printf("[B3SCENE] PILEUP-B join deferral (B3NATIVE_CAPTURE_JOIN_DEFER 1): the capture helper joined at the poll's end (after"
                    " the HUD section and the hand-over; the guest still stopped)\n");
    else if (defer_asked)
        std::printf("[B3SCENE] PILEUP-B join deferral (B3NATIVE_CAPTURE_JOIN_DEFER 1) ignored: %s\n",
                    !h.on ? "no capture helper (B3NATIVE_CAPTURE_HELPER 0)"
                    : h.late ? "B3NATIVE_CAPTURE_LATE_JOIN 1" : "B3NATIVE_CAPTURE_SPLIT 1");
    if (g_split)
        std::printf("[B3SCENE] CAP-SPLIT (B3NATIVE_CAPTURE_SPLIT 1): two capture helpers, coronas on the first, contact effects on the"
                    " second, joined together %s\n", h.defer_join ? "at the poll's end (CRASH-STEP B3NATIVE_CAPTURE_SPLIT_DEFER 1)"
                                                             : "before the HUD");
    if (g_more)
        std::printf("[B3SCENE] CAP-MORE (B3NATIVE_CAPTURE_MORE %d): the traffic vehicles, the props and the skid marks on a third capture"
                    " helper, each spliced in at its place%s\n", g_more, g_more == 2 ? " (=2: a dry walk at each join compared)" : "");
    else if (more_asked)
        std::printf("[B3SCENE] CAP-MORE (B3NATIVE_CAPTURE_MORE %d) ignored: %s\n", more_asked,
                    !h.on ? "no capture helper (B3NATIVE_CAPTURE_HELPER 0)" : "B3NATIVE_CAPTURE_LATE_JOIN 1");
    if (g_split) {
    } else if (split_asked)
        std::printf("[B3SCENE] CAP-SPLIT (B3NATIVE_CAPTURE_SPLIT 1) ignored: %s\n",
                    !h.on ? "no capture helper (B3NATIVE_CAPTURE_HELPER 0)" : "B3NATIVE_CAPTURE_LATE_JOIN 1 (not record-exact)");
    std::fflush(stdout);
}

Snap* take_snap(Defer& d) {
    std::unique_lock<std::mutex> l(d.mu);
    if (d.free.empty() && d.snaps < d.snap_max) {   // one more in flight rather than wait
        ++d.snaps;
        return new Snap;
    }
    if (d.free.empty()) {   // the worker is snap_max polls behind: wait for it (the stream drops nothing)
        ++d.waits;
        const std::uint64_t t0 = b3live::now_ns();
        d.waiting_free = true;
        d.cv_free.wait(l, [&] { return !d.free.empty(); });
        d.waiting_free = false;
        const std::uint64_t w = b3live::now_ns() - t0;
        d.wait_ns += w;
        if (b3live::game_waits::on()) b3live::game_waits::add(b3live::game_waits::kCapQueue, w);
    }
    Snap* r = d.free.front();
    d.free.pop_front();
    return r;
}

void push_snap(Defer& d, Snap* r) {
    bool wake;
    {
        std::lock_guard<std::mutex> l(d.mu);
        d.full.push_back(r);
        wake = d.wake && d.waiting;   // (a busy worker takes it from the queue without a wake-up; a napping one looks)
    }
    if (wake) d.cv_full.notify_one();
}

void defer_line(std::FILE* f) {
    const Defer& d = defer();
    const std::uint64_t n = d.polls ? d.polls : 1, w = d.worked.load() ? d.worked.load() : 1;
    std::fprintf(f, "[B3SCENE] deferred: %llu polls, %.1f KB copied a poll (max %.1f KB); the game thread waited for the worker %llu"
                 " times (%.1f ms); worker %.1f us a poll (max %.1f us); tests: %llu unchanged by the mirror, %llu changed, %llu"
                 " to the worker; %llu mismatches",
                 static_cast<unsigned long long>(d.polls), double(d.op_bytes) / double(n) / 1024.0, double(d.op_max) / 1024.0,
                 static_cast<unsigned long long>(d.waits), double(d.wait_ns) * 1e-6, double(d.work_ns.load()) / double(w) / 1e3,
                 double(d.work_max_ns.load()) / 1e3, static_cast<unsigned long long>(d.rec_same), static_cast<unsigned long long>(d.rec_diff),
                 static_cast<unsigned long long>(d.rec_not), static_cast<unsigned long long>(d.mismatches));
    if (d.mismatches) std::fprintf(f, " (first at poll %llu)", static_cast<unsigned long long>(d.first_mismatch_poll));
    std::fprintf(f, "\n");
    std::fprintf(f, "[B3SCENE] deferred: large ranges %.1f KB a poll, %.1f KB of it handed over; FE-3: %llu ops by reference, %.1f KB a"
                 " poll handed over without a copy\n", double(d.big_bytes) / double(n) / 1024.0, double(d.big_sent) / double(n) / 1024.0,
                 static_cast<unsigned long long>(d.ref_ops), double(d.ref_bytes) / double(n) / 1024.0);
    std::fprintf(f, "[B3SCENE] capture hand-over: %s, %d snapshots in flight at most (of %d)\n",
                 d.wake ? "wake-up calls" : "no wake-up calls (the worker naps)", d.snaps, d.snap_max);
    if (const Helper& h = helper(); h.on) {
        const double hp = h.polls ? double(h.polls) : 1.0;
        std::fprintf(f, "[B3SCENE] capture helper (WP-G): %llu polls, %.1f us a poll on the helper; the game thread waited for it %llu"
                     " times (%.1f us a poll); %llu range addresses on both threads (poisoned)\n",
                     static_cast<unsigned long long>(h.polls), double(h.work_ns.load()) / hp / 1e3, static_cast<unsigned long long>(h.waits),
                     double(h.wait_ns) / hp / 1e3, static_cast<unsigned long long>(h.collisions));
        if (g_split) {   // the first's time is the coronas' alone (helper2() not made with the switch off)
            const Helper& h2 = helper2();
            const double hp2 = h2.polls ? double(h2.polls) : 1.0;
            std::fprintf(f, "[B3SCENE] CAP-SPLIT second helper (contact effects): %llu polls, %.1f us a poll on it (the first, coronas:"
                         " %.1f us); the game thread still waited for it after the first %llu times (%.1f us a poll)\n",
                         static_cast<unsigned long long>(h2.polls), double(h2.work_ns.load()) / hp2 / 1e3, double(h.work_ns.load()) / hp / 1e3,
                         static_cast<unsigned long long>(h2.waits), double(h2.wait_ns) / hp2 / 1e3);
        }
        if (h.defer_join)
            std::fprintf(f, "[B3SCENE] PILEUP-B join deferral (B3NATIVE_CAPTURE_JOIN_DEFER 1): joined at the poll's end; the capture worker"
                         " waited for the helper at %llu splices (%.1f us a poll); %llu tests after the splice called changed -> to the worker\n",
                         static_cast<unsigned long long>(h.worker_waits.load()), double(h.worker_wait_ns.load()) / hp / 1e3,
                         static_cast<unsigned long long>(h.downgraded));
        if (g_more) {
            const Helper& h3 = helper3();
            const double hp3 = h3.polls ? double(h3.polls) : 1.0;
            std::fprintf(f, "[B3SCENE] CAP-MORE third helper (traffic, props, skid marks): %llu polls, %.1f us a poll on it; the game thread"
                         " still waited for it after the others %llu times (%.1f us a poll); the worker waited for it at %llu splices"
                         " (%.1f us a poll); check (=2): %llu polls compared, %llu differ (first at seq %llu)\n",
                         static_cast<unsigned long long>(h3.polls), double(h3.work_ns.load()) / hp3 / 1e3, static_cast<unsigned long long>(h3.waits),
                         double(h3.wait_ns) / hp3 / 1e3, static_cast<unsigned long long>(h3.worker_waits.load()),
                         double(h3.worker_wait_ns.load()) / hp3 / 1e3, static_cast<unsigned long long>(g_more_checked),
                         static_cast<unsigned long long>(g_more_differ), static_cast<unsigned long long>(g_more_first_differ));
        }
        if (h.defer_join && g_split)   // CRASH-STEP SPLIT_DEFER: the worker's waits for the second helper
            std::fprintf(f, "[B3SCENE] CRASH-STEP SPLIT_DEFER (B3NATIVE_CAPTURE_SPLIT_DEFER 1): the capture worker waited for the second"
                         " helper at %llu splices (%.1f us a poll)\n", static_cast<unsigned long long>(helper2().worker_waits.load()),
                         double(helper2().worker_wait_ns.load()) / hp / 1e3);
        if (h.late)
            std::fprintf(f, "[B3SCENE] L60 WP-6 late join (B3NATIVE_CAPTURE_LATE_JOIN 1): joined at the next poll's start; the capture worker"
                         " waited for the helper at %llu splices (%.1f us a poll); %llu tests after the splice called changed -> to the worker\n",
                         static_cast<unsigned long long>(h.worker_waits.load()), double(h.worker_wait_ns.load()) / hp / 1e3,
                         static_cast<unsigned long long>(h.downgraded));
    }
    if (d.big_on) {   // B3PORT_SCENE_BIG=1: the ranges by bytes read
        std::vector<std::pair<std::uint32_t, Defer::BigStat>> v(d.big_stat.begin(), d.big_stat.end());
        std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second.bytes > y.second.bytes; });
        for (std::size_t k = 0; k < v.size() && k < 60; ++k)
            std::fprintf(f, "[B3SCENE] big %08X len %u: %llu polls, %.1f KB a poll read, %.1f KB a poll handed over\n", v[k].first, v[k].second.len,
                         static_cast<unsigned long long>(v[k].second.polls), double(v[k].second.bytes) / double(n) / 1024.0,
                         double(v[k].second.sent) / double(n) / 1024.0);
    }
    std::fprintf(f, "[B3SCENE] deferred tests by kind (raster, emitter): changed %llu %llu, to the worker %llu %llu", static_cast<unsigned long long>(d.diff_kind[0]),
                 static_cast<unsigned long long>(d.diff_kind[1]), static_cast<unsigned long long>(d.not_kind[0]), static_cast<unsigned long long>(d.not_kind[1]));
    if (d.phase_at != 0 || d.phase_bytes[0] != 0) {
        std::fprintf(f, "; KB copied a poll per phase:");
        for (int k = 0; k < 8; ++k) std::fprintf(f, " %.1f", double(d.phase_bytes[k]) / double(n) / 1024.0);
        std::fprintf(f, "; hand-over: game_poll %.1f us, push %.1f us a poll", double(d.hand_poll_ns) / double(n) / 1e3, double(d.hand_push_ns) / double(n) / 1e3);
    }
    std::fprintf(f, "\n");
    std::fflush(f);
}

// The end: the worker finishes every snapshot handed to it and stops.
void defer_stop() {
    Defer& d = defer();
    if (!d.on) return;
    helper_join_late();   // the last poll's helper run (its counters; the worker waits for it at the splice anyway)
    {
        std::lock_guard<std::mutex> l(d.mu);
        d.stop = true;
    }
    d.cv_full.notify_all();
    d.worker.join();
    d.on = false;
    if (Helper& h = helper(); h.on && h.th.joinable()) {
        {
            std::lock_guard<std::mutex> l(h.mu);
            h.stop = true;
        }
        h.cv_go.notify_all();
        h.th.join();
    }
    if (Helper* const h2p = g_split ? &helper2() : nullptr; h2p != nullptr && h2p->th.joinable()) {
        Helper& h2 = *h2p;
        {
            std::lock_guard<std::mutex> l(h2.mu);
            h2.stop = true;
        }
        h2.cv_go.notify_all();
        h2.th.join();
    }
    if (Helper* const h3p = g_more ? &helper3() : nullptr; h3p != nullptr && h3p->th.joinable()) {
        {
            std::lock_guard<std::mutex> l(h3p->mu);
            h3p->stop = true;
        }
        h3p->cv_go.notify_all();
        h3p->th.join();
    }
    for (std::FILE* f : {stderr, stdout}) defer_line(f);
    if (const Handover& ho = handover(); ho.on)
        for (std::FILE* f : {stderr, stdout}) {
            std::fprintf(f, "[B3SCENE] L60 WP-6 feed handover (B3NATIVE_FEED_HANDOVER 1): %llu records handed over whole (%llu dropped by the"
                         " queue), the next buffer a released block %llu times, a new one %llu; %llu records copied (keyframes, WP-F)\n",
                         static_cast<unsigned long long>(ho.blocks), static_cast<unsigned long long>(ho.dropped),
                         static_cast<unsigned long long>(ho.reused), static_cast<unsigned long long>(ho.fresh),
                         static_cast<unsigned long long>(ho.copied));
            std::fflush(f);
        }
}

// ---- drift harness (native mode): the race-tick tag ----
// B3PORT_SCENE_TAGS=<file>: one line "<poll> <vblank> <race> <sim>" for each poll in a race, sim the game tick of the
// race probe
std::uint64_t (*g_race_tag)() = nullptr;
std::FILE* g_tags = nullptr;
bool g_tags_decided = false;
void tag_poll(std::uint64_t poll, std::uint64_t vblank) {
    if (!g_tags_decided) {
        g_tags_decided = true;
        if (const char* e = std::getenv("B3PORT_SCENE_TAGS"); e != nullptr && *e != 0) {
            g_tags = std::fopen(e, "w");
            if (g_tags != nullptr) std::fprintf(g_tags, "# scene tags: poll vblank race sim (%s)\n", g_race_tag ? "race probe on" : "no race probe");
        }
    }
    if (g_tags == nullptr || g_race_tag == nullptr) return;
    const std::uint64_t t = g_race_tag();
    if (t == ~0ull) return;
    std::fprintf(g_tags, "%llu %llu %u %u\n", static_cast<unsigned long long>(poll), static_cast<unsigned long long>(vblank),
                 unsigned(t >> 32), unsigned(t & 0xFFFFFFFFu));
}
// ---- end drift harness ----
}  // namespace

extern "C" void b3gv_set_race_tag_source(std::uint64_t (*fn)()) { g_race_tag = fn; }   // drift harness (native_play)

void b3gv::on_poll(std::uint64_t poll, std::uint64_t vblank, const b3gv::Memory& m) {
    tag_poll(poll, vblank);   // drift harness: B3PORT_SCENE_TAGS
    g_poll_vb = vblank;   // B3PORT_SCENE_PHASES' window VBlanks (log only)
    if (!g_phases_decided) phases_decide();
    Scene& s = scene();
    if (s.out == nullptr && s.live == nullptr && !s.inproc && !s.hash_on) return;
    const std::uint64_t hook_t0 = s.inproc || s.time_polls ? b3live::now_ns() : 0;
    s.read = m.read_u8;
    s.memory = m.ctx;
    s.ram = m.ram != nullptr && m.ram_size >= kRamEnd ? m.ram : nullptr;
    s.ram_size = s.ram ? kRamEnd : 0;
    if (s.ram == nullptr && s.read == nullptr) {
        std::fprintf(stderr, "[B3SCENE] on_poll without guest memory\n");
        std::fflush(stderr);
        std::abort();
    }
    Defer& d = defer();
    if (!d.decided) defer_start(s);
    if (d.on && s.ram == nullptr) {   // (the mirror reads the RAM view; the native adapter always gives one)
        std::fprintf(stderr, "[B3SCENE] a deferred poll without a RAM view\n");
        std::fflush(stderr);
        std::abort();
    }
    if (d.on) helper_join_late();   // the poll before's helper run (done long ago as a rule)
    Snap* const r = d.on ? take_snap(d) : nullptr;   // this poll's snapshot (null: synchronous)
    if (r != nullptr) {
        r->ops.clear();
        r->ops2.clear();
        r->ops3.clear();   // (empty with the switch off)
        r->refs.clear();
        d.rec = r;
        ++d.seq;
    } else {
        s.last_handover_ns = 0;
        s.buf.clear();
        s.buf.grow(16);   // the head's place (written below)
        s.runs = 0;
    }
    // CAPHOOK FASTALL: the game thread's grabs on the fast path from here to the handoff (set before the helpers start)
    if (g_fastall != 0 && r != nullptr && s.ram != nullptr && g_more == 0 && g_fastgrab != 2) {
        g_fa_ram = s.ram;
        g_fa_snap = r;
        g_fa_lo = fa_sp() - (kFaSpan - 4096);
        g_fa_on.store(true, std::memory_order_relaxed);
    }
    const bool helped = r != nullptr && helper().on;   // coronas + contact effects on the helper from here
    g_more_poll = helped && g_more != 0;   // traffic / props / skid marks on the third helper
    if (helped) helper_go(*r);
    phase_mark(0);

    constexpr std::uint32_t kWorld = 0x522660U, kGm = 0x665EC0U;
    grab(0x51BA80U, 0x50);                  // CB3Game frame fields
    grab(kWorld, 0x60);                     // world timer
    grab(0x4B9D80U, 0x20);                  // kRightAxis, kAtAxis
    grab(0x4C4950U, 0x20);                  // kXAxisVector, kYAxisVector (traffic wheel spin / steer axes)
    grab(kGm, 0x3C0);                       // graphics manager: viewports, params, open viewport
    grab(kGm + 0x470U, 4 * 0x230);          // camera records
    for (std::uint32_t vp : {0x90U, 0x130U, 0x310U}) {
        const std::uint32_t cam = u32(kGm + vp + 0x68U);
        if (ram(cam, 0x40)) grab(cam, 0x40);
        const std::uint32_t rwcam = u32(kGm + vp + 0x58U);   // RwCamera; its RwFrame (+0x4) holds the matrix CGtViewport::Update wrote
        if (ram(rwcam, 0xA0)) {
            grab(rwcam, 0xA0);
            if (const std::uint32_t frame = u32(rwcam + 4); ram(frame, 0x90)) grab(frame, 0x90);
        }
    }
    phase_mark(1);
    sub_start();   // CRASH60-C B3PORT_SCENE_PHASES_SUB
    // race cars
    grab(kWorld + 0x12AD1CU, 0x24);
    const std::uint32_t ncars = u32(kWorld + 0x12AD1CU);
    if (ncars > 6) grab(b3gv::kMoreCars, 4 * (b3gv::kMaxRaceCars - 6));   // MORE RIVALS: cars 7 and 8
    for (std::uint32_t i = 0; i < ncars && i < b3gv::kMaxRaceCars; ++i) {
        const std::uint32_t car = u32(b3gv::race_car_slot(i));
        if (!ram(car, 0x27D0)) continue;
        grab_vehicle(car, car + 0x80);
        grab(car + 0x18E0, 0xC0);
    }
    sub_mark(0);   // cars.rc
    // streamed track 0 and its resident blocks; split1 (docs/native-renderer.md): in a 2-player split screen
    // (Is2PlayerSplitScreen: *0x51BA88 == 0x51AEC0) also streamed track 1, gWorld+0x12A514
    const bool split = u32(0x51BA88U) == 0x51AEC0U;
    for (std::uint32_t idx = 0; idx < (split ? 2U : 1U); ++idx) {
        const std::uint32_t st = kWorld + 0x12A348U + 0x1CCU * idx;
        grab(st, 0x1CC);
        for (std::uint32_t j = 0; j < 17; ++j) {
            for (std::uint32_t slot : {0x7CU, 0xC4U}) {
                const std::uint32_t blk = u32(st + slot + 4 * j);
                if (ram(blk, 0x60)) grab(blk, 0x60);   // +0x04 unit index, +0x58 0 = high / 1 = LOD block
            }
        }
        if (const std::uint32_t cur = u32(st + 0x1C4); ram(cur, 0x60)) grab(cur, 0x60);
        if (const std::uint32_t bk = u32(st + 0x1C8); ram(bk, 0x70)) grab(bk + 0x60, 0x10);
        if (idx == 1)
            if (const std::uint32_t view = u32(st + 0x1C); view < 2) grab(kWorld + 0x12AD50U + 0x27D0U * view + 0x18E0U, 0x10);
    }
    // static track
    grab(0x64C990U, 0x10);
    if (const std::uint32_t g = u32(0x64C994U); ram(g, 0x60)) grab(g, 0x60);
    sub_mark(1);   // cars.trk
    // traffic: per race car the list of traffic vehicles Draw walks (u8 indices, 0xFE per car from +0x35C24, counts u8
    // at +0x36350 + car), and the player's race-car index (gWorld + 0x12AD50 + 0x19AC) that picks the list
    //                                                                                    [L Draw__16CB3TrafficSystem 0x3078F0]
    grab(kWorld + 0x4DE0U + 0x35C20U, 0x740);
    grab(kWorld + 0x12AD50U + 0x19ACU, 4);
    if (split) grab(kWorld + 0x12AD50U + 0x27D0U + 0x19ACU, 4);   // player 2's (CB3TrafficSystem::Draw(1))
    if (split) {   // player 2's camera manager's IsPlayerVisible inputs (as player 1's in grab_effects)
        constexpr std::uint32_t kPcm2 = 0x4EE040U + 0x28E00U + 0xBB0U;
        grab(kPcm2 + 0x9E0, 0x30);
        grab(kPcm2 + 0xB80, 0x10);
        if (const std::uint32_t o = u32(kPcm2 + 0x9E0); ram(o, 0xB90)) grab(o + 0xB80, 0x10);
    }
    // view 1's results from the last frame drawn before this poll.
    if (split && !g_view1.empty()) {
        const std::uint32_t p = std::uint32_t(poll);
        std::memcpy(g_view1.data() + 4, &p, 4);
        grab(kHostView1Base, std::uint32_t(g_view1.size()), g_view1.data());
    }
    if (!split) g_view1.clear();
    if (g_more_poll) {   // the traffic vehicles on the third helper, spliced in here
        const std::uint32_t sp[4] = {kOpSplice, 1, 0, 0};
        std::memcpy(r->ops.grow(16), sp, 16);
        d.after_splice = true;
    } else {
        part_traffic();
    }
    sub_mark(2);   // cars.tr
    // crashed (physics) vehicles
    grab(0x64517CU, 4);
    const std::uint32_t nph = u32(0x64517CU);
    grab(kWorld + 0x122A10U, 4 * (nph < 67 ? nph : 67));
    for (std::uint32_t k = 0; k < nph && k < 67; ++k) {
        const std::uint32_t ph = u32(kWorld + 0x122A10U + 4 * k);
        if (!ram(ph, 0x2410)) continue;
        grab(ph + 0x200, 0x10);             // +0x204: the matrix Draw measures the 275 m cull from
        grab_vehicle(ph + 0x1360, ph + 0x13E0);
        grab(ph + 0x2400, 0x10);
    }
    sub_mark(3);   // cars.crash

    // props: the prop manager, its per-unit CB3Prop lists (state 2 = not drawn), the dynamic props' placements, and the
    // prop bodies in use
    constexpr std::uint32_t kProps = 0x64A854U, kPhys = 0x55EF70U;
    if (g_more_poll) {   // the props on the third helper, spliced in here
        const std::uint32_t sp[4] = {kOpSplice, 2, 0, 0};
        std::memcpy(r->ops.grow(16), sp, 16);
        d.after_splice = true;
    } else {
        part_props();
    }
    sub_mark(4);   // cars.props
    grab(kPhys + 0xE9218U, 0x10);
    // the body parts in use (CB3PhysicsManager +0xD2900, 64 of 0x4E0, the 64-bit use mask +0xE9218)
    for (std::uint32_t k = 0; k < 64; ++k) {
        const std::uint32_t word = u32(kPhys + 0xE9218U + 4U * (k >> 5));
        if (!((word >> (k & 31)) & 1U)) continue;
        const std::uint32_t part = kPhys + 0xD2900U + 0x4E0U * k;
        grab(part + 0x2B0, 0x10);
        if (u8(part + 0x2BA) != 2) continue;
        grab(part + 0x204, 4);
        if (const std::uint32_t m = u32(part + 0x204); ram(m, 0x40)) grab(m, 0x40);
        if (const std::uint32_t host = u32(part + 0x2B0); ram(host + 0xCC4, 4)) grab(host + 0xCC4, 4);
    }
    sub_mark(5);   // cars.parts
    if (const std::uint32_t game = u32(0x51BA88U); ram(game, 0x1B8)) {
        grab(game + 0x1B4, 4);
        if (const std::uint32_t logic = u32(game + 0x1B4); ram(logic, 4)) {
            grab(logic, 4);
            if (const std::uint32_t vt = u32(logic); ram(vt, 0xBC)) {
                grab(vt + 0xB8, 4);
                if (const std::uint32_t fn = u32(vt + 0xB8); ram(fn, 8)) grab(fn, 8);
            }
        }
    }
    // 32 CB3PropPhysics; the u64 mask's low word covers them (DynamisePropBody takes slots 0..15)
    for (std::uint32_t k = 0, mask = u32(kPhys + 0xE9220U); k < 32; ++k)
        if ((mask >> k) & 1U) grab(kPhys + 0xC3900U + 0x780U * k + 0x200U, 0x30);
    sub_mark(6);   // cars.logic (+ the prop bodies)
    phase_mark(2);
    grab_effects();
    phase_mark(3);
    if (helped) {   // the helper's ops (coronas, then contact effects) go here
        const std::uint32_t sp[4] = {kOpSplice, 0, 0, 0};
        std::memcpy(r->ops.grow(16), sp, 16);
        d.after_splice = helper().late || helper().defer_join || g_more_poll;   // the mirror lacks the helpers' grabs until the join
    } else {
        grab_coronas();
    }
    phase_mark(4);
    if (!helped) grab_contact_effects();   // scrapes, sparks, popcorn
    grab_post();              // the blur choice and the bloom's inputs
    phase_mark(5);

    // crash-mode game data: CB3GameData gWorld+0x125B40 [0, 0x590)
    // the pickups face           [C CB3GameData::Draw 0x14E8C0, CB3CrashRamp::Draw 0x3A1800, CB3CrashPickup::Draw 0x3A0AA0 asm]
    {
        constexpr std::uint32_t kGameData = kWorld + 0x125B40U;
        grab(kGameData, 0x590);
        grab(0x665EA0U, 0x10);
        grab(0x4EE040U + 0x29010U, 0x20);
        if (const std::uint32_t td = u32(kGameData + 0x56C); ram(td, 0x400)) {
            grab(td + 0x3E0, 0x20);
            const std::uint32_t npick = u32(td + 0x3F8), nramp = u32(td + 0x3FC);
            for (std::uint32_t j = 0; j < npick && j < 20; ++j)
                if (const std::uint32_t p = u32(kGameData + 0x10U * j); ram(p, 0x20)) grab(p, 0x20);
            for (std::uint32_t j = 0; j < nramp && j < 5; ++j)
                if (const std::uint32_t r = u32(kGameData + 0x140U + 0x70U * j + 0x60U); ram(r, 0x50)) grab(r, 0x50);
        }
        // docs/native-renderer.md: the start / finish lines and split checkpoints CB3GameData::Draw draws through
        // CB3StartFinishLine::Draw 0x15E720 / CB3SplitTimeCheckpoint::DrawCheckpoint 0x15E340
        //                                  [C asm 0x14E8C0 (matched), 0x15E720, 0x15E340; Prepare 0x14F050 draft]
        for (std::uint32_t j = 0; j < 4; ++j)   // start lines +0x388, finish lines +0x3A8 (0x10 each)
            if (const std::uint32_t o = u32(kGameData + 0x388U + 0x10U * j); ram(o, 0x20)) grab(o, 0x20);
        for (std::uint32_t j = 0; j < 12; ++j)  // split checkpoints +0x3C8 (8 each)
            if (const std::uint32_t o = u32(kGameData + 0x3C8U + 8U * j); ram(o, 0x20)) grab(o, 0x20);
        grab(0x4E1568U, 8);
        for (std::uint32_t idx = 0; idx < 2; ++idx) {
            const std::uint32_t pl = kWorld + 0x12AD50U + 0x27D0U * idx;
            grab(pl + 0x10D4U, 4);
            grab(pl + 0x1384U, 4);
            grab(pl + 0x139CU, 4);
            grab(pl + 0x18E0U, 0x10);
        }
        // src/b3replay/speedrun.h: view 0's CB3Score (race car block +0x10C0) timing fields -- [0, 0x40): the finish
        // state +0x8, race time +0xC, lap +0x14, laps completed +0x18, lap times +0x1C[8], best lap +0x3C
        //                                  [C CB3Score::Update 0x15B000, IncrementLapCount 0x15A1F0, func_00155A40]
        grab(kWorld + 0x12AD50U + 0x10C0U, 0x40);
        grab(kWorld + 0x12AD50U + 0x10C0U + 0x270U, 0x20);
        // func_0021C010's tests (the STATIC +0x28 barriers after the game data): D_00665E53, the view's race car
        // +0x18EA (gWorld+0x12AD50 + 0x27D0 x streamed track +0x1C), and IsCrashMode / the logic's 0xAC
        //                                                      [C asm func_0021C010, func_00131E40, func_001342F0]
        grab(0x665E50U, 0x10);
        if (const std::uint32_t view = u32(kWorld + 0x12A348U + 0x1C); view < 2) grab(kWorld + 0x12AD50U + 0x27D0U * view + 0x18E0U, 0x10);
        if (const std::uint32_t game = u32(0x51BA88U); ram(game, 0x1B8)) {
            if (const std::uint32_t logic = u32(game + 0x1B4); ram(logic, 0x50)) {
                grab(logic + 0x40, 4);
                if (const std::uint32_t vt = u32(logic); ram(vt, 0xB0)) {
                    grab(vt + 0x98, 0x18);
                    grab(vt + 0x44, 4);   // GetCheckpointMarkerFlags (constant returns: 3, 0x12, 9, 0 [C ELF])
                    for (std::uint32_t slot : {0x44U, 0x98U, 0x9CU, 0xACU})
                        if (const std::uint32_t fn = u32(vt + slot); ram(fn, 0x24)) grab(fn, 0x24);
                }
            }
        }
    }

    // animated track materials (same version, readers detect it by its presence): the static track data's update list
    // (data +0x10, s16[+0xE] material indices) and each listed CB3TrackMaterial's runtime fields [0x10, 0x20)
    // CB3StaticTrack::Update 0x3329A0 advances every tick from the world time
    if (const std::uint32_t g = u32(0x64C994U); ram(g, 0x60)) {
        const std::uint32_t mats = u32(g + 0x8), list = u32(g + 0x10), nmat = u16(g + 0xC), n = u16(g + 0xE);
        if (n > 0 && n < 0x100 && ram(list, 2 * n)) {
            grab(list, 2 * n);
            for (std::uint32_t k = 0; k < n; ++k)
                if (const std::uint32_t i = u16(list + 2 * k); i < nmat && ram(mats + 0x28 * i, 0x28)) grab(mats + 0x28 * i + 0x10, 0x10);
        }
    }
    if (helped && helper().late) {   // B3NATIVE_CAPTURE_LATE_JOIN: joined at the next poll's start (helper_join_late)
        helper().pending = r;
    } else if (helped && helper().defer_join) {   // joined at this poll's end (below)
    } else if (helped) {   // before the HUD's conditional ops read the mirror
        helper_join();
        if (g_more_poll) d.after_splice = false;   // (every helper joined)
        if (g_phases) d.phase_bytes[3] += r->ops2.size() + r->ops3.size();   // (B3PORT_SCENE_PHASES: the helpers' bytes as "coronas")
    }
    phase_mark(6);
    b3hud_publish();                        // the 2D call stream of the frame drawn before this poll
    phase_mark(7);

    // the host time the input of the tick this record shows was latched (the renderer's schedule clock)
    const std::uint64_t stamp = s.inproc && s.render.submit_at && g_host.tick_stamp ? g_host.tick_stamp(std::uint32_t(poll)) : 0;
    g_fa_on.store(false, std::memory_order_relaxed);   // CAPHOOK FASTALL: off before the handoff
    if (r != nullptr) {   // the snapshot to the worker (the record, its outputs and B3PORT_SCENE_TIMES there)
        d.rec = nullptr;
        r->poll = std::uint32_t(poll);
        r->vblank = std::uint32_t(vblank);
        r->stamp = stamp;
        r->hook_ns = hook_t0 ? b3live::now_ns() - hook_t0 : 0;
        ++d.polls;
        const bool late = helped && (helper().late || helper().defer_join);   // ops2 still being written (counted at the join)
        const std::size_t more = r->ops4[0].size() + r->ops4[1].size() + r->ops4[2].size();
        d.op_bytes += r->ops.size() + (late ? 0 : r->ops2.size() + r->ops3.size() + more);
        if (!late) d.op_max = std::max<std::uint64_t>(d.op_max, r->ops.size() + r->ops2.size() + r->ops3.size());
        mem_log(d);
        const std::uint64_t h0 = g_phases ? b3live::now_ns() : 0;
        if (s.inproc && s.render.game_poll) s.render.game_poll(std::uint32_t(poll));   // photo mode's game time
        const std::uint64_t h1 = g_phases ? b3live::now_ns() : 0;
        push_snap(d, r);
        if (g_phases) {
            d.hand_poll_ns += h1 - h0;
            d.hand_push_ns += b3live::now_ns() - h1;
        }
        // B3NATIVE_CAPTURE_JOIN_DEFER 1: the helper joined here, at the poll's end, instead of before the HUD section:
        // the HUD's ops, the stamp and the handoff run while it works.
        if (helped && helper().defer_join) {
            helper_join();
            d.after_splice = false;
            d.op_bytes += r->ops2.size() + r->ops3.size() + more;
            d.op_max = std::max<std::uint64_t>(d.op_max, r->ops.size() + r->ops2.size() + r->ops3.size());
            if (g_phases) d.phase_bytes[3] += r->ops2.size() + r->ops3.size();
        }
    } else {
        const std::uint32_t head[4] = {0x4B434954U, std::uint32_t(poll), std::uint32_t(vblank), s.runs};
        output(s, head, stamp);
    }
    phase_mark(8);
    phase_poll_done(poll);
    if (s.inproc || s.time_polls) {
        const std::uint64_t dt = b3live::now_ns() - hook_t0;
        s.hook_ns += dt;
        if (dt > s.hook_max_ns) s.hook_max_ns = dt;
        if (s.render.perf_add && s.render.perf_on && s.render.perf_on()) s.render.perf_add(2, dt);
        if (s.time_polls && r == nullptr)
            s.times.push_back({std::uint32_t(poll), std::uint32_t(std::min<std::uint64_t>(dt, 0xFFFFFFFFu)),
                               std::uint32_t(std::min<std::uint64_t>(s.last_handover_ns, 0xFFFFFFFFu)),
                               std::uint32_t(s.buf.size())});
    }
}

void b3gv::finish() {
    if (g_fastall == 2)   // CAPHOOK FASTALL check
        std::printf("[B3SCENE] FASTALL check: %llu fast calls, %llu wrong (at exit)\n", static_cast<unsigned long long>(g_fa_calls),
                    static_cast<unsigned long long>(g_fa_wrong));
    if (g_tags != nullptr) { std::fclose(g_tags); g_tags = nullptr; }   // drift harness: B3PORT_SCENE_TAGS
    defer_stop();   // every poll's record out first
    if (b3live::memlog_quiet::mode() != 0) g_memq.line(true);   // DT-CUT2 #2 at exit (the game thread's side)
    if (g_phases) {
        std::uint64_t all = 0;
        for (std::uint64_t v : g_phase_ns) all += v;
        for (std::FILE* f : {stderr, stdout}) {   // stdout too (the Vita's log)
            for (int k = 0; k < 8; ++k)
                std::fprintf(f, "[B3SCENE] phase %-32s %10.1f ms (%4.1f%%)\n", kPhaseNames[k], double(g_phase_ns[k]) * 1e-6,
                             all ? 100.0 * double(g_phase_ns[k]) / double(all) : 0.0);
            phase_line(f, "all", g_phase_first, g_phase_polls, g_phase_ns);
            if (g_sub) sub_line(f, "all", g_phase_first, g_phase_polls, g_sub_ns, g_sub_bytes);
        }
    }
    Scene& s = scene();
    b3hud_report();
    if (s.time_polls) {   // B3PORT_SCENE_TIMES
        s.time_polls = false;
        if (std::FILE* f = std::fopen(std::getenv("B3PORT_SCENE_TIMES"), "w")) {
            std::fprintf(f, "poll,hook_ns,handover_ns,record_bytes\n");
            for (const Scene::Time& t : s.times) std::fprintf(f, "%u,%u,%u,%u\n", t.poll, t.hook_ns, t.handover_ns, t.bytes);
            std::fclose(f);
            std::fprintf(stderr, "[B3SCENE] per-poll hook times: %zu polls -> %s\n", s.times.size(), std::getenv("B3PORT_SCENE_TIMES"));
        }
    }
    if (s.live != nullptr) {
        b3live::Header* h = s.live->header();
        h->closed.store(1, std::memory_order_release);
        std::fprintf(stderr, "[B3SCENE] live feed: %llu polls, %llu records (%llu keyframes), %llu dropped; reader at %llu of %llu bytes,"
                     " %llu resyncs\n", static_cast<unsigned long long>(h->polls.load()), static_cast<unsigned long long>(h->records.load()),
                     static_cast<unsigned long long>(h->keyframes.load()), static_cast<unsigned long long>(s.live_dropped),
                     static_cast<unsigned long long>(h->reader_pos.load()), static_cast<unsigned long long>(h->head.load()),
                     static_cast<unsigned long long>(h->reader_resyncs.load()));
        std::fflush(stderr);
        s.live = nullptr;   // the mapping stays until the process ends, so a reader can drain the tail
    }
    if (s.inproc) {   // the end of the feed; the renderer drains it and writes its shots / summaries
        s.inproc = false;
        const char* w = std::getenv("B3PORT_RENDER_WAIT_MS");
        const std::uint32_t ms = w && *w ? std::uint32_t(std::strtoul(w, nullptr, 10)) : 120000U;
        std::fprintf(stderr, "[B3SCENE] in-process renderer: %llu polls handed over (%llu keyframes, %llu dropped), game-thread cost"
                     " mean %.1f us, max %.1f us (poll %u); closing the feed (wait up to %u ms)\n",
                     static_cast<unsigned long long>(s.inproc_polls), static_cast<unsigned long long>(s.inproc_keys),
                     static_cast<unsigned long long>(s.inproc_dropped), s.inproc_polls ? double(s.inproc_ns) / double(s.inproc_polls) / 1e3 : 0.0,
                     double(s.inproc_max_ns) / 1e3, s.inproc_max_poll, ms);
        std::fprintf(stderr, "[B3SCENE] the whole per-poll hook (guest reads, record, hand-over): mean %.1f us, max %.1f us\n",
                     s.inproc_polls ? double(s.hook_ns) / double(s.inproc_polls) / 1e3 : 0.0, double(s.hook_max_ns) / 1e3);
        std::fflush(stderr);
        const int rc = s.render.close(ms);
        std::fprintf(stderr, "[B3SCENE] in-process renderer: rc %d\n", rc);
        std::fflush(stderr);
    }
    if (s.hash_on) {
        s.hash_on = false;
        for (std::FILE* f : {stderr, stdout}) {
            std::fprintf(f, "[B3SCENE] stream hash %016llx over %llu bytes\n", static_cast<unsigned long long>(s.hash),
                         static_cast<unsigned long long>(s.hash_bytes));
            std::fflush(f);
        }
    }
    if (s.out == nullptr) return;
    std::fclose(s.out);
    s.out = nullptr;
    std::fprintf(stderr, "[B3SCENE] %llu records, %llu bytes\n", static_cast<unsigned long long>(s.records),
                 static_cast<unsigned long long>(s.bytes_written));
    std::fflush(stderr);
}
