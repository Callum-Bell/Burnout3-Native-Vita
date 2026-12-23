// dataflow_tracker.h -- B3_DATAFLOW: the PC dataflow tracker (native_play only; never on the Vita, compiled out of
// every normal build).
//   Build (in a tree of your own; the objects go to their own directory, build/gen_native_ps2@tools/...)
//   then native_play.cpp compiled with the flags and the link done without them (the make rule would add libtsan, whose
//   runtime must not run): tools/native/dataflow_build.sh does both. The renderer library as usual (make
//   build/libb3render.so).
#ifndef B3NATIVE_DATAFLOW_TRACKER_H
#define B3NATIVE_DATAFLOW_TRACKER_H

#include "b3host/dataflow.h"

#if B3_DATAFLOW

#include "b3host/eeasm.h"
#include "b3host/native_backend.h"
#include "b3host/watch.h"
#include "platform.h"
#include "vu0_aot_rt.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#define B3DF_NOSAN __attribute__((no_sanitize_thread))
#define B3DF_HOT __attribute__((no_sanitize_thread, always_inline)) inline

namespace b3dataflow {

using gaddr = std::uint32_t;

inline constexpr unsigned kMaxRegions = 64;
inline constexpr unsigned kMaxPaths = 4096;
inline constexpr std::uint16_t kCapturePath = kMaxPaths - 1;   // the reader path of the capture (no region)
inline constexpr gaddr kCodeLo = 0x00100000u, kCodeHi = 0x00500000u;
inline constexpr unsigned kMaxFns = 65535;
// a record's line: guest RAM below the running thread's sp (within 1 MB): a dead stack frame's bytes
inline constexpr std::uint32_t kDeadStack = 0x800000u;

enum WinKind : std::uint8_t { kRam = 0, kSpr = 1, kVuState = 2, kVuCore = 3, kVuData = 4 };
inline const char* win_kind_name(unsigned k) {
    static const char* n[] = {"ram", "spr", "vu0state", "vu0core", "vu0data"};
    return k < 5 ? n[k] : "?";
}

struct Window {
    std::uintptr_t lo;
    std::size_t n;              // bytes (0: unused)
    std::uint16_t* path;        // per byte
    std::uint16_t* wfn;         // per 4 bytes: the writing function's index
    std::uint32_t* vb;          // per 4 bytes: the VBlank of the last region write
    std::uint8_t kind;
    std::uint8_t id;
};

struct Key {
    std::uint16_t p, q, rfn, wfn;
    std::uint32_t line;   // window id << 24 | kDeadStack | (offset >> 4)
};
B3DF_HOT bool key_eq(const Key& a, const Key& b) {
    return a.p == b.p && a.q == b.q && a.rfn == b.rfn && a.wfn == b.wfn && a.line == b.line;
}
struct KeyEq {
    B3DF_HOT bool operator()(const Key& a, const Key& b) const { return key_eq(a, b); }
};
struct KeyHash {
    B3DF_HOT std::size_t operator()(const Key& k) const {
        std::uint64_t h = (std::uint64_t(k.p) << 48) ^ (std::uint64_t(k.q) << 32) ^ (std::uint64_t(k.rfn) << 16) ^ k.wfn;
        h ^= std::uint64_t(k.line) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
        return std::size_t(h * 0xBF58476D1CE4E5B9ull);
    }
};
struct Entry {
    std::uint64_t loads = 0;
    std::uint16_t bytes = 0;
    std::uint32_t first = 0xFFFFFFFFu, last = 0, min_age = 0xFFFFFFFFu, max_age = 0;
};
using Map = std::unordered_map<Key, Entry, KeyHash, KeyEq>;
using CallMap = std::unordered_map<std::uint64_t, std::uint64_t>;   // (path << 16 | fn) -> calls

struct Thread;
struct Globals {
    Window ram{}, spr{};
    Window vdata{}, vcore{};             // VU0 data memory, the launch core (Vu0Unit's st_: the first core seen)
    std::uintptr_t vlo = 0, vhi = 0;     // their envelope (both inside the one Vu0Unit object)
    std::atomic<bool> on{false};
    std::uint32_t vblank = 0;
    std::uint32_t rec_lo = 0, rec_hi = 0xFFFFFFFFu;
    // regions
    std::uint64_t code_bits[(kCodeHi - kCodeLo) / 4 / 64] = {};
    std::unordered_map<gaddr, unsigned> region_of;
    std::vector<gaddr> regions;
    // paths: 0 = root
    std::uint16_t parent[kMaxPaths] = {};
    std::uint8_t region[kMaxPaths] = {};
    std::uint64_t mask[kMaxPaths] = {};
    std::uint16_t child[kMaxPaths][kMaxRegions] = {};
    unsigned npaths = 1;
    std::uint64_t path_overflow = 0;
    // store counters per writer path and window kind (bytes)
    std::uint64_t stored[kMaxPaths][5] = {};
    // functions: index per code word (0: none / platform, 1: outside the code range)
    std::uint16_t* fn_index = nullptr;
    std::vector<gaddr> fns{0, 0};
    std::vector<std::uint8_t> fn_runtime{0, 0};   // per index: a C runtime function (memcpy, qsort ...: kind "runtime")
    std::mutex m;   // path / function interning, thread registration
    std::vector<Thread*> threads;        // every thread that ran guest code or recorded (never freed)
    unsigned state_windows = 0;          // ids handed to the threads' State windows
};
// Set by install() once everything exists (constant-initialised: no guard, safe from any callback at any time). Never
// freed: threads may still run at exit.
inline constinit Globals* g_ptr = nullptr;

// per thread (trivial: zero-initialised, no TLS init function)
struct Frame { unsigned depth; std::uint16_t saved_path, saved_fn; int saved_base; std::uint8_t detach; };
inline constexpr unsigned kMaxFrames = 1024, kMaxDepth = 1024;
struct Thread {
    std::uint16_t path, fn;
    int suspend, capture;
    int base;   // the host depth at the innermost detach (functions at or below it are not the reader)
    unsigned nframes;
    bool registered;
    int busy;   // inside record()
    Window state;            // this thread's b3asm::State (each thread only touches its own)
    Frame frames[kMaxFrames];
    std::uint16_t fn_at[kMaxDepth + 1];
    Map* map;
    CallMap* calls;
    Key last;
    Entry* last_entry;
};
inline thread_local Thread t_df;

B3DF_NOSAN inline void alloc_shadow(Window& w) {
    w.path = static_cast<std::uint16_t*>(std::calloc(w.n, 2));
    w.wfn = static_cast<std::uint16_t*>(std::calloc(w.n / 4 + 1, 2));
    w.vb = static_cast<std::uint32_t*>(std::calloc(w.n / 4 + 1, 4));
    if (!w.path || !w.wfn || !w.vb) { std::fprintf(stderr, "dataflow: shadow allocation failed\n"); std::abort(); }
}

// a thread's first contact (it runs guest code or records): its State window, its maps, in the thread list
B3DF_NOSAN inline void register_thread(Globals& G, Thread& t) {
    t.registered = true;
    t.base = -1;
    t.map = new Map;
    t.map->reserve(1 << 14);
    t.calls = new CallMap;
    b3asm::State& s = b3asm::state();
    Window w{};
    w.lo = reinterpret_cast<std::uintptr_t>(&s);
    w.n = sizeof(b3asm::State);
    w.kind = kVuState;
    alloc_shadow(w);
    std::lock_guard<std::mutex> lock(G.m);
    w.id = std::uint8_t(4 + (G.state_windows++ % 250));
    t.state = w;
    G.threads.push_back(&t);
}
B3DF_HOT Thread& thread(Globals& G) {
    Thread& t = t_df;
    if (!t.registered) [[unlikely]] register_thread(G, t);
    return t;
}

B3DF_NOSAN inline std::uint16_t fn_of(Globals& G, gaddr a) {
    if (a < kCodeLo || a >= kCodeHi) return 1;
    std::uint16_t& i = G.fn_index[(a - kCodeLo) >> 2];
    if (i) return i;
    std::lock_guard<std::mutex> lock(G.m);
    if (!i) {
        if (G.fns.size() >= kMaxFns) return 1;
        G.fns.push_back(a);
        const b3host::FunctionInfo* fi = b3host::function_at(a);
        G.fn_runtime.push_back(fi && fi->kind && std::strcmp(fi->kind, "runtime") == 0 ? 1 : 0);
        i = std::uint16_t(G.fns.size() - 1);
    }
    return i;
}

B3DF_NOSAN inline int region_index(Globals& G, gaddr a) {
    if (a < kCodeLo || a >= kCodeHi) return -1;
    const std::uint32_t w = (a - kCodeLo) >> 2;
    if (!((G.code_bits[w >> 6] >> (w & 63)) & 1u)) return -1;
    const auto it = G.region_of.find(a);
    return it == G.region_of.end() ? -1 : int(it->second);
}

B3DF_NOSAN inline std::uint16_t child_path(Globals& G, std::uint16_t p, unsigned r) {
    if (std::uint16_t c = G.child[p][r]) return c;
    std::lock_guard<std::mutex> lock(G.m);
    if (std::uint16_t c = G.child[p][r]) return c;
    if (G.mask[p] & (1ull << r)) return G.child[p][r] = p;   // a region inside itself: the same path
    if (G.npaths >= kMaxPaths - 1) { ++G.path_overflow; return p; }
    const std::uint16_t c = std::uint16_t(G.npaths++);
    G.parent[c] = p;
    G.region[c] = std::uint8_t(r);
    G.mask[c] = G.mask[p] | (1ull << r);
    G.child[p][r] = c;
    return c;
}

// ---- the region stack (b3host/dataflow.h). The bookkeeping runs whenever the tracker exists (recording or not), so
// frames always balance.
B3DF_NOSAN void enter(std::uint32_t a, unsigned depth) {
    Globals* Gp = g_ptr;
    if (!Gp) return;
    Globals& G = *Gp;
    Thread& t = thread(G);
    std::uint16_t f = fn_of(G, a);
    // a C runtime function (memcpy_, strcpy, qsort ...) reads and writes for its caller: the caller stays the function
    // the records name (a region entry is still the runtime function itself)
    if (G.fn_runtime[f] && t.fn > 1 && region_index(G, a) < 0) f = t.fn;
    if (depth <= kMaxDepth) t.fn_at[depth] = f;
    t.fn = f;
    const int r = region_index(G, a);
    if (r >= 0 && t.nframes < kMaxFrames) {
        t.frames[t.nframes++] = Frame{depth, t.path, 0, 0, 0};
        t.path = child_path(G, t.path, unsigned(r));
    }
    if (t.path != 0) ++(*t.calls)[(std::uint64_t(t.path) << 16) | f];   // which functions run inside which region path
}
B3DF_NOSAN void leave(unsigned depth) {
    Globals* Gp = g_ptr;
    if (!Gp) return;
    Thread& t = thread(*Gp);
    if (t.nframes && !t.frames[t.nframes - 1].detach && t.frames[t.nframes - 1].depth == depth) t.path = t.frames[--t.nframes].saved_path;
    const unsigned d = depth - 1;
    t.fn = d >= 1 && int(d) > t.base && d <= kMaxDepth ? t.fn_at[d] : 0;
}
B3DF_NOSAN void detach_begin() {
    Globals* Gp = g_ptr;
    if (!Gp) return;
    Thread& t = thread(*Gp);
    if (t.nframes >= kMaxFrames) { std::fprintf(stderr, "dataflow: frame stack full\n"); std::abort(); }
    t.frames[t.nframes++] = Frame{0, t.path, t.fn, t.base, 1};
    t.path = 0;
    t.fn = 0;
    t.base = int(b3host::host_thread()->depth);
}
B3DF_NOSAN void detach_end() {
    Globals* Gp = g_ptr;
    if (!Gp) return;
    Thread& t = thread(*Gp);
    // pop to the innermost detach frame (region frames above it were left by their scopes already)
    while (t.nframes) {
        const Frame f = t.frames[--t.nframes];
        if (f.detach) {
            t.path = f.saved_path;
            t.fn = f.saved_fn;
            t.base = f.saved_base;
            return;
        }
    }
}
B3DF_NOSAN void suspend_begin() { ++t_df.suspend; }
B3DF_NOSAN void suspend_end() { --t_df.suspend; }

// ---- windows: RAM, the scratchpad, the VU0 core / data envelope, then this thread's own State
B3DF_HOT const Window* window_of(Globals& G, std::uintptr_t a, std::size_t& off) {
    if ((off = a - G.ram.lo) < G.ram.n) return &G.ram;
    if ((off = a - G.spr.lo) < G.spr.n) return &G.spr;
    if (a - G.vlo < G.vhi - G.vlo) {
        if ((off = a - G.vdata.lo) < G.vdata.n) return &G.vdata;
        if ((off = a - G.vcore.lo) < G.vcore.n) return &G.vcore;
    }
    const Window& s = t_df.state;
    if ((off = a - s.lo) < s.n) return &s;
    return nullptr;
}

// ---- loads and stores
B3DF_NOSAN inline void record(Globals& G, Thread& t, const Window& w, std::size_t line_off, std::uint16_t p, std::uint16_t q,
                              std::uint16_t wfn, std::uint16_t bytes, std::uint32_t wvb, bool dead) {
    const Key k{p, q, t.fn, wfn, (std::uint32_t(w.id) << 24) | (dead ? kDeadStack : 0u) | std::uint32_t(line_off >> 4)};
    Entry* e;
    if (t.last_entry && key_eq(t.last, k)) {
        e = t.last_entry;
    } else {
        e = &(*t.map)[k];
        t.last = k;
        t.last_entry = e;
    }
    ++e->loads;
    e->bytes |= bytes;
    const std::uint32_t v = G.vblank, age = v >= wvb ? v - wvb : 0;
    if (v < e->first) e->first = v;
    if (v > e->last) e->last = v;
    if (age < e->min_age) e->min_age = age;
    if (age > e->max_age) e->max_age = age;
}

B3DF_NOSAN inline void load_in(Globals& G, const Window& w, std::size_t off, std::size_t n) {
    if (n > w.n - off) n = w.n - off;
    const std::uint16_t* s = w.path + off;
    std::uint16_t any = 0;
    for (std::size_t i = 0; i < n; ++i) any |= s[i];
    if (!any) return;
    if (!G.on.load(std::memory_order_relaxed) || G.vblank < G.rec_lo || G.vblank > G.rec_hi) return;
    Thread& t = thread(G);
    if (t.suspend) return;
    __atomic_store_n(&t.busy, 1, __ATOMIC_SEQ_CST);
    if (!G.on.load(std::memory_order_seq_cst)) { __atomic_store_n(&t.busy, 0, __ATOMIC_RELEASE); return; }   // write_report started
    const std::uint16_t q = t.capture ? kCapturePath : t.path;
    const std::uint64_t qm = t.capture ? 0 : G.mask[q];
    std::uint32_t sp = 0;   // the guest sp (RAM offset), read once (only RAM records use it)
    if (w.kind == kRam) sp = b3host::backend().stack_pointer() & 0x01FFFFFFu;
    // runs of bytes with one writer path inside one 16-byte line and one writer word's function
    std::size_t i = 0;
    while (i < n) {
        const std::uint16_t p = s[i];
        if (!p || p == q || !(G.mask[p] & ~qm)) { ++i; continue; }
        const std::size_t o = off + i;
        const std::size_t line = o & ~std::size_t(15);
        const std::uint16_t wfn = w.wfn[o >> 2];
        const std::uint32_t wvb = w.vb[o >> 2];
        std::uint16_t bytes = 0;
        std::size_t j = i;
        while (j < n && s[j] == p && ((off + j) & ~std::size_t(15)) == line && w.wfn[(off + j) >> 2] == wfn) {
            bytes |= std::uint16_t(1u << ((off + j) & 15));
            ++j;
        }
        // the guest stack around the reader's sp (1 MB below, 256 KB above): bounce-window saves / restores and stale
        // slots, flagged apart from the outputs
        const bool dead = w.kind == kRam && o + 0x100000u >= sp && o < sp + 0x40000u;
        record(G, t, w, line, p, q, wfn, bytes, wvb, dead);
        i = j;
    }
    __atomic_store_n(&t.busy, 0, __ATOMIC_RELEASE);
}
B3DF_NOSAN inline void store_in(Globals& G, const Window& w, std::size_t off, std::size_t n) {
    if (n > w.n - off) n = w.n - off;
    Thread& t = thread(G);
    if (t.suspend) return;
    const std::uint16_t p = t.path;
    std::uint16_t* s = w.path + off;
    for (std::size_t i = 0; i < n; ++i) s[i] = p;
    if (p) {
        G.stored[p][w.kind] += n;
        const std::size_t a = off >> 2, b = (off + n - 1) >> 2;
        for (std::size_t k = a; k <= b; ++k) {
            w.wfn[k] = t.fn;
            w.vb[k] = G.vblank;
        }
    }
}
B3DF_HOT void on_load(std::uintptr_t a, std::size_t n) {
    Globals* G = g_ptr;
    if (!G) return;
    std::size_t off;
    if (const Window* w = window_of(*G, a, off)) [[unlikely]] load_in(*G, *w, off, n);
}
B3DF_HOT void on_store(std::uintptr_t a, std::size_t n) {
    Globals* G = g_ptr;
    if (!G) return;
    std::size_t off;
    if (const Window* w = window_of(*G, a, off)) [[unlikely]] store_in(*G, *w, off, n);
}
// a range that may cross windows' ends (memcpy / memset): byte runs per window
B3DF_NOSAN inline void on_range(std::uintptr_t a, std::size_t n, bool store) {
    Globals* Gp = g_ptr;
    if (!Gp || !n) return;
    Globals& G = *Gp;
    while (n) {
        std::size_t off;
        const Window* w = window_of(G, a, off);
        if (!w) {   // step to the next window start inside the range, if any
            std::uintptr_t next = ~std::uintptr_t(0);
            const Window* all[] = {&G.ram, &G.spr, &G.vdata, &G.vcore, &t_df.state};
            for (const Window* x : all)
                if (x->n && x->lo > a && x->lo < next) next = x->lo;
            if (next == ~std::uintptr_t(0) || next - a >= n) return;
            n -= next - a;
            a = next;
            continue;
        }
        const std::size_t m = std::min(n, w->n - off);
        if (store) store_in(G, *w, off, m);
        else load_in(G, *w, off, m);
        a += m;
        n -= m;
    }
}

// the shadow moved with a host copy (Vu0Unit's registers): `n` bytes from (ws, os) to (wd, od)
B3DF_NOSAN inline void copy_shadow(const Window& wd, std::size_t od, const Window* ws, std::size_t os, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) wd.path[od + i] = ws ? ws->path[os + i] : 0;
    for (std::size_t i = 0; i < n; i += 4) {
        wd.wfn[(od + i) >> 2] = ws ? ws->wfn[(os + i) >> 2] : 0;
        wd.vb[(od + i) >> 2] = ws ? ws->vb[(os + i) >> 2] : 0;
    }
}
inline constexpr std::size_t kCoreLo = offsetof(b3native::vu0aot::Core, vf), kCoreHi = offsetof(b3native::vu0aot::Core, clip) + 4;
B3DF_NOSAN inline void vu0_copy(void* core, void* state, bool in) {
    Globals* Gp = g_ptr;
    if (!Gp) return;
    Globals& G = *Gp;
    Thread& t = thread(G);
    const std::uintptr_t c = reinterpret_cast<std::uintptr_t>(core) + kCoreLo;
    // only Vu0Unit's own core and this thread's State (check copies on the stack are not windows)
    if (c != G.vcore.lo || reinterpret_cast<std::uintptr_t>(state) != t.state.lo) return;
    using C = b3native::vu0aot::Core;
    using S = b3asm::State;
    const Window& wc = G.vcore;
    const Window& wsd = t.state;
    // (core field offset in the window, state field offset, bytes) in the direction of the copy
    struct Part { std::size_t c, s, n; };
    const std::size_t cvf = offsetof(C, vf) - kCoreLo, cvi = offsetof(C, vi) - kCoreLo;
    const Part parts[] = {
        in ? Part{cvf, offsetof(S, vf), sizeof(C::vf)} : Part{cvf + 16, offsetof(S, vf) + 16, 31 * 16},
        in ? Part{cvi, offsetof(S, vi), sizeof(C::vi)} : Part{cvi + 2, offsetof(S, vi) + 2, 15 * 2},
        Part{offsetof(C, acc) - kCoreLo, offsetof(S, acc), 16},
        Part{offsetof(C, I) - kCoreLo, offsetof(S, i), 4},
        Part{offsetof(C, Q) - kCoreLo, offsetof(S, q), 4},
        Part{offsetof(C, R) - kCoreLo, offsetof(S, r), 4},
    };
    for (const Part& p : parts) {
        if (in) copy_shadow(wc, p.c, &wsd, p.s, p.n);
        else copy_shadow(wsd, p.s, &wc, p.c, p.n);
    }
    if (in) {   // VF0 and VI0: constants, no writer
        copy_shadow(wc, cvf, nullptr, 0, 16);
        copy_shadow(wc, cvi, nullptr, 0, 2);
    }
}
B3DF_NOSAN inline void vu0_core_seen(void* core);
B3DF_NOSAN void vu0_regs_in(void* core, const void* state) {
    vu0_core_seen(core);
    vu0_copy(core, const_cast<void*>(state), true);
}
B3DF_NOSAN void vu0_regs_out(const void* core, void* state) { vu0_copy(const_cast<void*>(core), state, false); }

