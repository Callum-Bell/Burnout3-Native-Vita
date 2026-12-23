// pace1.h -- PACE-1: the live window's frame pacing on a device with a display queue of its own (the Vita). The
// problem: an inconsistent frame rate, anywhere between 30 and 60 fps in a race within a second.
//   B3NATIVE_PACE1 (default 0: see `on` below): the scheduler.
//   B3NATIVE_PACE_VBLANK_X (default 1): the frame's x from its VBlank, not from the moment it is drawn
//   B3NATIVE_PACE_LOCK (default auto; 60 / 30 = held there): the race's cadence.
//   B3NATIVE_PACE_FE (default 1): the front end's frames
#ifndef B3REPLAY_PACE1_H
#define B3REPLAY_PACE1_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "b3gfx/b3gfx.h"
#include "b3live/sched_stamp.h"

namespace b3replay {

struct Pace1 {
    // ---- switches ----
    // On device: on by default the race crawled (6.8 VBlanks/s with auto / lock 30 vs 54 off): default off until fixed
    bool on = [] { const char* e = std::getenv("B3NATIVE_PACE1"); return e && *e && *e != '0'; }();
    int lock = [] {   // 0 auto, 1 held at 60, 2 held at 30
        const char* e = std::getenv("B3NATIVE_PACE_LOCK");
        if (!(e && *e)) return 0;
        if (std::strcmp(e, "60") == 0 || std::strcmp(e, "1") == 0) return 1;
        if (std::strcmp(e, "30") == 0 || std::strcmp(e, "2") == 0) return 2;
        return 0;
    }();
    bool vbx = [] { const char* e = std::getenv("B3NATIVE_PACE_VBLANK_X"); return !(e && *e == '0'); }();
    bool fe = [] { const char* e = std::getenv("B3NATIVE_PACE_FE"); return !(e && *e == '0'); }();
    int late_drop = [] { const char* e = std::getenv("B3NATIVE_PACE_LATE"); return e && *e ? std::clamp(std::atoi(e), 1, 60) : 4; }();   // late frames in 60 -> 30
    double log_s = [] { const char* e = std::getenv("B3NATIVE_PACE_LOG"); return e && *e ? std::max(0.0, std::atof(e)) : 10.0; }();
    // GPU-14 B3NATIVE_PACE_GPU=1: the auto cadence reads the device's GPU busy p90 of the last 20
    //   frames (DisplayInfo::gpu_p90_ms): at 60, 10 race frames in a row with it past 1.03 VBlanks -> 30 at once
    //   2-VBlank cadence before the 1 / 2 / 3 mix of misses builds up); at 30, back to 60 only when it is at most 0.92
    //   VBlanks too
    //   doubled to 60 s).
    bool gpu_gate = [] { const char* e = std::getenv("B3NATIVE_PACE_GPU"); return e && *e == '1'; }();
    int gpu_over_n = 0;
    std::uint64_t gpu_drops = 0, gpu_holds = 0;   // the window's drops by the gate, rises the gate held back (checks)
    bool device = false;   // the device has a display clock (display_info)

    // ---- the display ----
    b3gfx::Device::DisplayInfo di;
    double period() const { return di.period_ns > 0 ? di.period_ns : 1e9 / 59.94; }
    std::uint64_t vblank_time(std::uint64_t vc, std::uint64_t now) const {   // when VBlank vc starts (clock_ns)
        if (di.vblank_ns == 0) return now + std::uint64_t(std::max(0.0, double(std::int64_t(vc - di.vcount)) * period()));
        return std::uint64_t(double(di.vblank_ns) + double(std::int64_t(vc - di.vcount)) * period());
    }
    double vc_of(std::uint64_t ns, std::uint64_t now) const {   // the (fractional) VBlank count at time ns
        const std::uint64_t ref = di.vblank_ns ? di.vblank_ns : now;
        return double(di.vcount) + (double(ns) - double(ref)) / period();
    }
    std::uint64_t d_prev = 0;   // the last queued frame's target VBlank (0: none: the next one starts afresh)

