// The Crashbreaker on R1: the Vita has no R2 / R3, and the PS2's Crashbreaker is R2 (input_report.cpp padr2: the rear touch's
// top right, off by default). While a Crash Mode event has the player's car crashed (tools/native/pileup_opts.h
// PileupOpts::active(), on the game thread), R1 also presses R2. B3NATIVE_CRASHBREAKER_R1 (default 1; 0: off).
#ifndef B3LIVE_CRASHBREAKER_H
#define B3LIVE_CRASHBREAKER_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace b3live {

inline std::atomic<bool>& crashbreaker_window() {   // set by the game thread, read where the pad report is built
    static std::atomic<bool> w{false};
    return w;
}
inline std::int64_t crashbreaker_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// The window is read only while the game thread keeps setting it (the HUD hook runs in a race only, so a stale "on" would
// make R1 R2 in the menus): its last set time, and the last time the HUD drew the Crashbreaker's prompt ("R2Button",
// prompts.cpp): R1 is R2 only while that prompt is up, so Impact Time (R1) works the rest of the crash.
inline std::atomic<std::int64_t>& crashbreaker_set_ms() {
    static std::atomic<std::int64_t> t{0};
    return t;
}
inline std::atomic<std::int64_t>& crashbreaker_prompt_ms() {
    static std::atomic<std::int64_t> t{0};
    return t;
}
inline void crashbreaker_prompt_seen() {   // the render thread, the HUD's R2Button drawn
    crashbreaker_prompt_ms().store(crashbreaker_now_ms(), std::memory_order_relaxed);
}
// the R1 samples seen in the window (the pad report's builder) and the window's changes, logged by the game
// thread: "[b3live] CRASHBREAKER-R1: window on / off (R1 presses in it N)"
inline std::atomic<unsigned>& crashbreaker_presses() {
    static std::atomic<unsigned> n{0};
    return n;
}
inline void crashbreaker_note_press() {   // each pad sample with R1 held in the window
    crashbreaker_presses().fetch_add(1, std::memory_order_relaxed);
}
inline void crashbreaker_set_window(bool on) {   // the game thread (pileup_opts.h): store and log a change
    static bool prev = false;
    crashbreaker_window().store(on, std::memory_order_relaxed);
    crashbreaker_set_ms().store(crashbreaker_now_ms(), std::memory_order_relaxed);
    if (on != prev) {
        prev = on;
        const std::int64_t pm = crashbreaker_prompt_ms().load(std::memory_order_relaxed);
        std::printf("[b3live] CRASHBREAKER-R1: window %s (R1 samples as R2 so far %u; the prompt last drawn %lld ms ago)\n", on ? "on" : "off",
                    crashbreaker_presses().load(std::memory_order_relaxed), pm ? (long long)(crashbreaker_now_ms() - pm) : -1LL);
        std::fflush(stdout);
    }
}
inline bool crashbreaker_r1_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_CRASHBREAKER_R1"); return !(e && *e == '0'); }();
    return on;
}
// R1 is R2 now: the window on and fresh (set within 300 ms), the Crashbreaker's prompt drawn within 500 ms
inline bool crashbreaker_r1_now() {
    if (!crashbreaker_r1_on() || !crashbreaker_window().load(std::memory_order_relaxed)) return false;
    const std::int64_t now = crashbreaker_now_ms();
    return now - crashbreaker_set_ms().load(std::memory_order_relaxed) < 300 &&
           now - crashbreaker_prompt_ms().load(std::memory_order_relaxed) < 500;
}

}  // namespace b3live

#endif