// ---- the capture: the game view's watch hook (its poll, its HUD entries, view 1's results) runs as the capture
inline b3host::WatchHook g_prev_watch = nullptr;
B3DF_NOSAN inline void capture_watch(gaddr f, const b3host::CallArgs& a, const b3host::CallResult* r) {
    Thread* t = g_ptr ? &thread(*g_ptr) : nullptr;
    struct Guard {   // exception-safe (a fatal error inside the capture unwinds through here)
        Thread* t;
        ~Guard() { if (t) --t->capture; }
    } guard{t};
    if (t) ++t->capture;
    if (g_prev_watch) g_prev_watch(f, a, r);
}
inline void wrap_watch() {
    if (b3host::g_watch_hook && b3host::g_watch_hook != &capture_watch) {
        g_prev_watch = b3host::g_watch_hook;
        b3host::g_watch_hook = &capture_watch;
    }
}

// ---- set-up and the report
inline const std::vector<gaddr>& default_regions() {
    // Render__17CB3OnePlayerStageFv and its main children (the race profile, vita/tools/prof_report.py inclusive)
    static const std::vector<gaddr> r = {
        0x00134A20u,   // Render__17CB3OnePlayerStageFv
        0x00276300u,   // Render__8CB3WorldFi
        0x0021C780u,   // RenderBeforeVehicles__16CB3StreamedTrackFv
        0x0021C120u,   // RenderAfterSpecular__16CB3StreamedTrackFv
        0x0021D080u,   // DoUnitFrustumTesting__16CB3StreamedTrackFv
        0x0021D770u,   // RenderStaticObject__14CB3StaticTrackFRC20CB3StaticTrackObject
        0x00332D00u,   // RenderBackdrop__14CB3StaticTrackFRC17CB3BackdropObject
        0x0026B2B0u,   // EndMaterial__16CB3TrackRendererFv
        0x0026B2F0u,   // ReallySetMaterial__16CB3TrackRendererFv
        0x003078F0u,   // Draw__16CB3TrafficSystemFi
        0x00199A20u,   // RenderRaceCars__8CB3WorldFii
        0x00151A40u,   // Draw__10CB3RaceCarFv
        0x0021E6F0u,   // RenderVehicle__18CB3VehicleRenderer...
        0x0021FBB0u,   // CB3VehicleRenderer::RenderObject (func_0021FBB0)
        0x0021F790u,   // CB3VehicleRenderer::RenderDeformedObject
        0x003012D0u,   // ComputeVehicleRenderData__16CB3StreamedTrack...
        0x00301340u,   // GetIrradiance__16CB3StreamedTrack...
        0x003033F0u,   // RenderShadows__12CB3ShadowMgrFi
        0x002620C0u,   // RenderPreFogEffects__17CB3EffectsManagerFi
        0x00261E00u,   // RenderPostFogEffects__17CB3EffectsManagerFi
        0x001D75C0u,   // Render__10CGt2dSceneFv
        0x001A0790u,   // Render__13CB3HUDManagerFv
        0x001E1FB0u,   // RwCameraBeginUpdate
        0x00227360u,   // OpenViewport__18CB3GraphicsManager...
        0x00223130u,   // BuildCustomCameraData__18CB3GraphicsManagerFi
        0x00221A70u,   // AccessTexture__15CGtTextureCache...
        0x001F3080u,   // _rwDMAOpenVIFPkt
    };
    return r;
}
inline void parse_hex_list(const char* e, std::vector<gaddr>& out) {
    for (const char* q = e; q && *q;) {
        char* end = nullptr;
        const unsigned long a = std::strtoul(q, &end, 16);
        if (end == q) break;
        if (std::find(out.begin(), out.end(), gaddr(a)) == out.end()) out.push_back(gaddr(a));
        q = *end == ',' ? end + 1 : end;
    }
}