    // ---- the ticks' line (B3NATIVE_PACE_VBLANK_X) and the front end's tick interval ----
    struct Arr { double u; double k; };
    std::deque<Arr> arr;
    std::size_t arr_last = ~std::size_t{0};
    double v = 0.5, phi = 0, lateness = 0.5;   // ticks per VBlank, the line's offset, the arrivals' lateness (ticks)
    bool fit_ok = false;
    double fe_interval = 2.0;   // the ticks' mean interval in VBlanks (EMA)
    int fe_cadence = 1, fe_want = 1, fe_want_n = 0;
    template <class Feed>
    void ticks(const Feed& f, std::uint64_t now) {
        if (f.empty()) return;
        const std::size_t lo = f.first(), hi = f.last();
        if (arr_last == ~std::size_t{0} || arr_last < lo || arr_last > hi) {   // a new feed / segment: the line afresh
            arr.clear();
            fit_ok = false;
            arr_last = hi;
            arr.push_back({vc_of(f.arrival_ns(hi), now), double(hi)});
            return;
        }
        if (hi == arr_last) return;
        for (std::size_t k = arr_last + 1; k <= hi; ++k) {
            const double u = vc_of(f.arrival_ns(k), now);
            if (!arr.empty()) {
                const double du = u - arr.back().u;
                if (du > 0) fe_interval += 0.1 * (std::min(du, 8.0) - fe_interval);
                if (du > 120.0) { arr.clear(); fit_ok = false; }   // a gap of 2 s (a load, a pause of the game): the line afresh
            }
            arr.push_back({u, double(k)});
            if (arr.size() > 48) arr.pop_front();
        }
        arr_last = hi;
        fit();
    }
    void fit() {
        const std::size_t n = arr.size();
        if (n < 12 || arr.back().u - arr.front().u < 24.0) { fit_ok = false; return; }
        double mu = 0, mk = 0;
        for (const Arr& a : arr) { mu += a.u; mk += a.k; }
        mu /= double(n);
        mk /= double(n);
        double suu = 0, suk = 0;
        for (const Arr& a : arr) { suu += (a.u - mu) * (a.u - mu); suk += (a.u - mu) * (a.k - mk); }
        if (suu <= 0) return;
        v = std::clamp(suk / suu, 0.05, 1.5);
        phi = mk - v * mu;
        // the lateness: how far behind the line a tick came (ticks), the 95th percentile, + 0.1
        std::vector<double> r;
        r.reserve(n);
        for (const Arr& a : arr) r.push_back(v * a.u + phi - a.k);
        const std::size_t q = std::min(n - 1, std::size_t(double(n) * 0.95));
        std::nth_element(r.begin(), r.begin() + std::ptrdiff_t(q), r.end());
        lateness = std::clamp(r[q] + 0.1, 0.1, 3.0);
        fit_ok = true;
    }

    // ---- the race's cadence ----
    int cadence = 1;
    double dwell_s = 3.0;
    std::uint64_t cad_since = 0, last_up = 0, last_drop = 0;
    std::deque<std::uint8_t> late_win;   // the last 60 race frames at 60: 1 = late (not for a tick)
    std::deque<double> busy_win;         // the last 30 race frames' render-thread busy ms at 60
    double busy_full = 0, busy_light = 0;   // EMA ms: a whole frame (tick / kept)
    std::uint64_t late30_at = 0;          // the last late frame at 30
    std::uint64_t switches[2] = {};       // to 30, to 60 (window)
    std::string last_reason;
    int set_cadence(int c, std::uint64_t now, const char* why) {
        if (c == cadence) return c;
        cadence = c;
        cad_since = now;
        if (c == 2) {
            if (last_up && now - last_up < 10000000000ull) dwell_s = std::min(dwell_s * 2.0, 60.0);
            else if (last_drop && now - last_drop > 60000000000ull) dwell_s = 3.0;
            last_drop = now;
            ++switches[0];
            ++tot_switch[0];
        } else {
            last_up = now;
            ++switches[1];
            ++tot_switch[1];
        }
        late_win.clear();
        busy_win.clear();
        last_reason = why;
        std::printf("[b3live] PACE-1 cadence -> %s (%s; next dwell at 30 %.0f s)\n", c == 1 ? "60" : "30", why, dwell_s);
        std::fflush(stdout);
        return c;
    }
    void cadence_check(std::uint64_t now, bool reproj) {
        if (lock) { cadence = lock; return; }
        if (cadence == 2) {
            if (cad_since && double(now - cad_since) * 1e-9 < dwell_s) return;
            if (late30_at && now - late30_at < 2000000000ull) return;
            const double light = busy_light > 0 ? busy_light : busy_full * (reproj ? 0.35 : 0.8);
            if (gpu_gate && di.gpu_p90_ms > 0 && di.gpu_p90_ms > 0.92 * period() * 1e-6) {   // the GPU cannot hold 60
                ++gpu_holds;
                return;
            }
            if (busy_full > 0 && busy_full + light <= 0.92 * 2.0 * period() * 1e-6) {
                char why[96];
                std::snprintf(why, sizeof why, "a pair fits: %.1f + %.1f ms", busy_full, light);
                set_cadence(1, now, why);
            }
        }
    }

