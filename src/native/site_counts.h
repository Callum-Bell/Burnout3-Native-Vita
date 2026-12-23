// src/native/site_counts.h -- WP0 of the Vita codegen plan: the PC counting build.
// - qsort (platform_crt.cpp): calls, elements and compares per comparator address;
// - VU0 launches per micro entry (platform_vu0.cpp);
// - every call that passes b3host::traced_entry
//   parents (RwaObjHandleSetParamReal 0x2947F0: its setter targets; DoWheelLineCollision 0x1CE1A0 and
//   CB3TrafficAxle::IntersectLineSegment 0x15F410: IntersectLineTriangle 0x274C90 calls a call = triangles tested).
//   They are seen through the watch hook (b3host/watch.h)
//   bits it had. Observers only: no guest memory written, no cost, so the run is the normal run (the RAM hashes hold).
#ifndef B3NATIVE_SITE_COUNTS_H
#define B3NATIVE_SITE_COUNTS_H

#ifndef B3PORT_SITE_COUNTS
#define B3PORT_SITE_COUNTS 0
#endif

#if B3PORT_SITE_COUNTS
#if defined(__vita__)
#error "B3PORT_SITE_COUNTS is the PC counting build only"
#endif

#include "b3host/native_backend.h"
#include "b3host/watch.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace b3native::site_counts {

using b3host::gaddr;

struct State {
    std::mutex m;
    std::uint64_t lo = 20500, hi = 23400;
    bool active = false;
    std::uint64_t vblanks = 0;   // VBlanks of the window seen
    struct Q { std::uint64_t calls = 0, elems = 0, compares = 0, key = 0; std::map<std::uint32_t, std::uint64_t> es; };
    std::map<gaddr, Q> qsort;
    std::map<std::uint32_t, std::uint64_t> vu0;
    struct C { std::uint64_t calls = 0, leaf = 0, children = 0; };
    std::unordered_map<gaddr, C> calls;
    std::uint64_t all_calls = 0, all_leaf = 0;
    std::map<std::pair<gaddr, gaddr>, std::uint64_t> child;     // (parent, child) for the chosen parents
    std::map<std::pair<gaddr, std::uint64_t>, std::uint64_t> per_call;   // (parent, ILT children in one call) -> calls
    std::vector<std::uint64_t> bits;
    b3host::WatchHook prev_hook = nullptr;
    const std::uint64_t* prev_bits = nullptr;
    State() {
        if (const char* e = std::getenv("B3PORT_SITE_COUNTS_WINDOW")) {
            unsigned long long a = 0, b = 0;
            if (std::sscanf(e, "%llu-%llu", &a, &b) == 2) { lo = a; hi = b; }
        }
        bits.assign(((b3host::kWatchHi - b3host::kWatchLo) >> 2) / 64 + 1, ~0ull);
    }
    ~State();
};
inline State& state() { static State s; return s; }

inline constexpr gaddr kSetParamReal = 0x002947F0u, kDoWheel = 0x001CE1A0u, kAxleSegment = 0x0015F410u,
                       kLineTriangle = 0x00274C90u;
inline bool chosen_parent(gaddr a) { return a == kSetParamReal || a == kDoWheel || a == kAxleSegment; }

// The functions whose definitions report their entry themselves (no result call: b3host::self_reporting)
inline bool self_reporting_rt(gaddr a) {
#define B3_SITE_SELF(x) || a == (x)
    return false B3PORT_NATIVE_WATCH(B3_SITE_SELF);
#undef B3_SITE_SELF
}

struct Frame { gaddr fn; bool nested; std::uint64_t ilt; };
inline thread_local std::vector<Frame> t_stack;

inline void watch(gaddr fn, const b3host::CallArgs& args, const b3host::CallResult* result) {
    State& s = state();
    {
        std::lock_guard<std::mutex> lock(s.m);
        const bool self = self_reporting_rt(fn);
        if (!result) {
            if (!t_stack.empty()) {
                Frame& p = t_stack.back();
                p.nested = true;
                if (s.active) {
                    ++s.calls[p.fn].children;
                    if (chosen_parent(p.fn)) ++s.child[{p.fn, fn}];
                }
                if (fn == kLineTriangle)
                    for (auto it = t_stack.rbegin(); it != t_stack.rend(); ++it)
                        if (it->fn == kDoWheel || it->fn == kAxleSegment) { ++it->ilt; break; }
            }
            if (self) {   // entry only: counted as a call, never as a leaf
                if (s.active) { ++s.calls[fn].calls; ++s.all_calls; }
            } else {
                t_stack.push_back({fn, false, 0});
            }
        } else if (!self && !t_stack.empty() && t_stack.back().fn == fn) {
            const Frame f = t_stack.back();
            t_stack.pop_back();
            if (s.active) {
                State::C& c = s.calls[fn];
                ++c.calls;
                ++s.all_calls;
                if (!f.nested) { ++c.leaf; ++s.all_leaf; }
                if (fn == kDoWheel || fn == kAxleSegment) ++s.per_call[{fn, f.ilt}];
            }
        }
    }
    if (s.prev_hook && s.prev_bits && fn >= b3host::kWatchLo && fn < b3host::kWatchHi) {
        const std::uint32_t i = (fn - b3host::kWatchLo) >> 2;
        if ((s.prev_bits[i >> 6] >> (i & 63)) & 1u) s.prev_hook(fn, args, result);
    }
}