void write_report();

// After the backend exists and before the game runs (native_play, next to the other port hooks). Everything is built
// first; g_ptr is published last.
inline void install() {
    auto* G = new Globals;
    auto& nb = static_cast<b3host::NativeBackend&>(b3host::backend());
    G->ram.lo = reinterpret_cast<std::uintptr_t>(nb.ram().data());
    G->ram.n = nb.ram().size();
    G->ram.kind = kRam;
    G->ram.id = 0;
    alloc_shadow(G->ram);
    G->spr.lo = reinterpret_cast<std::uintptr_t>(nb.scratchpad().data());
    G->spr.n = nb.scratchpad().size();
    G->spr.kind = kSpr;
    G->spr.id = 1;
    alloc_shadow(G->spr);
    G->vdata.lo = reinterpret_cast<std::uintptr_t>(b3native::platform::vu0_data_bytes());
    G->vdata.n = 4096;
    G->vdata.kind = kVuData;
    G->vdata.id = 2;
    alloc_shadow(G->vdata);
    // Vu0Unit's settled core: data_, micro_, then st_ in the one object (vu0_unit.h); found from data_ by layout
    // assumption is fragile, so the core window is set at the first regs_in (vu0_core_seen) -- until then empty
    G->vcore.kind = kVuCore;
    G->vcore.id = 3;
    G->vcore.n = 0;
    G->vlo = G->vdata.lo;
    G->vhi = G->vdata.lo + G->vdata.n;
    G->fn_index = static_cast<std::uint16_t*>(std::calloc((kCodeHi - kCodeLo) / 4, 2));
    std::vector<gaddr> regs;
    if (const char* e = std::getenv("B3_DATAFLOW_REGIONS"); e && *e) parse_hex_list(e, regs);
    else regs = default_regions();
    if (const char* e = std::getenv("B3_DATAFLOW_REGIONS_ADD")) parse_hex_list(e, regs);
    if (regs.size() > kMaxRegions) regs.resize(kMaxRegions);
    for (unsigned i = 0; i < regs.size(); ++i) {
        const gaddr a = regs[i];
        if (a < kCodeLo || a >= kCodeHi) continue;
        G->region_of[a] = i;
        const std::uint32_t w = (a - kCodeLo) >> 2;
        G->code_bits[w >> 6] |= 1ull << (w & 63);
    }
    G->regions = regs;
    if (const char* e = std::getenv("B3_DATAFLOW_WINDOW")) {
        unsigned long long lo = 0, hi = 0;
        if (std::sscanf(e, "%llu-%llu", &lo, &hi) == 2) { G->rec_lo = std::uint32_t(lo); G->rec_hi = std::uint32_t(hi); }
    }
    G->vblank = std::uint32_t(b3native::platform::vblank_count());
    b3native::platform::add_vblank_hook([] {
        if (g_ptr) g_ptr->vblank = std::uint32_t(b3native::platform::vblank_count());
        wrap_watch();
    });
    wrap_watch();
    std::atexit(&write_report);
    G->on.store(true);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    g_ptr = G;
    std::printf("dataflow: tracking %zu regions; RAM %zu bytes, scratchpad %zu, VU0 data 4096 + core + each thread's "
                "State; loads recorded in VBlanks %u-%u; report at exit to %s\n",
                regs.size(), G->ram.n, G->spr.n, G->rec_lo, G->rec_hi,
                std::getenv("B3_DATAFLOW_OUT") ? std::getenv("B3_DATAFLOW_OUT") : "dataflow.tsv");
    std::fflush(stdout);
}

