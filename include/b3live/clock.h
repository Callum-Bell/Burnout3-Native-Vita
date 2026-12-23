// clock.h -- one cheap clock for the shared now_ns helpers (b3live/ring.h, b3gfx/perf.h, fastroute.h, the capture's feed
// marks, the adapter's poll stamps, the effects workers, view.cpp / live.cpp).
// On the Vita VitaSDK's std::chrono::steady_clock::now() is gettimeofday(): a kernel RTC call, ~6.5-7 us a read, and not
// monotonic. sceKernelGetProcessTimeWide() (monotonic, one timer for every core) costs ~0.7 us. B3NATIVE_FAST_CLOCK (default
// 1; Vita only): clock_ns() is the process time x 1000 plus an offset taken once (steady_clock minus the process time, the
// narrowest of 8 bracketed reads), so it is on steady_clock's scale (clock_drift_ns: the meter prints it every 10 s).
// 0: steady_clock. Elsewhere clock_ns() is steady_clock.
// FastClock: a chrono clock over clock_ns() (is_steady) whose time_points do not mix with steady_clock's at compile time.
// Wall time only: nothing the game computes reads these clocks.
#ifndef B3LIVE_CLOCK_H
#define B3LIVE_CLOCK_H

#include <chrono>
#include <cstdint>
#include <cstdlib>

#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#endif

namespace b3live {

inline std::uint64_t steady_ns() {
    return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

#if defined(__vita__)
struct FastClockState {
    bool on = true;
    std::int64_t offset_ns = 0;   // steady_clock ns - process time ns
    std::int64_t bracket_ns = 0;  // the offset's uncertainty (the bracket's width)
};
inline const FastClockState& fast_clock_state() {
    static const FastClockState s = [] {
        FastClockState st;
        const char* e = std::getenv("B3NATIVE_FAST_CLOCK");
        st.on = !(e && *e == '0');
        std::int64_t best = -1;
        for (int k = 0; k < 8; ++k) {
            const std::int64_t p0 = std::int64_t(sceKernelGetProcessTimeWide()) * 1000;
            const std::int64_t g = std::int64_t(steady_ns());
            const std::int64_t p1 = std::int64_t(sceKernelGetProcessTimeWide()) * 1000;
            if (best < 0 || p1 - p0 < best) {
                best = p1 - p0;
                st.offset_ns = g - (p0 + p1) / 2;
            }
        }
        st.bracket_ns = best;
        return st;
    }();
    return s;
}
inline bool fast_clock_on() { return fast_clock_state().on; }
inline std::uint64_t clock_ns() {
    const FastClockState& s = fast_clock_state();
    if (s.on) return std::uint64_t(std::int64_t(sceKernelGetProcessTimeWide()) * 1000 + s.offset_ns);
    return steady_ns();
}
#else
inline bool fast_clock_on() { return false; }
inline std::uint64_t clock_ns() { return steady_ns(); }
#endif

// steady_clock minus clock_ns() now (0 where they are one clock); the reads bracketed, the middle taken
inline std::int64_t clock_drift_ns() {
    if (!fast_clock_on()) return 0;
    const std::int64_t a = std::int64_t(clock_ns());
    const std::int64_t g = std::int64_t(steady_ns());
    const std::int64_t b = std::int64_t(clock_ns());
    return g - (a + b) / 2;
}

struct FastClock {
    using rep = std::int64_t;
    using period = std::nano;
    using duration = std::chrono::nanoseconds;
    using time_point = std::chrono::time_point<FastClock>;
    static constexpr bool is_steady = true;
    static time_point now() noexcept { return time_point(duration(rep(clock_ns()))); }
};

}  // namespace b3live

#endif
