// how evenly the displayed game time moves, per drawn race frame (the window and the bench), for the run log.
// Interpolation draws the game at position x (ticks, fractional) at each display frame.
#ifndef B3REPLAY_MOTION_STATS_H
#define B3REPLAY_MOTION_STATS_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace b3replay {

struct MotionStats {
    static constexpr std::size_t kMax = 1u << 22;
    std::vector<float> err;        // per frame: |step - ideal| / ideal
    std::vector<float> stamp_ms;   // per new tick: its latch stamp minus the previous tick's (ms)
    std::uint64_t frames = 0, held = 0, back = 0;
    double held_s = 0;
    std::uint64_t gaps = 0;   // frames 0.1 s or more after the one before (left out of the line)
    double gap_s = 0;
    double last_x = -1;
    std::uint64_t last_ns = 0;
    // a drawn race frame at wall time `now_ns`, game position `x` (ticks), the tick rate `rate` (ticks / s; 0: 59.94)
    void frame(std::uint64_t now_ns, double x, double rate) {
        if (rate <= 0) rate = 59.94;
        if (last_ns && now_ns > last_ns && last_x >= 0) {
            const double dt = double(now_ns - last_ns) * 1e-9;
            if (dt >= 0.1) {   // the gaps left out, counted (on the display line)
                ++gaps;
                gap_s += dt;
            }
            if (dt < 0.1) {   // (a longer gap: a pause, a load; not motion)
                const double dx = x - last_x, ideal = dt * rate;
                ++frames;
                if (dx < 0) ++back;
                if (dx >= 0 && dx < 1e-9) {
                    still_s_ += dt;
                    if (still_s_ > 0.002) { ++held; held_s += dt; }
                } else {
                    still_s_ = 0;
                }
                if (err.size() < kMax) err.push_back(float(std::fabs(dx - ideal) / ideal));
            }
        }
        last_ns = now_ns;
        last_x = x;
    }
    void reset_run() { last_ns = 0; last_x = -1; still_s_ = 0; }
    double still_s_ = 0;   // the current run of still frames' wall time (motionend) // a load / segment change
    void stamp(double interval_ms) {
        if (interval_ms > 0 && interval_ms < 200 && stamp_ms.size() < kMax) stamp_ms.push_back(float(interval_ms));
    }
    // the ticks received since the last call: each stamped one's interval from the tick before it (Feed: first(),
    // last(), sched_ns(i))
    template <class Feed> void ticks(const Feed& f) {
        const std::size_t last = f.last();
        if (seen_)
            for (std::size_t k = std::max(seen_ + 1, f.first() + 1); k <= last; ++k)
                if (f.sched_ns(k) && f.sched_ns(k - 1)) stamp((double(f.sched_ns(k)) - double(f.sched_ns(k - 1))) * 1e-6);
        seen_ = last;
    }
    std::size_t seen_ = 0;
    static double pct(std::vector<float> v, double q) {
        if (v.empty()) return 0;
        const std::size_t i = std::min(v.size() - 1, std::size_t(double(v.size()) * q / 100.0));
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(i), v.end());
        return double(v[i]);
    }
    std::string summary(const char* what) const {
        char b[512];
        std::snprintf(b, sizeof b,
                      "[b3live] %s race motion: %llu frames; the game-time step against the ideal p50 %.1f %% p95 %.1f %% p99 %.1f %%; "
                      "held %llu frames (%.2f s), backward steps %llu; tick stamps %zu, interval ms p1 %.2f p50 %.2f p99 %.2f",
                      what, static_cast<unsigned long long>(frames), 100.0 * pct(err, 50), 100.0 * pct(err, 95), 100.0 * pct(err, 99),
                      static_cast<unsigned long long>(held), held_s, static_cast<unsigned long long>(back), stamp_ms.size(),
                      pct(stamp_ms, 1), pct(stamp_ms, 50), pct(stamp_ms, 99));
        return b;
    }
};