// the field layouts of the VU0 windows (for the report's names)
inline void write_layouts(std::FILE* o) {
    using S = b3asm::State;
    using C = b3native::vu0aot::Core;
    auto L = [&](const char* w, const char* f, std::size_t off, std::size_t size, std::size_t elem) {
        std::fprintf(o, "L\t%s\t%s\t%zu\t%zu\t%zu\n", w, f, off, size, elem);
    };
    L("vu0state", "vf", offsetof(S, vf), sizeof(S::vf), 16);
    L("vu0state", "acc", offsetof(S, acc), 16, 16);
    L("vu0state", "q", offsetof(S, q), 4, 4);
    L("vu0state", "i", offsetof(S, i), 4, 4);
    L("vu0state", "r", offsetof(S, r), 4, 4);
    L("vu0state", "vi", offsetof(S, vi), sizeof(S::vi), 2);
    L("vu0state", "gpr", offsetof(S, gpr), sizeof(S::gpr), 16);
    L("vu0state", "fpr", offsetof(S, fpr), sizeof(S::fpr), 4);
    L("vu0state", "sa", offsetof(S, sa), 1, 1);
    L("vu0state", "lo", offsetof(S, lo), 8, 8);
    L("vu0state", "hi", offsetof(S, hi), 8, 8);
    L("vu0state", "lo1", offsetof(S, lo1), 8, 8);
    L("vu0state", "hi1", offsetof(S, hi1), 8, 8);
    L("vu0state", "cmsar0", offsetof(S, cmsar0), 2, 2);
    L("vu0core", "vf", offsetof(C, vf) - kCoreLo, sizeof(C::vf), 16);
    L("vu0core", "vi", offsetof(C, vi) - kCoreLo, sizeof(C::vi), 2);
    L("vu0core", "acc", offsetof(C, acc) - kCoreLo, sizeof(C::acc), 16);
    L("vu0core", "I", offsetof(C, I) - kCoreLo, 4, 4);
    L("vu0core", "Q", offsetof(C, Q) - kCoreLo, 4, 4);
    L("vu0core", "P", offsetof(C, P) - kCoreLo, 4, 4);
    L("vu0core", "R", offsetof(C, R) - kCoreLo, 4, 4);
    L("vu0core", "mac", offsetof(C, mac) - kCoreLo, 4, 4);
    L("vu0core", "status", offsetof(C, status) - kCoreLo, 4, 4);
    L("vu0core", "clip", offsetof(C, clip) - kCoreLo, 4, 4);
    L("vu0data", "qword", 0, 4096, 16);
}

