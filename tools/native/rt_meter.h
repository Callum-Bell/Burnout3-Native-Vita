// rt_meter.h -- RT-ALL stage 1 (R1-R5; the goal: game speed always real time, at 30 or 60 fps alike): the RT meter and
// the B3NATIVE_RT_PACE switch's settings.
//   Line every 300 game VBlanks: "native_play: VBlank N
//   VBlank V, state), lost L ms (forgiven F ms, lag waits Q ms, sleeps in debt Z ms), catch-up steps C, debt now D ms
//   (max M), states race/crash/fe/load/fast".
//   At the end: "native_play: RT summary
//   worst second) and "native_play: RT_PACE ..." (the switch's counts).
//   a race VBlank that re-anchors the pacer leaves >= 1 period of slack
//   a race VBlank re-anchors at B3NATIVE_RT_RESYNC_MS (default 1000) behind while CATCHUP's scope holds, 250 otherwise
//   R3 lag bound only for real stalls in a race VBlank
//   the feed's byte bound + FEED_REC_OVF cover a renderer slower than the game's ticks.
#ifndef B3NATIVE_RT_METER_H
#define B3NATIVE_RT_METER_H

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace b3native {

// the flag native_play ors into b3r_lag_wait's max_polls for a race VBlank with RT_PACE (an older inproc reads it as a
// bound no lag reaches: no wait)
constexpr int kLagRtRace = 0x10000;
constexpr int kLagRtFrozenMs = 250;

inline bool rt_pace_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_RT_PACE"); return e && *e == '1'; }();
    return on;
}
inline std::int64_t rt_resync_ns() {   // the race resync while CATCHUP's scope holds
    static const std::int64_t ns = [] {
        const char* e = std::getenv("B3NATIVE_RT_RESYNC_MS");
        return std::int64_t(e && *e ? std::clamp(std::atoi(e), 250, 5000) : 1000) * 1000000;
    }();
    return ns;
}
inline int rt_log_level() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_RT_LOG"); return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0; }();
    return n;
}

class RtMeter {
public:
    enum State { kRace = 0, kCrash, kFe, kLoad, kFast, kStates };
    static constexpr std::int64_t kPeriod = 16683350;   // 1 / 59.94 s (native_play's pacer)
    static constexpr double kPass = 0.98;

    explicit RtMeter(bool on) : on_(on) {}
    bool on() const { return on_; }

    // wall time not counted (a RAM hash, a focus hold, a replay pause)
    void exclude(std::int64_t ns) {
        if (on_ && ns > 0) { sec_.excl += ns; win_.excl += ns; }
    }
    // a re-anchor forgave this much (the pacer's base moved on)
    void forgiven(std::int64_t ns) {
        if (!on_ || ns <= 0) return;
        sec_.forgiven += ns;
        win_.forgiven += ns;
        tot_forgiven_ += ns;
        ++reanchors_;
    }
    void lag_wait(std::int64_t ns) {
        if (on_ && ns > 0) { win_.lag += ns; tot_lag_ += ns; }
    }
    void debt_sleep(std::int64_t ns) {
        if (on_ && ns > 0) { win_.debt_sleep += ns; tot_debt_sleep_ += ns; ++debt_sleeps_; }
    }

    // one paced VBlank (v: the game VBlank; at: its start on the schedule, ns; debt: the pacer's lateness, ns; steps:
    // CATCHUP's steps without render so far)
    void vblank(std::uint64_t v, std::int64_t at, State st, std::int64_t debt, std::uint64_t steps) {
        if (!on_) return;
        debt_now_ = debt;
        win_.debt_max = std::max(win_.debt_max, debt);
        steps_now_ = steps;
        if (!sec_.t0) { start_sec(v, at); }
        else {
            ++sec_.n[st];
            if (at - sec_.t0 >= 1000000000) close_sec(v, at);
        }
        if (!win_.t0) { win_.t0 = at; win_.v0 = v; win_.steps0 = steps; }
        win_.t1 = at;
        win_.v1 = v;
    }

    // the line every 300 game VBlanks
    void line(std::uint64_t v) {
        if (!on_ || v % 300 != 0 || !win_.t0) return;
        const std::int64_t wall = win_.t1 - win_.t0 - win_.excl;
        const double ratio = wall > 0 ? double(win_.v1 - win_.v0) * double(kPeriod) / double(wall) : 0.0;
        std::printf("native_play: VBlank %llu: RT game/wall %.3f (this window), seconds %llu (below %.2f: %llu; worst %.3f at VBlank %llu, %s), "
                    "lost %.0f ms (forgiven %.0f ms, lag waits %.0f ms, sleeps in debt %.1f ms), catch-up steps %llu, debt now %.1f ms "
                    "(max %.1f), states race %llu crash %llu fe %llu load %llu fast %llu (VBlanks)\n",
                    ull(v), ratio, ull(win_.secs), kPass, ull(win_.below), win_.secs ? win_.worst : 0.0, ull(win_.worst_v),
                    name(win_.worst_st), win_.lost * 1e-6, win_.forgiven * 1e-6, win_.lag * 1e-6, win_.debt_sleep * 1e-6,
                    ull(steps_now_ - win_.steps0), debt_now_ * 1e-6, win_.debt_max * 1e-6, ull(win_.n[kRace]), ull(win_.n[kCrash]),
                    ull(win_.n[kFe]), ull(win_.n[kLoad]), ull(win_.n[kFast]));
        std::fflush(stdout);
        win_ = Window{};
        win_.t0 = 0;
    }

