// The live viewer's display clock (db55faa), header-only so that tools/render/b3clocksim.cpp can run it on a session's
// recorded tick arrivals.
#ifndef B3REPLAY_CLOCK_H
#define B3REPLAY_CLOCK_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <utility>

#include "b3live/sched_stamp.h"   // a late VBlank's stamp
#include <vector>

namespace b3replay {

// The display position in ticks. Ticks arrive at the game's own rate (60 a second in races, 30 in crashes)
template <class Feed>   // Feed: first(), last(), arrival_ns(i) (LiveFeed; b3clocksim's recorded arrivals)
struct DisplayClockT {
    bool init = false;
    double x = 0;
    std::uint64_t last_ns = 0;
    double rate = 60.0;
    bool old_rule = false;
    // group tracking
    std::size_t seen = 0;                                            // last tick index processed
    std::deque<std::pair<std::size_t, std::uint64_t>> starts;        // group start tick, its arrival
    double burst = 1;                                                // ticks per group: the largest of the recent groups
    void track(const Feed& f) {
        const std::size_t lo = f.first(), hi = f.last();
        if (seen < lo || seen > hi) { starts.clear(); seen = lo; starts.push_back({lo, f.arrival_ns(lo)}); }
        for (std::size_t k = seen + 1; k <= hi; ++k)
            if (f.arrival_ns(k) - f.arrival_ns(k - 1) > 4000000ull) {
                starts.push_back({k, f.arrival_ns(k)});
                if (starts.size() > 5) starts.pop_front();
            }
        seen = hi;
        if (starts.size() >= 3) {
            const double span = double(starts.back().second - starts.front().second) * 1e-9;
            if (span > 0) rate = std::clamp(double(starts.back().first - starts.front().first) / span, 15.0, 120.0);
        }
        std::size_t b = 1;
        for (std::size_t i = 0; i + 1 < starts.size(); ++i) b = std::max(b, starts[i + 1].first - starts[i].first);
        burst = double(std::min<std::size_t>(b, 4));   // the game's frames are 1 or 2 ticks
    }
    double step(const Feed& f, double delay, std::uint64_t now) {
        const std::size_t latest = f.last();
        double reach = 1.0, behind = delay;
        if (old_rule) {
            if (latest >= f.first() + 8) {
                const double span = double(f.arrival_ns(latest) - f.arrival_ns(latest - 8)) * 1e-9;
                if (span > 0) rate = std::clamp(8.0 / span, 15.0, 120.0);
            }
        } else {
            track(f);
            reach = burst;
            behind = delay + burst - 1.0;
        }
        const double since = (double(now) - double(f.arrival_ns(latest))) * 1e-9 * rate;
        const double target = double(latest) + std::clamp(since, 0.0, reach) - behind;
        const double dt = init ? double(now - last_ns) * 1e-9 : 0.0;
        last_ns = now;
        if (!init || std::fabs(target - x) > 30.0) { x = target; init = true; }
        else { x += dt * rate; x += (target - x) * std::min(1.0, dt * 2.0); }
        starved = x >= double(latest);   // at the newest tick: the next frame must wait for the next arrival
        x = std::clamp(x, double(f.first()), double(latest));
        // age of what is shown: now minus the arrival time of tick x (interpolated between its two ticks' arrivals)
        const std::size_t i = std::size_t(std::floor(x));
        const double fr = x - double(i);
        const double at = i < latest ? double(f.arrival_ns(i)) + fr * (double(f.arrival_ns(i + 1)) - double(f.arrival_ns(i))) : double(f.arrival_ns(i));
        age_ms = (double(now) - at) * 1e-6;
        return x;
    }
    bool starved = false;
    double age_ms = 0;