inline void write_report() {
    Globals* Gp = g_ptr;
    if (!Gp || !Gp->on.load()) return;
    Globals& G = *Gp;
    G.on.store(false, std::memory_order_seq_cst);   // the hooks stop recording (threads may still run)
    // wait for records in flight (each thread's busy flag; bounded)
    for (int k = 0; k < 2000; ++k) {
        bool any = false;
        {
            std::lock_guard<std::mutex> lock(G.m);
            for (Thread* t : G.threads) any = any || __atomic_load_n(&t->busy, __ATOMIC_ACQUIRE) != 0;
        }
        if (!any) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const char* path = std::getenv("B3_DATAFLOW_OUT");
    std::FILE* o = std::fopen(path && *path ? path : "dataflow.tsv", "w");
    if (!o) { std::fprintf(stderr, "dataflow: cannot write %s\n", path ? path : "dataflow.tsv"); return; }
    std::lock_guard<std::mutex> lock(G.m);
    std::fprintf(o, "# dataflow v1 (tools/native/dataflow_tracker.h); last VBlank %u; loads recorded in VBlanks %u-%u\n", G.vblank,
                 G.rec_lo, G.rec_hi);
    if (G.path_overflow) std::fprintf(o, "# path table full: %llu entries kept their parent's path\n", (unsigned long long)G.path_overflow);
    for (unsigned i = 0; i < G.regions.size(); ++i)
        std::fprintf(o, "R\t%u\t%08X\t%s\n", i, G.regions[i], b3host::describe_function(G.regions[i]).c_str());
    for (unsigned p = 1; p < G.npaths; ++p) {
        std::fprintf(o, "P\t%u\t%u\t%u", p, G.parent[p], G.region[p]);
        for (unsigned k = 0; k < 5; ++k) std::fprintf(o, "\t%llu", (unsigned long long)G.stored[p][k]);
        std::fprintf(o, "\n");
    }
    for (unsigned f = 2; f < G.fns.size(); ++f) std::fprintf(o, "F\t%u\t%08X\n", f, G.fns[f]);
    std::fprintf(o, "W\t0\tram\t0\nW\t1\tspr\t0\nW\t2\tvu0data\t0\nW\t3\tvu0core\t0\n");
    for (Thread* t : G.threads) std::fprintf(o, "W\t%u\tvu0state\t0\n", unsigned(t->state.id));
    write_layouts(o);
    std::size_t nrec = 0;
    for (Thread* t : G.threads) {
        for (const auto& [k, n] : *t->calls) std::fprintf(o, "C\t%u\t%u\t%llu\n", unsigned(k >> 16), unsigned(k & 0xFFFF), (unsigned long long)n);
        for (const auto& [k, e] : *t->map) {
            std::fprintf(o, "E\t%u\t%u\t%u\t%u\t%u\t%X\t%04X\t%llu\t%u\t%u\t%u\t%u\t%u\n", k.p, k.q, k.rfn, k.wfn, k.line >> 24,
                         (k.line & 0x7FFFFFu) << 4, e.bytes, (unsigned long long)e.loads, e.first, e.last, e.min_age, e.max_age,
                         (k.line & kDeadStack) ? 1u : 0u);
            ++nrec;
        }
    }
    std::fclose(o);
    std::printf("dataflow: %u paths, %zu functions, %zu threads, %zu records written\n", G.npaths, G.fns.size(), G.threads.size(), nrec);
    std::fflush(stdout);
}

// Vu0Unit's core, seen at its first register copy (vu0_unit.cpp regs_in passes &st_): the core window and the envelope
B3DF_NOSAN inline void vu0_core_seen(void* core) {
    Globals* Gp = g_ptr;
    if (!Gp || Gp->vcore.n) return;
    Globals& G = *Gp;
    std::lock_guard<std::mutex> lock(G.m);
    if (G.vcore.n) return;
    Window w = G.vcore;
    w.lo = reinterpret_cast<std::uintptr_t>(core) + kCoreLo;
    w.n = kCoreHi - kCoreLo;
    alloc_shadow(w);
    // everything but the size first: a window is live once its n is set
    G.vcore.lo = w.lo;
    G.vcore.path = w.path;
    G.vcore.wfn = w.wfn;
    G.vcore.vb = w.vb;
    G.vlo = std::min(G.vdata.lo, w.lo);
    G.vhi = std::max(G.vdata.lo + G.vdata.n, w.lo + w.n);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    reinterpret_cast<std::atomic<std::size_t>&>(G.vcore.n).store(w.n, std::memory_order_release);
}

}  // namespace b3dataflow