    void summary() const {
        if (!on_) return;
        std::printf("native_play: RT summary: %llu play seconds (race %llu, crash %llu, fe %llu; load %llu and fast %llu apart), below %.2f: %llu, "
                    "below 0.90: %llu; lost %.0f ms in all (race %.0f, crash %.0f, fe %.0f; load %.0f), forgiven %.0f ms in %llu re-anchors, "
                    "lag waits %.0f ms, %llu sleeps in debt %.1f ms; worst second %.3f at VBlank %llu (%s)\n",
                    ull(play_secs_), ull(secs_[kRace]), ull(secs_[kCrash]), ull(secs_[kFe]), ull(secs_[kLoad]), ull(secs_[kFast]), kPass,
                    ull(below_), ull(below90_), (lost_[kRace] + lost_[kCrash] + lost_[kFe]) * 1e-6, lost_[kRace] * 1e-6,
                    lost_[kCrash] * 1e-6, lost_[kFe] * 1e-6, lost_[kLoad] * 1e-6, tot_forgiven_ * 1e-6, ull(reanchors_), tot_lag_ * 1e-6,
                    ull(debt_sleeps_), tot_debt_sleep_ * 1e-6, play_secs_ ? worst_ : 0.0, ull(worst_v_), name(worst_st_));
        std::fflush(stdout);
    }

    static const char* name(int st) {
        static const char* const n[] = {"race", "crash", "fe", "load", "fast"};
        return st >= 0 && st < kStates ? n[st] : "?";
    }

private:
    static unsigned long long ull(std::uint64_t x) { return static_cast<unsigned long long>(x); }
    struct Second {
        std::int64_t t0 = 0, excl = 0, forgiven = 0;
        std::uint64_t v0 = 0, n[kStates]{};
    };
    struct Window {
        std::int64_t t0 = 0, t1 = 0, excl = 0, forgiven = 0, lag = 0, debt_sleep = 0, lost = 0, debt_max = 0;
        std::uint64_t v0 = 0, v1 = 0, steps0 = 0, secs = 0, below = 0, worst_v = 0, n[kStates]{};
        double worst = 2.0;
        int worst_st = kRace;
    };
    void start_sec(std::uint64_t v, std::int64_t at) {
        sec_ = Second{};
        sec_.t0 = at;
        sec_.v0 = v;
    }
    // a second's state: fast / load if any of its VBlanks were; else crash if any; else the majority of race / fe
    static int state_of(const Second& s) {
        if (s.n[kFast]) return kFast;
        if (s.n[kLoad]) return kLoad;
        if (s.n[kCrash]) return kCrash;
        return s.n[kRace] >= s.n[kFe] ? kRace : kFe;
    }
    void close_sec(std::uint64_t v, std::int64_t at) {
        const std::int64_t wall = at - sec_.t0 - sec_.excl;
        const std::uint64_t dv = v - sec_.v0;
        const int st = state_of(sec_);
        for (int k = 0; k < kStates; ++k) win_.n[k] += sec_.n[k];
        if (wall > 0) {
            const double ratio = double(dv) * double(kPeriod) / double(wall);
            const std::int64_t lost = wall - std::int64_t(dv) * kPeriod;
            ++secs_[st];
            lost_[st] += lost;
            if (st <= kFe) {
                ++play_secs_;
                ++win_.secs;
                win_.lost += lost;
                if (ratio < kPass) { ++below_; ++win_.below; }
                if (ratio < 0.90) ++below90_;
                if (ratio < worst_) { worst_ = ratio; worst_v_ = v; worst_st_ = st; }
                if (ratio < win_.worst) { win_.worst = ratio; win_.worst_v = v; win_.worst_st = st; }
            }
            if (rt_log_level() >= 2)
                std::printf("native_play: VBlank %llu: RT second %.3f (%llu game VBlanks in %.1f ms, %s; forgiven %.1f ms, debt %.1f ms)\n",
                            ull(v), ratio, ull(dv), wall * 1e-6, name(st), sec_.forgiven * 1e-6, debt_now_ * 1e-6);
        }
        start_sec(v, at);
    }

    bool on_ = false;
    Second sec_;
    Window win_;
    std::int64_t debt_now_ = 0, tot_forgiven_ = 0, tot_lag_ = 0, tot_debt_sleep_ = 0, lost_[kStates]{};
    std::uint64_t steps_now_ = 0, secs_[kStates]{}, play_secs_ = 0, below_ = 0, below90_ = 0, worst_v_ = 0, reanchors_ = 0, debt_sleeps_ = 0;
    double worst_ = 2.0;
    int worst_st_ = kRace;
};

}  // namespace b3native

#endif