// Each VBlank (platform_time.cpp): the window, and the watch hook (re)installed over whatever hook is set
inline void vblank(std::uint64_t n) {
    State& s = state();
    s.active = n >= s.lo && n <= s.hi;
    if (s.active) ++s.vblanks;
    if (b3host::g_watch_hook != &watch) {
        s.prev_hook = b3host::g_watch_hook;
        s.prev_bits = b3host::g_watch_bits;
        b3host::g_watch_bits = s.bits.data();
        b3host::g_watch_hook = &watch;
    }
}
inline void qsort_call(gaddr cmp, std::uint32_t n, std::uint32_t es) {
    State& s = state();
    if (!s.active) return;
    std::lock_guard<std::mutex> lock(s.m);
    State::Q& q = s.qsort[cmp];
    ++q.calls;
    q.elems += n;
    ++q.es[es];
}
inline void qsort_compare(gaddr cmp, bool key) {
    State& s = state();
    if (!s.active) return;
    std::lock_guard<std::mutex> lock(s.m);
    State::Q& q = s.qsort[cmp];
    ++q.compares;
    if (key) ++q.key;
}
inline void vu0_launch(std::uint32_t entry) {
    State& s = state();
    if (!s.active) return;
    std::lock_guard<std::mutex> lock(s.m);
    ++s.vu0[entry];
}

inline State::~State() {
    if (vblanks == 0) return;
    const double f = double(vblanks);
    std::FILE* o = stdout;
    std::fprintf(o, "site_counts: window VBlanks %llu-%llu, %llu seen; figures per VBlank (one race frame)\n",
                 (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)vblanks);
    for (const auto& [cmp, q] : qsort) {
        std::fprintf(o, "site_counts: qsort cmp %08X %s: %.2f calls, %.1f elements, %.1f compares (%.1f key path); es",
                     cmp, b3host::describe_function(cmp).c_str(), q.calls / f, q.elems / f, q.compares / f, q.key / f);
        for (const auto& [es, n] : q.es) std::fprintf(o, " %u x%.2f", es, n / f);
        std::fprintf(o, "\n");
    }
    std::uint64_t vt = 0;
    for (const auto& [e, n] : vu0) vt += n;
    std::fprintf(o, "site_counts: VU0 launches %.1f a frame by entry:", vt / f);
    std::vector<std::pair<std::uint64_t, std::uint32_t>> vs;
    for (const auto& [e, n] : vu0) vs.push_back({n, e});
    std::sort(vs.rbegin(), vs.rend());
    for (const auto& [n, e] : vs) std::fprintf(o, " %u:%.1f", e, n / f);
    std::fprintf(o, "\n");
    std::fprintf(o, "site_counts: dispatched calls %.1f a frame, %.1f of them dynamic leaves (%zu callees)\n", all_calls / f,
                 all_leaf / f, calls.size());
    for (gaddr p : {kSetParamReal, kDoWheel, kAxleSegment}) {
        const auto it = calls.find(p);
        const double pc = it == calls.end() ? 0.0 : double(it->second.calls);
        std::fprintf(o, "site_counts: parent %08X %s: %.1f calls a frame; direct children per frame:\n", p,
                     b3host::describe_function(p).c_str(), pc / f);
        std::vector<std::pair<std::uint64_t, gaddr>> cs;
        for (const auto& [k, n] : child) if (k.first == p) cs.push_back({n, k.second});
        std::sort(cs.rbegin(), cs.rend());
        for (const auto& [n, c] : cs)
            std::fprintf(o, "site_counts:   %08X %-60s %.1f (%.3f a call)\n", c, b3host::describe_function(c).c_str(), n / f,
                         pc ? n / pc : 0.0);
        if (p != kSetParamReal) {
            std::fprintf(o, "site_counts:   IntersectLineTriangle calls a call (count:calls a frame):");
            for (const auto& [k, n] : per_call) if (k.first == p) std::fprintf(o, " %llu:%.1f", (unsigned long long)k.second, n / f);
            std::fprintf(o, "\n");
        }
    }
    std::vector<std::pair<std::uint64_t, gaddr>> ls;
    for (const auto& [a, c] : calls) ls.push_back({c.leaf, a});
    std::sort(ls.rbegin(), ls.rend());
    std::fprintf(o, "site_counts: top 50 dynamic leaf callees (leaf calls a frame / all calls a frame):\n");
    for (std::size_t k = 0; k < ls.size() && k < 50; ++k) {
        const State::C& c = calls[ls[k].second];
        std::fprintf(o, "site_counts:   %2zu %08X %-70s %8.1f / %8.1f\n", k + 1, ls[k].second,
                     b3host::describe_function(ls[k].second).c_str(), c.leaf / f, c.calls / f);
    }
    std::vector<std::pair<std::uint64_t, gaddr>> as;
    for (const auto& [a, c] : calls) as.push_back({c.calls, a});
    std::sort(as.rbegin(), as.rend());
    std::fprintf(o, "site_counts: top 50 callees by all calls (calls a frame / leaf calls a frame):\n");
    for (std::size_t k = 0; k < as.size() && k < 50; ++k) {
        const State::C& c = calls[as[k].second];
        std::fprintf(o, "site_counts:   %2zu %08X %-70s %8.1f / %8.1f\n", k + 1, as[k].second,
                     b3host::describe_function(as[k].second).c_str(), c.calls / f, c.leaf / f);
    }
    std::fflush(o);
}

}  // namespace b3native::site_counts

#define B3_SITE_COUNT(...) (__VA_ARGS__)
#else
#define B3_SITE_COUNT(...) ((void)0)
#endif

#endif