// ---- GCC's ThreadSanitizer instrumentation (-fsanitize=thread, no runtime linked: native_play is linked without it, so
// these definitions are the only ones). Every plain load / store calls __tsan_read* / __tsan_write* with the host
// address (aggregates and odd sizes: the _range forms)
#define B3DF_RW(N)                                                                                                            \
    extern "C" B3DF_NOSAN void __tsan_read##N(void* a) { b3dataflow::on_load(reinterpret_cast<std::uintptr_t>(a), N); }      \
    extern "C" B3DF_NOSAN void __tsan_write##N(void* a) { b3dataflow::on_store(reinterpret_cast<std::uintptr_t>(a), N); }    \
    extern "C" B3DF_NOSAN void __tsan_unaligned_read##N(void* a) { b3dataflow::on_range(reinterpret_cast<std::uintptr_t>(a), N, false); } \
    extern "C" B3DF_NOSAN void __tsan_unaligned_write##N(void* a) { b3dataflow::on_range(reinterpret_cast<std::uintptr_t>(a), N, true); } \
    extern "C" B3DF_NOSAN void __tsan_volatile_read##N(void* a) { b3dataflow::on_range(reinterpret_cast<std::uintptr_t>(a), N, false); } \
    extern "C" B3DF_NOSAN void __tsan_volatile_write##N(void* a) { b3dataflow::on_range(reinterpret_cast<std::uintptr_t>(a), N, true); }
