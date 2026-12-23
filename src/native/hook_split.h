// src/native/hook_split.h -- RWKICK-HOOK. What the RW kick's "dispatcher behind" wait spends its wall time on.
//   - native_play's hook into its sections
//   - the VBlank delivery (platform_time.cpp deliver_vblank) into hardware + SIF, INTC 2, INTC 3
//   "native_play: VBlank N: B3NATIVE_HOOK_SPLIT 1 us a VBlank over V: hook H = <section> x, ..."
//   "platform: VBlank N: HOOK-SPLIT delivery us a VBlank over V
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "b3live/clock.h"

namespace b3native::hook_split {

inline bool on() {
    static const bool v = [] { const char* e = std::getenv("B3NATIVE_HOOK_SPLIT"); return e && *e == '1'; }();
    return v;
}

// native_play's hook: sections closed by mark(k, name) in order; begin() at the hook's top.
constexpr int kSections = 24;
struct HookState {
    std::uint64_t t_last = 0, vblanks = 0;
    std::uint64_t ns[kSections] = {};
    const char* names[kSections] = {};
    int used = 0;
};
inline HookState& hook_state() {
    static HookState s;
    return s;
}
inline void begin() {
    HookState& s = hook_state();
    s.t_last = b3live::clock_ns();
    ++s.vblanks;
}
inline void mark(int k, const char* name) {
    HookState& s = hook_state();
    const std::uint64_t t = b3live::clock_ns();
    if (k >= 0 && k < kSections) {
        s.ns[k] += t - s.t_last;
        s.names[k] = name;
        if (k + 1 > s.used) s.used = k + 1;
    }
    s.t_last = t;
}
inline void hook_line(std::uint64_t v) {
    HookState& s = hook_state();
    if (!s.vblanks) return;
    std::uint64_t all = 0;
    for (int k = 0; k < s.used; ++k) all += s.ns[k];
    const double n = double(s.vblanks);
    std::printf("native_play: VBlank %llu: HOOK-SPLIT (B3NATIVE_HOOK_SPLIT 1) us a VBlank over %llu: hook %.1f =", static_cast<unsigned long long>(v),
                static_cast<unsigned long long>(s.vblanks), double(all) / n / 1e3);
    for (int k = 0; k < s.used; ++k)
        if (s.names[k]) std::printf("%s %s %.1f", k ? "," : "", s.names[k], double(s.ns[k]) / n / 1e3);
    std::printf("\n");
    for (int k = 0; k < kSections; ++k) s.ns[k] = 0;
    s.vblanks = 0;
}

}  // namespace b3native::hook_split