    // ---- the race frame being planned ----
    bool race_on() const { return on && device; }
    bool tl_ok = false;          // the race's timeline (x_prev at xd_prev) holds
    double x_prev = -1;
    std::uint64_t xd_prev = 0;
    double cost_ns = 25e6;       // a frame's time from its x to the display taking it (EMA of the flips' samples)
    std::uint64_t plan_d = 0, plan_deadline = 0;
    double plan_x = 0, plan_l = 0;
    bool plan_late = false;      // x held at the newest tick (the tick did not come by the deadline)
    bool plan_resync = false;    // x re-set to the line (more than 2 ticks off; on the grid: more than a step)
    bool plan_grid = false;      // x on the grid (the 30 Hz step at real time)
    int plan_step = 0;           // the grid's latency moved: -1 a step more, 1 a step less
    int spare_n = 0;             // grid frames in a row that could have shown a step more
    std::uint64_t last_step_ns = 0;
    std::uint64_t steps[2] = {}; // the window's grid latency steps: more, less
    double race_x = -1;          // the last race frame's x (any race frame; -1 after a frame without the race view)
    std::uint64_t last_commit = 0;   // when the last PACE-1 race frame's x was decided
    static constexpr std::uint64_t kMaxWaitNs = 150000000ull;   // a race frame waits this long at most
    bool pend_on = false;            // a race frame is planned (its D and deadline kept until it is queued)
    std::uint64_t pend_first = 0;    // its first look
    std::uint64_t race_since = 0;    // the race view's first frame (its lates are not counted for 2 s)
    void plan_drop() { pend_on = false; }   // the planned frame not drawn (the loop left the race path)
    std::uint64_t resyncs = 0, tot_resyncs = 0;
    int lead() const { return std::clamp(int(std::ceil((cost_ns + 1.5e6) / period())), 1, 4); }
    // true: wait (x is past the newest tick and the frame's deadline has not come); else plan_* hold the frame's D and
    // x
    template <class Feed>
    bool race_plan(const Feed& f, std::uint64_t now, double clock_x) {
        const double L = double(f.last()), lo = double(f.first());
        // the frame's VBlank and deadline are taken once, at its first look, and kept while it waits
        if (!pend_on) {
            const std::uint64_t vc = di.vcount;
            const std::uint64_t ld = std::uint64_t(lead());
            std::uint64_t D = d_prev && d_prev + std::uint64_t(cadence) >= vc + ld ? d_prev + std::uint64_t(cadence) : vc + ld;
            D = std::min(D, vc + 8);
            pend_on = true;
            pend_first = now;
            plan_d = D;
            const std::uint64_t td = vblank_time(D, now);
            plan_deadline = td > std::uint64_t(cost_ns) ? td - std::uint64_t(cost_ns) : 0;
            plan_deadline = std::min(plan_deadline, now + kMaxWaitNs);
        }
        const std::uint64_t D = plan_d;
        const bool capped = now - pend_first >= kMaxWaitNs;
        if (tl_ok && (x_prev < lo || x_prev > L + 1.0)) tl_ok = false;
        plan_resync = false;
        plan_step = 0;
        // the tick there will be at the frame's deadline with 95% (the arrivals' line less their lateness); a frame at
        // x needs tick ceil(x) (the interpolation's second tick)
        const double lexp = fit_ok ? v * (double(D) - cost_ns / period()) + phi - lateness : std::min(clock_x, L);
        plan_grid = vbx && fit_ok && std::fabs(v - 0.5) < 0.0125;   // the 30 Hz step at real time (2.5%)
        double x;
        if (!vbx) x = tl_ok ? std::max(clock_x, x_prev) : clock_x;
        else if (plan_grid) {
            // on the half-tick grid (60: alpha 0 / 0.5) or whole ticks (30: alpha 0): x moves half a tick a VBlank
            // exactly
            const double g = cadence == 2 ? 1.0 : 0.5;
            const double lc = std::floor(lexp + 1e-9);
            if (!tl_ok || std::fabs(x_prev * 2.0 - std::round(x_prev * 2.0)) > 1e-6) x = std::floor(std::min(lc, L) + 1e-9);
            else {
                x = x_prev + 0.5 * double(D - xd_prev);
                if (cadence == 2) x = std::floor(x + 1e-9);
                if (std::ceil(x - 1e-9) > lc + 1e-9) {
                    x -= g;
                    plan_step = -1;
                    if (std::ceil(x - 1e-9) > lc + 1e-9) {   // more than a step off: the newest confident tick at once
                        x = std::floor(std::min(lc, L) + 1e-9);
                        plan_resync = true;
                    }
                    spare_n = 0;
                } else if (std::ceil(x + g - 1e-9) <= lc + 1e-9) {
                    if (++spare_n >= 30 && (!last_step_ns || now - last_step_ns > 2000000000ull)) {
                        x += g;
                        plan_step = 1;
                        spare_n = 0;
                    }
                } else spare_n = 0;
            }
        } else {
            // the game off the 30 Hz step's rate (below real time, a crash's 2-tick frames): x continuous at the ticks'
            // rate
            const double want = lexp - 1.0 + 0.05;
            if (!tl_ok) x = std::min(want, L);
            else {
                const double dd = double(D - xd_prev);
                const double pred = x_prev + v * dd;
                const double e = want - pred;
                if (std::fabs(e) > 2.0) {
                    x = want;
                    plan_resync = true;
                } else {
                    const double lim = 0.15 * v * dd;
                    x = pred + std::clamp(0.1 * e, -lim, lim);
                }
            }
        }
        if (vbx && tl_ok) x = std::max(x, x_prev);
        if (race_x >= lo && race_x <= L) x = std::max(x, race_x);   // (never behind the race frame before, PACE-1's or not)
        x = std::max(x, lo);
        plan_x = x;
        plan_l = L;
        plan_late = false;
        if (x > L + 1e-9) {
            if (now < plan_deadline && !capped) return true;
            // past the deadline without the tick: the newest tick shown (x held)
            if (!capped && tl_ok && L <= x_prev + 1e-9 && last_commit && now - last_commit < 100000000ull) return true;
            plan_x = L;
            plan_late = true;
        }
        return false;
    }
    unsigned wait_us(std::uint64_t now) const {   // a wait's length: to the deadline
        return plan_deadline > now ? unsigned(std::clamp<std::uint64_t>((plan_deadline - now) / 1000u, 100u, 1000u)) : 1000u;
    }
    // the race frame's kind (rpp.plan): reprojected (2) only at 60, after a kept frame, within 1.5 ticks of it
    int reproj_plan(bool ready, int prev_kind, double x_t) const {
        return cadence == 1 && ready && prev_kind == 1 && x_t >= 0 && plan_x > x_t && plan_x - x_t <= 1.5 ? 2 : 1;
    }