// B3NATIVE_MOTION_DISPLAY=1, default 0; log only: the race motion per shown VBlank.
struct DisplayMotion {
    static bool env_on() {
        const char* e = std::getenv("B3NATIVE_MOTION_DISPLAY");
        return e && *e && *e != '0';
    }
    const bool on = env_on();
    struct Rec {
        std::uint64_t tag = 0, now_ns = 0;
        double x = 0, rate = 0;
        std::size_t newest = 0;
        int plan = 0;   // 1 / 2: WP-SCHED's pair, 3 PACE-1, 0 other
        bool crash = false;
    };
    struct Part {
        std::vector<float> err_nom, err_rate;
        std::uint64_t flips = 0, vblanks = 0, late = 0, held = 0, jumps = 0, still = 0, back = 0, jump_plan[4] = {};
    };
    static constexpr std::size_t kRing = 1024;
    std::vector<Rec> recs = std::vector<Rec>(kRing);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> map = std::vector<std::pair<std::uint64_t, std::uint64_t>>(kRing);   // frame, tag
    std::uint64_t max_frame = 0;
    bool have_frame = false;
    std::deque<std::pair<std::uint64_t, std::uint64_t>> pending;   // flips: frame, VBlank
    Part part[2];   // 0 driving, 1 crash
    std::uint64_t unmatched = 0, gaps = 0, race_flips = 0;
    bool prev_ok = false;
    double prev_x = 0;
    std::uint64_t prev_vc = 0;
    void record(std::uint64_t tag, double x, double rate, std::uint64_t now_ns, std::size_t newest, int plan, bool crash) {
        Rec& r = recs[tag % kRing];
        r.tag = tag;
        r.x = x;
        r.rate = rate;
        r.now_ns = now_ns;
        r.newest = newest;
        r.plan = plan;
        r.crash = crash;
    }
    void mapped(std::uint64_t frame, std::uint64_t tag) {
        map[frame % kRing] = {frame, tag};
        if (!have_frame || frame > max_frame) max_frame = frame;
        have_frame = true;
        drain(false);
    }
    void flip(std::uint64_t frame, std::uint64_t vcount) {
        pending.emplace_back(frame, vcount);
        drain(false);
    }
    void drain(bool all) {
        while (!pending.empty() && (all || (have_frame && pending.front().first <= max_frame) || pending.size() > 64)) {
            shown(pending.front().first, pending.front().second);
            pending.pop_front();
        }
    }
    const Rec* find(std::uint64_t frame) const {
        const auto& m = map[frame % kRing];
        if (m.first != frame || m.second == 0) return nullptr;
        const Rec& r = recs[m.second % kRing];
        return r.tag == m.second ? &r : nullptr;
    }
    void shown(std::uint64_t frame, std::uint64_t vc) {
        const Rec* r = find(frame);
        if (!r) {
            if (map[frame % kRing].first != frame) ++unmatched;   // (a frame never mapped; tag 0: a frame not of the race)
            prev_ok = false;
            return;
        }
        ++race_flips;
        if (prev_ok && vc > prev_vc) {
            const std::uint64_t dv = vc - prev_vc;
            const double dx = r->x - prev_x;
            if (dv > 8) {   // more than ~133 ms: a pause, a load, a shot; not motion
                ++gaps;
            } else {
                Part& p = part[r->crash ? 1 : 0];
                ++p.flips;
                p.vblanks += dv;
                if (dv >= 2) {
                    ++p.late;
                    p.held += dv - 1;
                }
                if (dx < -1e-6) ++p.back;
                else if (dx < 1e-6) ++p.still;
                if (dx / double(dv) >= 0.9) {
                    ++p.jumps;
                    ++p.jump_plan[r->plan & 3];
                }
                const double nom = 0.5 * double(dv);
                if (p.err_nom.size() < MotionStats::kMax) p.err_nom.push_back(float(std::fabs(dx - nom) / nom));
                if (r->rate > 0) {
                    const double id = r->rate * double(dv) / 59.94;
                    if (p.err_rate.size() < MotionStats::kMax) p.err_rate.push_back(float(std::fabs(dx - id) / id));
                }
            }
        }
        prev_ok = true;
        prev_x = r->x;
        prev_vc = vc;
    }
    static std::string part_text(const char* what, const Part& p) {
        char b[640];
        std::snprintf(b, sizeof b,
                      "%s %llu flips (%llu VBlanks): the step against 0.5 tick a VBlank p50 %.1f %% p95 %.1f %% p99 %.1f %%, against the "
                      "stamp rate p50 %.1f %% p95 %.1f %% p99 %.1f %%; flips of 2+ VBlanks %llu (%.2f %%), held VBlanks %llu; jumps (0.9+ "
                      "tick a VBlank) %llu (plan 1 %llu, plan 2 %llu, PACE-1 %llu, other %llu); still %llu, backward %llu",
                      what, (unsigned long long)p.flips, (unsigned long long)p.vblanks, 100.0 * MotionStats::pct(p.err_nom, 50),
                      100.0 * MotionStats::pct(p.err_nom, 95), 100.0 * MotionStats::pct(p.err_nom, 99), 100.0 * MotionStats::pct(p.err_rate, 50),
                      100.0 * MotionStats::pct(p.err_rate, 95), 100.0 * MotionStats::pct(p.err_rate, 99), (unsigned long long)p.late,
                      p.flips ? 100.0 * double(p.late) / double(p.flips) : 0.0, (unsigned long long)p.held, (unsigned long long)p.jumps,
                      (unsigned long long)p.jump_plan[1], (unsigned long long)p.jump_plan[2], (unsigned long long)p.jump_plan[3],
                      (unsigned long long)p.jump_plan[0], (unsigned long long)p.still, (unsigned long long)p.back);
        return b;
    }
    // the line (cumulative): all, driving, crash; cpu: the CPU-side line's stats (the gaps it leaves out)
    std::string summary(const char* what, const MotionStats& cpu) const {
        Part all = part[0];
        const Part& c = part[1];
        all.err_nom.insert(all.err_nom.end(), c.err_nom.begin(), c.err_nom.end());
        all.err_rate.insert(all.err_rate.end(), c.err_rate.begin(), c.err_rate.end());
        all.flips += c.flips;
        all.vblanks += c.vblanks;
        all.late += c.late;
        all.held += c.held;
        all.jumps += c.jumps;
        all.still += c.still;
        all.back += c.back;
        for (int k = 0; k < 4; ++k) all.jump_plan[k] += c.jump_plan[k];
        char tail[256];
        std::snprintf(tail, sizeof tail,
                      "; race flips %llu, gaps over 8 VBlanks %llu, flips of frames not mapped %llu; CPU line: frames 0.1 s+ apart left out "
                      "%llu (%.2f s)",
                      (unsigned long long)race_flips, (unsigned long long)gaps, (unsigned long long)unmatched, (unsigned long long)cpu.gaps,
                      cpu.gap_s);
        return std::string("[b3live] ") + what + " race motion (display, B3NATIVE_MOTION_DISPLAY 1): " + part_text("all", all) + "; " +
               part_text("driving", part[0]) + "; " + part_text("crash", c) + tail;
    }
};

}  // namespace b3replay

#endif