B3DF_RW(1)
B3DF_RW(2)
B3DF_RW(4)
B3DF_RW(8)
B3DF_RW(16)
#undef B3DF_RW
extern "C" B3DF_NOSAN void __tsan_read_range(void* a, std::size_t n) { b3dataflow::on_range(reinterpret_cast<std::uintptr_t>(a), n, false); }
extern "C" B3DF_NOSAN void __tsan_write_range(void* a, std::size_t n) { b3dataflow::on_range(reinterpret_cast<std::uintptr_t>(a), n, true); }
extern "C" B3DF_NOSAN void __tsan_init() {}
extern "C" B3DF_NOSAN void __tsan_func_entry(void*) {}
extern "C" B3DF_NOSAN void __tsan_func_exit() {}
extern "C" B3DF_NOSAN void __tsan_vptr_update(void**, void*) {}
extern "C" B3DF_NOSAN void __tsan_vptr_read(void**) {}
extern "C" B3DF_NOSAN void __tsan_atomic_thread_fence(int) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
extern "C" B3DF_NOSAN void __tsan_atomic_signal_fence(int) { __atomic_signal_fence(__ATOMIC_SEQ_CST); }
#define B3DF_ATOMIC(N, T)                                                                                                     \
    extern "C" B3DF_NOSAN T __tsan_atomic##N##_load(const volatile T* a, int) { return __atomic_load_n(a, __ATOMIC_SEQ_CST); } \
    extern "C" B3DF_NOSAN void __tsan_atomic##N##_store(volatile T* a, T v, int) { __atomic_store_n(a, v, __ATOMIC_SEQ_CST); } \
    extern "C" B3DF_NOSAN T __tsan_atomic##N##_exchange(volatile T* a, T v, int) { return __atomic_exchange_n(a, v, __ATOMIC_SEQ_CST); } \
    extern "C" B3DF_NOSAN T __tsan_atomic##N##_fetch_add(volatile T* a, T v, int) { return __atomic_fetch_add(a, v, __ATOMIC_SEQ_CST); } \
    extern "C" B3DF_NOSAN T __tsan_atomic##N##_fetch_sub(volatile T* a, T v, int) { return __atomic_fetch_sub(a, v, __ATOMIC_SEQ_CST); } \
    extern "C" B3DF_NOSAN T __tsan_atomic##N##_fetch_and(volatile T* a, T v, int) { return __atomic_fetch_and(a, v, __ATOMIC_SEQ_CST); } \
    extern "C" B3DF_NOSAN T __tsan_atomic##N##_fetch_or(volatile T* a, T v, int) { return __atomic_fetch_or(a, v, __ATOMIC_SEQ_CST); } \
    extern "C" B3DF_NOSAN T __tsan_atomic##N##_fetch_xor(volatile T* a, T v, int) { return __atomic_fetch_xor(a, v, __ATOMIC_SEQ_CST); } \
    extern "C" B3DF_NOSAN T __tsan_atomic##N##_fetch_nand(volatile T* a, T v, int) { return __atomic_fetch_nand(a, v, __ATOMIC_SEQ_CST); } \
    extern "C" B3DF_NOSAN int __tsan_atomic##N##_compare_exchange_strong(volatile T* a, T* c, T v, int, int) {                \
        return __atomic_compare_exchange_n(a, c, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);                              \
    }                                                                                                                          \
    extern "C" B3DF_NOSAN int __tsan_atomic##N##_compare_exchange_weak(volatile T* a, T* c, T v, int, int) {                  \
        return __atomic_compare_exchange_n(a, c, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);                              \
    }                                                                                                                          \
    extern "C" B3DF_NOSAN T __tsan_atomic##N##_compare_exchange_val(volatile T* a, T c, T v, int, int) {                      \
        __atomic_compare_exchange_n(a, &c, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);                                    \
        return c;                                                                                                              \
    }