    // ---- the schedule clock ----
    // Each tick of the in-process feed carries the host time its input was latched (Feed::sched_ns, b3r_submit_at).
    double margin_ms = 0;          // m in use
    double sched_age_ms = -1;      // minus the latch time of the shown state (-1: no stamps)
    double reach_factor = 1.25;    // the extrapolation clamp past the newest tick, in units of the lead (b3latsim)
    bool sched_on = false;         // the last step used the stamps
    double step_rate = 60.0;       // game steps a second from the stamps' spans (= rate without spans)
    std::uint64_t span_steps = 0, span_records_shown = 0;   // clock steps with spans in the window / at a span > 1 record
    bool spans_now = false;        // the last step_sched saw a span > 1 (live.cpp: the paced pairs give way to x)
    int span_last = 1;             // the newest record's span (1 without span bits; live.cpp SIXTY_PACE_SPANS)
    std::size_t lag_seen = 0;      // last tick whose lag was taken
    std::deque<double> lags;       // recent arrival lags, ms
    bool have_stamps(const Feed& f, std::size_t i) const { return i > f.first() && f.sched_ns(i) != 0 && f.sched_ns(i - 1) != 0; }
    // the stamp tick i is shown by. A game frame of N ticks (split screen for the whole race, a player's crash: N = 2)
    // latches its N polls back to back and then waits N VBlanks
    static constexpr double kVblankNs = 1e9 / 59.94;   // native_play's pacing (NTSC)
    // B3NATIVE_CLOCK_SKIP_CATCHUP=1, default 0: the tick rate from the stamps without catch-up ticks
    // (tools/native/gameview_native.cpp marks them late then; the sched stamp mode marks them always)
    static bool skip_catchup() {
        static const bool on = [] { const char* e = std::getenv("B3NATIVE_CLOCK_SKIP_CATCHUP"); return e && *e && *e != '0'; }();
        return on;
    }
    // the stamps' span bits are the game side's (tools/native/catchup.h) only while B3NATIVE_CATCHUP (or its alias
    // B3NATIVE_PILEUP_CATCHUP) is above 0 in this process (the in-process feed: one environment)
    static bool catchup_spans() {
        static const bool on = [] {
            if (const char* r = std::getenv("B3NATIVE_REALTIME"); r && *r == '1') return true;
            const char* e = std::getenv("B3NATIVE_CATCHUP");
            if (!e || !*e) e = std::getenv("B3NATIVE_PILEUP_CATCHUP");
            return e && *e && std::atoi(e) > 0;
        }();
        return on;
    }
    std::uint64_t vstamp(const Feed& f, std::size_t i) const {
        const std::uint64_t s = f.sched_ns(i);
        if (s == 0) return 0;
        std::size_t j = i;
        while (j > f.first() && i - j < 3 && f.sched_ns(j - 1) != 0 &&
               double(f.sched_ns(j)) - double(f.sched_ns(j - 1)) < 0.5 * kVblankNs)
            --j;
        return std::max<std::uint64_t>(s, f.sched_ns(j) + std::uint64_t(double(i - j) * kVblankNs));
    }
    double step_sched(const Feed& f, double floor_ms, double fallback_delay, std::uint64_t now, double lead = 0) {
        const std::size_t latest = f.last();
        if (!have_stamps(f, latest)) { sched_on = false; spans_now = false; span_last = 1; sched_age_ms = -1; return step(f, fallback_delay, now); }
        if (lag_seen < f.first() || lag_seen > latest) lag_seen = f.first();
        bool fresh = false;
        for (std::size_t k = lag_seen + 1; k <= latest; ++k)
            if (f.sched_ns(k) != 0) {
                // against the stamp the tick is shown by; a frame's later tick is there long before (not counted)
                // stutter: a stall must not raise the delay for the 2 s the lags are kept
                const double lag = std::min((double(f.arrival_ns(k)) - double(vstamp(f, k))) * 1e-6, kVblankNs * 1e-6);
                if (!b3live::sched_late(f.sched_ns(k)) && (lag >= 0 || vstamp(f, k) == f.sched_ns(k))) {
                    lags.push_back(lag);
                    if (lags.size() > 120) lags.pop_front();
                }
                fresh = true;
            }
        lag_seen = latest;
        if (fresh || !sched_on) {   // the margin moves 5 % of the way per new tick (no visible steps)
            std::vector<double> v(lags.begin(), lags.end());
            // the 95th percentile without a lead; with one, the 80th at lead 1, the later ticks covered by up to a
            // quarter tick more of extrapolation (the clamp below)
            const double pq = 0.95 - 0.15 * std::clamp(lead, 0.0, 1.0);
            const std::size_t q = v.empty() ? 0 : std::min(v.size() - 1, std::size_t(double(v.size()) * pq));
            if (!v.empty()) std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(q), v.end());
            // at most a VBlank over the floor (belt and braces with the clamp above)
            const double want = std::min(std::max(floor_ms, (v.empty() ? 16.7 : v[q]) + 1.0), floor_ms + kVblankNs * 1e-6);
            margin_ms = !sched_on || margin_ms <= 0 ? want : margin_ms + 0.05 * (want - margin_ms);
        }
        // the tick rate from the stamps (they advance one tick of game time per tick, crash frames included)
        std::size_t k = latest;
        while (k > f.first() && latest - k < 30 && f.sched_ns(k - 1) != 0) --k;
        // tools/native/catchup.h, B3NATIVE_CATCHUP; include/b3live/sched_stamp.h sched_span: a catch-up frame's one
        // record stands for its span s of game steps (2-4). with every span 1 this is the rule below unchanged.
        std::size_t span_sum = 0;
        bool spans = false;
        const bool span_bits = catchup_spans();
        for (std::size_t i = k; i < latest; ++i) {
            const int s = span_bits ? b3live::sched_span(f.sched_ns(i)) : 1;
            span_sum += std::size_t(s);
            spans = spans || s > 1;
        }
        const int span_l = span_bits ? b3live::sched_span(f.sched_ns(latest)) : 1;
        spans = spans || span_l > 1;
        spans_now = spans;
        span_last = std::max(span_l, 1);
        if (spans && latest > k) {
            const double span = (double(vstamp(f, latest)) - double(vstamp(f, k))) * 1e-9;
            if (span > 0) step_rate = std::clamp(double(span_sum) / span, 15.0, 120.0);
            rate = std::clamp(step_rate / double(span_l), 3.75, 120.0);
            ++span_steps;
            if (span_l > 1) ++span_records_shown;
        } else if (latest > k && skip_catchup()) {   // the intervals of catch-up ticks
            double span = 0;
            std::size_t n = 0;
            for (std::size_t i = k + 1; i <= latest; ++i) {
                if (b3live::sched_late(f.sched_ns(i)) || b3live::sched_late(f.sched_ns(i - 1))) continue;
                const double d = double(vstamp(f, i)) - double(vstamp(f, i - 1));
                if (d > 0) { span += d; ++n; }
            }
            if (n >= 4 && span > 0) rate = std::clamp(double(n) / (span * 1e-9), 15.0, 120.0);
        } else if (latest > k) {
            const double span = (double(vstamp(f, latest)) - double(vstamp(f, k))) * 1e-9;
            if (span > 0) rate = std::clamp(double(latest - k) / span, 15.0, 120.0);
            step_rate = rate;
        }
        // the stamps are steady (the pacer's deadlines), so the clock is the target itself, clamped to the ticks there
        // are
        x = double(latest) - 1.0 + lead + ((double(now) - double(vstamp(f, latest))) * 1e-9 - margin_ms * 1e-3) * rate;
        last_ns = now;
        init = false;   // a switch back to step() starts from its own target
        sched_on = true;
        const double reach_ahead = lead * reach_factor;   // a tick later than the margin
        starved = x >= double(latest) + reach_ahead;
        x = std::clamp(x, double(f.first()), double(latest) + reach_ahead);
        age_ms = latch_age_ms(f, x, now);
        sched_age_ms = age_ms;
        return x;
    }
    // ---- FAST LOADING (src/b3replay/fastforward.h, tools/native/fast_load.h) ----
    // While a load runs unpaced, its ticks arrive many times faster than real time with no latch stamp: the display
    // shows the newest tick at each frame (the loading screen's animations run as fast as the load).
    bool ff_hold = false;
    double ff_floor = -1;
    // true: x is set (the newest tick); false: the caller steps its own rule, then ff_after() on its result
    bool ff_newest(const Feed& f, bool fast, bool want_stamps) {
        if (fast) ff_hold = true;
        else if (ff_hold && (!want_stamps || have_stamps(f, f.last()))) ff_hold = false;
        if (!ff_hold) return false;
        x = double(f.last());
        init = false;
        starved = true;
        starts.clear();   // the load's arrivals are no group rate
        ff_floor = x;
        return true;
    }
    double ff_after(const Feed& f, double xs) {
        if (ff_floor > double(f.last()) || ff_floor < double(f.first())) ff_floor = -1;   // a new segment
        if (ff_floor >= 0) {
            if (xs < ff_floor) xs = ff_floor;
            else ff_floor = -1;
            x = xs;
        }
        return xs;
    }
    // minus the latch time of the input behind the state at x (stamps interpolated); -1 without stamps (past the newest
    // tick)
    double latch_age_ms(const Feed& f, double xs, std::uint64_t now) const {
        const std::size_t i = std::min(std::size_t(std::floor(std::max(xs, double(f.first())))), f.last());
        if (f.sched_ns(i) == 0) return -1;
        const double fr = xs - double(i);
        double at = double(f.sched_ns(i));
        if (i < f.last() && f.sched_ns(i + 1) != 0) at += fr * (double(f.sched_ns(i + 1)) - double(f.sched_ns(i)));
        else at += fr * 1e9 / rate;
        return (double(now) - at) * 1e-6;
    }
};

}  // namespace b3replay

#endif