    // ---- frames: the render thread's record of each, by the device's frame number ----
    struct Rec {
        std::uint64_t id = 0;
        int kind = 0;           // 0 other, 1 race at 60, 2 race at 30, 3 front end
        int sub = 0;            // race: 0 a whole frame (tick / kept), 1 the other kind (in-between / reprojected)
        std::uint64_t target = 0, start_ns = 0, upd_ns = 0, commit_ns = 0, draw0_ns = 0, done_ns = 0, wait_ns = 0, queue_ns = 0;
        std::uint64_t shift = 0;   // the schedule's shift (d_shift) when it was queued
        double x = -1, l = -1;
        bool tick_late = false;
        std::size_t tick = 0;   // the newest tick at the frame (race: the one x needed)
        double tick_gap_ms = -1, tick_lag_ms = -1;   // its arrival after the tick before; its latch -> arrival
        bool tick_catchup = false;                   // its VBlank started a period late (the game catching up)
    };
    static constexpr std::size_t kRing = 256;
    std::vector<Rec> ring = std::vector<Rec>(kRing);   // (on the heap: the render loop runs on a 1 MB stack)
    // the frame in progress (from the end of the last draw_frame)
    std::uint64_t cur_start = 0, cur_wait = 0, cur_upd = 0;
    void waited(std::uint64_t ns) { cur_wait += ns; }
    void updated(std::uint64_t now) { cur_upd = now; }   // (the last pass's scene update before the frame)
    std::uint64_t pending_target = 0;
    int pending_kind = 0;
    int pending_min = 1;           // the frame's minimum interval after the flip before (the cadence)
    std::uint64_t d_shift = 0;     // VBlanks the schedule moved for late flips
    // the target of the frame about to be queued (race_frame: a PACE-1 race frame planned this pass; fe_frame: a
    // front-end frame); 0: none
    std::uint64_t frame_target(bool race_frame, bool fe_frame, std::uint64_t now, b3gfx::Device& dev) {
        pending_target = 0;
        pending_kind = 0;
        pending_min = 1;
        if (!on || !device) return 0;
        if (race_frame) {
            pending_target = plan_d;
            pending_kind = cadence == 1 ? 1 : 2;
            pending_min = cadence;
        } else if (fe_frame && fe) {
            dev.display_info(di);
            const int want = std::clamp(int(std::floor(fe_interval + 0.1)), 1, 3);
            if (want != fe_cadence) {
                fe_want_n = want == fe_want ? fe_want_n + 1 : 1;
                fe_want = want;
                if (fe_want_n >= 20) { fe_cadence = want; fe_want_n = 0; }
            } else fe_want_n = 0;
            const std::uint64_t vc = di.vcount;
            pending_target = d_prev && d_prev + std::uint64_t(fe_cadence) >= vc + 1 ? d_prev + std::uint64_t(fe_cadence) : vc + 1;
            pending_kind = 3;
            pending_min = fe_cadence;
        } else if (fe_frame) pending_kind = 3;
        (void)now;
        return pending_target;
    }
    // after draw_frame: the frame's record
    template <class Feed>
    void queued(b3gfx::Device& dev, const Feed& f, bool race_frame, bool race_view, int sub, double x, std::uint64_t commit_ns, std::uint64_t draw0_ns,
                std::uint64_t done_ns, std::uint64_t queue_before) {
        if (!on || !device) return;
        race_x = race_view ? x : -1.0;
        dev.display_info(di);
        Rec& r = ring[di.queued % kRing];
        r = Rec{};
        r.id = di.queued;
        r.kind = pending_kind;
        r.sub = sub;
        r.target = pending_target;
        r.shift = d_shift;
        r.start_ns = cur_start ? cur_start : draw0_ns;
        r.upd_ns = cur_upd;
        r.commit_ns = commit_ns;
        r.draw0_ns = draw0_ns;
        r.done_ns = done_ns;
        r.wait_ns = cur_wait;
        r.queue_ns = di.queue_wait_ns - queue_before;
        if (!f.empty()) {
            const std::size_t k = race_frame ? std::min<std::size_t>(std::size_t(std::max(0.0, std::ceil(x - 1e-6))), f.last()) : f.last();
            const std::size_t kk = std::max(k, f.first());
            r.tick = kk;
            if (kk > f.first()) r.tick_gap_ms = (double(f.arrival_ns(kk)) - double(f.arrival_ns(kk - 1))) * 1e-6;
            const std::uint64_t s = f.sched_ns(kk);
            if (s) {
                r.tick_lag_ms = (double(f.arrival_ns(kk)) - double(s & ~b3live::kSchedLate)) * 1e-6;
                r.tick_catchup = b3live::sched_late(s);
            }
        }
        if (race_frame) {
            r.x = x;
            r.l = plan_l;
            r.tick_late = plan_late;
            if (plan_resync) { ++resyncs; ++tot_resyncs; }
            if (plan_step) {
                ++steps[plan_step > 0 ? 1 : 0];
                last_step_ns = commit_ns;
            }
            if (plan_grid) ++w_.grid;
            last_commit = commit_ns;
            x_prev = x;
            xd_prev = plan_d;
            tl_ok = true;
            // the frame's own render-thread time, from its x to draw_frame's end less the display queue's wait
            const double busy = std::max(0.0, double(done_ns - commit_ns) - double(r.queue_ns)) * 1e-6;
            if (sub == 0) busy_full += (busy > busy_full ? 0.2 : 0.05) * (busy - busy_full);
            else if (cadence == 1) busy_light += (busy > busy_light ? 0.2 : 0.05) * (busy - busy_light);
            if (!race_since) race_since = done_ns;
            ++w_.race_frames;
            if (plan_late) ++w_.tick_late;
            w_.lat_sum += std::max(0.0, plan_l - x);
        } else {
            tl_ok = false;
            if (!race_view) race_since = 0;
        }
        pend_on = false;
        if (cur_wait) { ++w_.waits; w_.wait_ns += cur_wait; }
        d_prev = pending_target;
        pending_target = 0;
        pending_kind = 0;
        cur_start = done_ns;
        cur_wait = 0;
        cur_upd = 0;
    }