B3DF_ATOMIC(8, std::uint8_t)
B3DF_ATOMIC(16, std::uint16_t)
B3DF_ATOMIC(32, std::uint32_t)
B3DF_ATOMIC(64, std::uint64_t)
#undef B3DF_ATOMIC

// ---- the C library's memory functions, interposed (the executable's definitions win over libc's for every caller,
// including libstdc++): a tracked read of the source, a tracked write of the destination, then libc's own (found with
// dlsym(RTLD_NEXT), once). memcmp counts as a read of both sides (the capture's "unchanged?" tests).
#include <dlfcn.h>
#include <unistd.h>
namespace b3dataflow {
template <class F>
B3DF_NOSAN inline F libc_fn(F& slot, const char* name) {
    F f = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
    if (!f) {
        f = reinterpret_cast<F>(dlsym(RTLD_NEXT, name));
        if (!f) { static const char m[] = "dataflow: no libc function\n"; (void)!write(2, m, sizeof m - 1); std::abort(); }
        __atomic_store_n(&slot, f, __ATOMIC_RELEASE);
    }
    return f;
}
using MemcpyFn = void* (*)(void*, const void*, std::size_t);
using MemsetFn = void* (*)(void*, int, std::size_t);
using MemcmpFn = int (*)(const void*, const void*, std::size_t);
inline MemcpyFn g_libc_memcpy = nullptr, g_libc_memmove = nullptr;
inline MemsetFn g_libc_memset = nullptr;
inline MemcmpFn g_libc_memcmp = nullptr;
B3DF_NOSAN inline void* df_memcpy(void* d, const void* s, std::size_t n) {
    on_range(reinterpret_cast<std::uintptr_t>(s), n, false);
    on_range(reinterpret_cast<std::uintptr_t>(d), n, true);
    return libc_fn(g_libc_memcpy, "memcpy")(d, s, n);
}
B3DF_NOSAN inline void* df_memmove(void* d, const void* s, std::size_t n) {
    on_range(reinterpret_cast<std::uintptr_t>(s), n, false);
    on_range(reinterpret_cast<std::uintptr_t>(d), n, true);
    return libc_fn(g_libc_memmove, "memmove")(d, s, n);
}
B3DF_NOSAN inline void* df_memset(void* d, int c, std::size_t n) {
    on_range(reinterpret_cast<std::uintptr_t>(d), n, true);
    return libc_fn(g_libc_memset, "memset")(d, c, n);
}
B3DF_NOSAN inline int df_memcmp(const void* a, const void* b, std::size_t n) {
    on_range(reinterpret_cast<std::uintptr_t>(a), n, false);
    on_range(reinterpret_cast<std::uintptr_t>(b), n, false);
    return libc_fn(g_libc_memcmp, "memcmp")(a, b, n);
}
}  // namespace b3dataflow
extern "C" B3DF_NOSAN void* b3df_memcpy(void* d, const void* s, std::size_t n) __asm__("memcpy");
extern "C" B3DF_NOSAN void* b3df_memcpy(void* d, const void* s, std::size_t n) { return b3dataflow::df_memcpy(d, s, n); }
extern "C" B3DF_NOSAN void* b3df_memmove(void* d, const void* s, std::size_t n) __asm__("memmove");
extern "C" B3DF_NOSAN void* b3df_memmove(void* d, const void* s, std::size_t n) { return b3dataflow::df_memmove(d, s, n); }
extern "C" B3DF_NOSAN void* b3df_memset(void* d, int c, std::size_t n) __asm__("memset");
extern "C" B3DF_NOSAN void* b3df_memset(void* d, int c, std::size_t n) { return b3dataflow::df_memset(d, c, n); }
extern "C" B3DF_NOSAN int b3df_memcmp(const void* a, const void* b, std::size_t n) __asm__("memcmp");
extern "C" B3DF_NOSAN int b3df_memcmp(const void* a, const void* b, std::size_t n) { return b3dataflow::df_memcmp(a, b, n); }
extern "C" B3DF_NOSAN void* b3df_memcpy_chk(void* d, const void* s, std::size_t n, std::size_t) __asm__("__memcpy_chk");
extern "C" B3DF_NOSAN void* b3df_memcpy_chk(void* d, const void* s, std::size_t n, std::size_t) { return b3dataflow::df_memcpy(d, s, n); }
extern "C" B3DF_NOSAN void* b3df_memmove_chk(void* d, const void* s, std::size_t n, std::size_t) __asm__("__memmove_chk");
extern "C" B3DF_NOSAN void* b3df_memmove_chk(void* d, const void* s, std::size_t n, std::size_t) { return b3dataflow::df_memmove(d, s, n); }
extern "C" B3DF_NOSAN void* b3df_memset_chk(void* d, int c, std::size_t n, std::size_t) __asm__("__memset_chk");
extern "C" B3DF_NOSAN void* b3df_memset_chk(void* d, int c, std::size_t n, std::size_t) { return b3dataflow::df_memset(d, c, n); }

#endif  // B3_DATAFLOW
#endif