    // ---- the flips: lates, the frames' time to the display, the window's numbers ----
    struct Gap { unsigned vb = 0; std::uint64_t vc = 0; double ms = 0; std::string why; };
    struct Win {
        std::uint64_t presents = 0, by_kind[4] = {}, hist[5] = {}, race_frames = 0, tick_late = 0, waits = 0, wait_ns = 0, late = 0;
        std::uint64_t race_n[3] = {}, held = 0, grid = 0, miss = 0;
        double race_vb[3] = {}, iv_sum = 0, iv_sq = 0, sp_sum = 0, sp_sq = 0, lat_sum = 0;
        std::uint64_t iv_n = 0, sp_n = 0;
        std::vector<Gap> gaps;
    } w_;
    std::uint64_t tot_miss = 0;
    std::uint64_t tot_presents = 0, tot_hist[5] = {}, tot_late = 0, tot_tick_late = 0, tot_switch[2] = {};
    double tot_race_vb[3] = {};
    std::uint64_t prev_flip_ns = 0, prev_flip_vc = 0, win_from = 0;
    double prev_race_x = -1;
    std::uint64_t prev_race_vc = 0;
    std::vector<b3gfx::Device::FlipInfo> fl_ = std::vector<b3gfx::Device::FlipInfo>(64);
    std::vector<b3gfx::Device::FlipInfo>* tee = nullptr;   // B3NATIVE_MOTION_DISPLAY: the flips copied for live.cpp's DisplayMotion
    // every pass of the loop, after the feed's drain: the display clock, the new ticks, the flips, the cadence, the
    // line
    template <class Feed>
    void pass(b3gfx::Device& dev, const Feed& f, std::uint64_t now, bool reproj) {
        if (!on || !device) return;
        dev.display_info(di);
        ticks(f, now);
        flips(dev, now);
        cadence_check(now, reproj);
    }
    void flips(b3gfx::Device& dev, std::uint64_t now) {
        if (!win_from) win_from = now;
        for (;;) {
            const std::size_t n = dev.take_flips(fl_.data(), fl_.size());
            for (std::size_t i = 0; i < n; ++i) flip(fl_[i]);
            if (tee && tee->size() < 4096) tee->insert(tee->end(), fl_.begin(), fl_.begin() + std::ptrdiff_t(n));   // M0's copy
            if (n < 64) break;
        }
        if (log_s > 0 && double(now - win_from) * 1e-9 >= log_s) line(false, now);
    }
    void flip(const b3gfx::Device::FlipInfo& fi) {
        const Rec* r = ring[fi.frame % kRing].id == fi.frame ? &ring[fi.frame % kRing] : nullptr;
        const int kind = r ? r->kind : 0;
        ++w_.presents;
        ++tot_presents;
        ++w_.by_kind[kind];
        if (prev_flip_ns && fi.interval) {
            ++w_.hist[std::min(fi.interval, 5u) - 1];
            ++tot_hist[std::min(fi.interval, 5u) - 1];
            const double ms = double(fi.flip_ns - prev_flip_ns) * 1e-6;
            w_.iv_sum += ms;
            w_.iv_sq += ms * ms;
            ++w_.iv_n;
        }
        // a race frame's time from its x to the display taking it (which says nothing of its time)
        if (r && (kind == 1 || kind == 2) && r->commit_ns && fi.ready_ns > r->commit_ns && (!prev_flip_ns || fi.ready_ns > prev_flip_ns + 1500000)) {
            const double s = double(fi.ready_ns - r->commit_ns);
            cost_ns += (s > cost_ns ? 0.25 : 0.05) * (s - cost_ns);
            cost_ns = std::clamp(cost_ns, 8e6, 60e6);
        }
        // a flip later than its VBlank (as moved by the late flips before it): the frames after it are held to it
        // (their minimum interval), so the schedule moves with it (the next frame planned one cadence after the flip)
        bool late = false;
        if (r && r->target) {
            const std::uint64_t due = r->target + (d_shift - r->shift);
            if (fi.vcount > due) {
                const std::uint64_t k = fi.vcount - due;
                late = true;
                d_shift += k;
                if (d_prev) d_prev += k;
            }
        }
        if (r && (kind == 1 || kind == 2)) {
            const unsigned iv = fi.interval;
            w_.race_vb[kind] += double(iv);
            tot_race_vb[kind] += double(iv);
            ++w_.race_n[kind];
            if (late) { ++w_.late; ++tot_late; }
            const bool settled = race_since && fi.flip_ns > race_since + 2000000000ull;   // (not the race start's frames)
            // a miss = a race frame shown more than a cadence after the race frame before (late against its VBlank),
            // not for a late tick (the game's)
            const bool miss = prev_race_x >= 0 && fi.interval > unsigned(kind) && !r->tick_late;
            if (miss) { ++w_.miss; ++tot_miss; }
            if (kind == 1 && lock == 0 && settled) {
                late_win.push_back(miss ? 1 : 0);
                if (late_win.size() > 60) late_win.pop_front();
                int nl = 0;
                for (std::uint8_t b : late_win) nl += b;
                if (nl >= late_drop && cadence == 1) {
                    char why[96];
                    std::snprintf(why, sizeof why, "%d frames missed their VBlank in the last %zu", nl, late_win.size());
                    set_cadence(2, fi.flip_ns, why);
                }
            }
            if (kind == 1 && lock == 0 && settled && gpu_gate && cadence == 1) {   // the GPU gate's drop
                gpu_over_n = di.gpu_p90_ms > 1.03 * period() * 1e-6 ? gpu_over_n + 1 : 0;
                if (gpu_over_n >= 10) {
                    char why[96];
                    std::snprintf(why, sizeof why, "the GPU's p90 %.1f ms over a VBlank for %d race frames", di.gpu_p90_ms, gpu_over_n);
                    gpu_over_n = 0;
                    ++gpu_drops;
                    set_cadence(2, fi.flip_ns, why);
                }
            }
            if (kind == 2 && miss && settled) late30_at = fi.flip_ns;
            // the motion: x per shown VBlank (consecutive race frames)
            if (prev_race_x >= 0 && fi.vcount > prev_race_vc && r->x >= prev_race_x) {
                const double sp = (r->x - prev_race_x) / double(fi.vcount - prev_race_vc);
                w_.sp_sum += sp;
                w_.sp_sq += sp * sp;
                ++w_.sp_n;
            }
            prev_race_x = r->x;
            prev_race_vc = fi.vcount;
        } else {
            prev_race_x = -1;
        }
        // a gap: 2 or more VBlanks over the frame's cadence (race), over 3 (others)
        const unsigned expect = kind == 1 ? 1u : kind == 2 ? 2u : kind == 3 ? unsigned(fe_cadence) : 1u;
        if (prev_flip_ns && fi.interval >= expect + 2 && fi.interval >= 3) {
            Gap g;
            g.vb = fi.interval;
            g.vc = fi.vcount;
            g.ms = double(fi.flip_ns - prev_flip_ns) * 1e-6;
            g.why = cause(fi, r, g.ms);
            w_.gaps.push_back(g);
            std::sort(w_.gaps.begin(), w_.gaps.end(), [](const Gap& a, const Gap& b) { return a.vb > b.vb; });
            if (w_.gaps.size() > 4) w_.gaps.pop_back();
        }
        prev_flip_ns = fi.flip_ns;
        prev_flip_vc = fi.vcount;
    }
    std::string cause(const b3gfx::Device::FlipInfo& fi, const Rec* r, double gap_ms) const {
        char b[400];
        if (!r) {
            std::snprintf(b, sizeof b, "frame %llu not recorded (not a PACE-1 frame)", (unsigned long long)fi.frame);
            return b;
        }
        static const char* const kinds[] = {"other", "race 60", "race 30", "front end"};
        const double wait = double(r->wait_ns) * 1e-6, queue = double(r->queue_ns) * 1e-6;
        const double draw = double(r->done_ns - r->draw0_ns) * 1e-6;
        const double lists = r->draw0_ns > r->upd_ns && r->upd_ns ? double(r->draw0_ns - r->upd_ns) * 1e-6 : 0.0;   // (the last update to draw_frame)
        const double busy = std::max(0.0, double(r->done_ns - r->start_ns) * 1e-6 - wait - queue);
        const double gpu = fi.ready_ns > r->done_ns ? double(fi.ready_ns - r->done_ns) * 1e-6 : 0.0;
        const double hold = fi.flip_ns > fi.ready_ns ? double(fi.flip_ns - fi.ready_ns) * 1e-6 : 0.0;
        const char* who;
        if (draw > 80.0) who = "draw_frame itself (the device: a shot, a GPU finish or a check)";
        else if (r->tick_late || wait >= 0.4 * gap_ms) who = "the game (its tick late)";
        else if (queue >= 0.4 * gap_ms) who = "the display queue (frames before it / the GPU)";
        else if (gpu >= 0.4 * gap_ms) who = "the GPU";
        else if (busy >= 0.4 * gap_ms) who = "the render thread";
        else who = "mixed";
        int n = std::snprintf(b, sizeof b, "%s: frame %llu (%s) waited %.1f ms for tick %zu", who, (unsigned long long)fi.frame, kinds[r->kind & 3], wait,
                              r->tick);
        if (r->tick_gap_ms >= 0) n += std::snprintf(b + n, sizeof b - std::size_t(n), " (it came %.1f ms after the tick before", r->tick_gap_ms);
        if (r->tick_lag_ms >= 0) n += std::snprintf(b + n, sizeof b - std::size_t(n), ", %.1f ms after its latch", r->tick_lag_ms);
        if (r->tick_gap_ms >= 0) n += std::snprintf(b + n, sizeof b - std::size_t(n), "%s)", r->tick_catchup ? ", the game catching up" : "");
        if (r->tick_late) n += std::snprintf(b + n, sizeof b - std::size_t(n), ", x held");
        std::snprintf(b + n, sizeof b - std::size_t(n), "; busy %.1f (events / drain / update %.1f, lists %.1f, draw_frame %.1f), queue %.1f, GPU %.1f, display "
                      "%.1f ms%s", busy, std::max(0.0, busy - lists - draw), lists, draw, queue, gpu, hold, r->target && fi.vcount > r->target ? "; past its VBlank" : "");
        return b;
    }
    void line(bool final, std::uint64_t now) {
        const double secs = win_from && now > win_from ? double(now - win_from) * 1e-9 : 0.0;
        auto u = [](std::uint64_t x) { return static_cast<unsigned long long>(x); };
        const double ivm = w_.iv_n ? w_.iv_sum / double(w_.iv_n) : 0.0;
        const double ivs = w_.iv_n ? std::sqrt(std::max(0.0, w_.iv_sq / double(w_.iv_n) - ivm * ivm)) : 0.0;
        const double spm = w_.sp_n ? w_.sp_sum / double(w_.sp_n) : 0.0;
        const double sps = w_.sp_n ? std::sqrt(std::max(0.0, w_.sp_sq / double(w_.sp_n) - spm * spm)) : 0.0;
        std::printf("[b3live] PACE-1 pacing (B3NATIVE_PACE1 %d, LOCK %s, VBLANK_X %d, FE %d)%s %.1f s: %llu presents (race at 60 %llu, at 30 %llu, front end %llu, "
                    "other %llu); intervals 1: %llu, 2: %llu, 3: %llu, 4: %llu, 5+: %llu; interval mean %.2f ms, sd %.2f ms; race at 60 %.1f s, at 30 %.1f "
                    "s, cadence now %d (dwell %.0f s), switches to 30 %llu, to 60 %llu%s%s; race motion %.4f ticks a shown VBlank, cv %.3f (%llu); late "
                    "frames %llu, missed their VBlank %llu, late ticks %llu (x held), waits %llu (%.2f ms each); latency %.2f ticks behind the newest; x on the grid %llu, its "
                    "latency steps +%llu -%llu, re-set %llu; ticks %.4f a VBlank (lateness %.2f); frame time to the display %.1f ms; front-end cadence %d "
                    "(ticks every %.2f VBlanks)\n",
                    on ? 1 : 0, lock == 0 ? "auto" : lock == 1 ? "60" : "30", vbx ? 1 : 0, fe ? 1 : 0, final ? " at the end, last" : "", secs, u(w_.presents),
                    u(w_.by_kind[1]), u(w_.by_kind[2]), u(w_.by_kind[3]), u(w_.by_kind[0]), u(w_.hist[0]), u(w_.hist[1]), u(w_.hist[2]), u(w_.hist[3]),
                    u(w_.hist[4]), ivm, ivs, w_.race_vb[1] * period() * 1e-9, w_.race_vb[2] * period() * 1e-9, cadence, dwell_s, u(switches[0]),
                    u(switches[1]), last_reason.empty() ? "" : " (last: ", last_reason.empty() ? "" : (last_reason + ")").c_str(), spm,
                    spm > 0 ? sps / spm : 0.0, u(w_.sp_n), u(w_.late), u(w_.miss), u(w_.tick_late), u(w_.waits), w_.waits ? double(w_.wait_ns) * 1e-6 / double(w_.waits) : 0.0,
                    w_.race_frames ? w_.lat_sum / double(w_.race_frames) : 0.0, u(w_.grid), u(steps[0]), u(steps[1]), u(resyncs), v, lateness,
                    cost_ns * 1e-6, fe_cadence, fe_interval);
        if (gpu_gate)
            std::printf("[b3live] GPU-14 PACE-1 GPU gate (B3NATIVE_PACE_GPU 1): GPU p90 now %.1f ms; drops to 30 by the gate %llu, rises held back %llu "
                        "checks; presents at 1 VBlank %.1f%%, 2 %.1f%%, 3+ %.1f%%\n",
                        di.gpu_p90_ms, u(gpu_drops), u(gpu_holds), w_.presents ? 100.0 * double(w_.hist[0]) / double(w_.presents) : 0.0,
                        w_.presents ? 100.0 * double(w_.hist[1]) / double(w_.presents) : 0.0,
                        w_.presents ? 100.0 * double(w_.hist[2] + w_.hist[3] + w_.hist[4]) / double(w_.presents) : 0.0);
        gpu_drops = gpu_holds = 0;
        if (!w_.gaps.empty()) {
            std::printf("[b3live] PACE-1 gaps (the window's longest):");
            for (const Gap& g : w_.gaps) std::printf(" [VBlank %llu: %u VBlanks, %.0f ms: %s]", u(g.vc), g.vb, g.ms, g.why.c_str());
            std::printf("\n");
        }
        if (final)
            std::printf("[b3live] PACE-1 totals: %llu presents; intervals 1: %llu, 2: %llu, 3: %llu, 4: %llu, 5+: %llu; race at 60 %.1f s, at 30 %.1f s; "
                        "switches to 30 %llu, to 60 %llu; late frames %llu, missed %llu; x re-set %llu\n",
                        u(tot_presents), u(tot_hist[0]), u(tot_hist[1]), u(tot_hist[2]), u(tot_hist[3]), u(tot_hist[4]), tot_race_vb[1] * period() * 1e-9,
                        tot_race_vb[2] * period() * 1e-9, u(tot_switch[0]), u(tot_switch[1]), u(tot_late), u(tot_miss), u(tot_resyncs));
        std::fflush(stdout);
        w_ = Win{};
        switches[0] = switches[1] = 0;
        steps[0] = steps[1] = 0;
        resyncs = 0;
        win_from = now;
    }
    // at the loop's start: the device's clock, the start line
    void start(b3gfx::Device& dev, bool present60, bool paced) {
        b3gfx::Device::DisplayInfo d;
        device = dev.display_info(d);
        if (lock) cadence = lock;
        std::printf("[b3live] PACE-1 (B3NATIVE_PACE1 %d): %s; race frames %s; LOCK %s, VBLANK_X %d (x from the frame's VBlank), FE %d (the front end "
                    "held to a steady cadence); a line every %.0f s (B3NATIVE_PACE_LOG)\n",
                    on ? 1 : 0, device ? "the device's display clock" : "no display clock on this device: off",
                    present60 && paced ? "paced (the 60 mode)" : "not paced (only the front end's cadence)", lock == 0 ? "auto (60 / 30)" : lock == 1 ? "60" : "30",
                    vbx ? 1 : 0, fe ? 1 : 0, log_s);
        std::fflush(stdout);
    }
};

}  // namespace b3replay

#endif
