// the race's FRAME RATE setting, "60" (the default), "45", "30" or "60 (Auto)" (60/30). Presentation only: the game's speed (30 Hz steps, the
// pacer, CATCHUP) is decided on the game thread and never read or changed here.
//    callback's hold, as the front end's FE_HOLD) and its x the display clock's own (time based; WP-SCHED's half-tick
//    pair plan off): CRASH30's path for all race views.
//    a clean dwell. Down when any of: (a) CATCHUP engaged (the clock's records of 2-4 steps in 3 race frames within
//    0.5 s); (b) the GPU's busy p90 of the last 20 frames over B3NATIVE_FRAMERATE_GPU_MS (default 18.5) for 10 race
//    frames in a row; (c) B3NATIVE_FRAMERATE_LATE (default 8) or more flips of 2+ VBlanks among >= 20 race flips in the
//    last second (the frames since the last rise only). Up when, for the dwell, no CATCHUP and the GPU p90 (when known)
//    at most B3NATIVE_FRAMERATE_UP_GPU_MS (default 17.0). The dwell is B3NATIVE_FRAMERATE_UP_MS (default 2000); a fall
//    within 10 s of a rise doubles it (max 30 s), a fall later resets it.
#ifndef B3REPLAY_FRAMERATE_H
#define B3REPLAY_FRAMERATE_H

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace b3replay {

// B3NATIVE_FRAMERATE_LOAD: the game thread's own ms a step (us; b3r_game_load, inproc.cpp, the same module) and when it
// came (b3live::clock_ns; 0: never)
inline std::atomic<std::uint32_t> g_game_load_us{0};
inline std::atomic<std::uint64_t> g_game_load_ns{0};

struct FrameRateCtl {
    enum : int { k60 = 0, kAuto = 1, k30 = 2, k45 = 3 };
    static constexpr double kVblankNs = 1e9 / 59.94;
    static constexpr std::uint64_t kSec = 1000000000ull;

    int mode = k60;
    bool env_set = false;   // B3NATIVE_FRAMERATE given: the setting row is not read
    bool used = false;      // a mode other than 60 seen (live.cpp then manages the hold)

    // ---- tunables ----
    int late_max = 8;
    int late_max_race = 0;   // B3NATIVE_FRAMERATE_LATE_RACE: rule (c)'s threshold outside Crash Mode (0: late_max)
    std::uint64_t late_race_falls = 0, late_spared = 0;   // falls at late_max_race; windows at >= late_max that did not fall
    bool late_spared_on = false;
    double gpu_ms = 18.5, up_gpu_ms = 17.0;   // (16.5 / 15.0 dropped a normal race to 30 at frame 15 and never came back: race GPU p90 12.5-16+)
    int gpu_n = 10;
    std::uint64_t dwell_base = 2 * kSec, dwell_max = 30 * kSec;
    std::uint64_t grace_ns = 4 * kSec, race_start_ns = 0;
    bool cu_rule = true;
    std::uint64_t quick_fall_ns = 10 * kSec;   // a fall this soon after a rise doubles the dwell
    // B3NATIVE_FRAMERATE_LOAD 0 off / 1 the rise gated / 2 also the early fall: the meters' levels (ms)
    int load = 0;
    double load_game_fit = 24.0, load_game_over = 27.0, load_own_fit = 12.0, load_own_over = 15.0, load_gpu_fit = 15.5;
    std::uint64_t load_hold = kSec;

    // ---- Auto's state ----
    bool low = false;   // at 30 now
    std::uint64_t dwell = 2 * kSec, last_up_ns = 0, last_down_ns = 0, clean_since = 0;
    std::uint64_t cu_ns[3] = {};   // the last 3 race frames with CATCHUP engaged
    int gpu_over = 0;
    struct Sample { std::uint64_t ns, pt, pl, ot, ol; };   // the pipe's flips (all, late) and the loop's own intervals
    Sample ring[128] = {};
    unsigned head = 0, count = 0;
    std::uint64_t own_total = 0, own_late = 0, prev_race_ns = 0, last_race_ns = 0;
    // the loop's own ms a pass (EMA 1/16 over race frames; 0 unknown), the fit's start, the early fall's run
    double own_ema = 0;
    std::uint64_t fit_since = 0, load_low_frames = 0, probes_skipped = 0, load_ups = 0, load_downs = 0, load_explained = 0;
    int load_over_n = 0;

    // ---- 45: three frames in four VBlanks (the display callback's 1-1-2, Device::set_cadence45) ----
    bool cad45 = false;           // the last race frame was in the 45 cadence
    std::uint64_t even_ns = 0, even_now = 0;   // the last race frame's time on the even grid, its loop time (0: none)
    double even_step = 0;                      // the mean time between the loop's race frames (4/3 VBlank at 45)
    // The time a 45 frame's x is taken at. The loop's own times follow the 1-1-2 flips a few frames late, so a step of
    // two VBlanks could go on the screen for one: the grid advances by the mean step and leans to the loop's time. The
    // mean is measured, so where 45 is not reached (a heavy crash at a steady 2 VBlanks) the grid settles there too.
    // Half a VBlank early, so that its lead over the loop's time does not run past the newest tick; never past `now`,
    // never before `floor_ns` (the display clock's last time).
    std::uint64_t x_time45(std::uint64_t now, std::uint64_t floor_ns) {
        constexpr double k45Step = kVblankNs * 4.0 / 3.0;
        const double dt = even_now && now > even_now ? double(now - even_now) : 0.0;
        const double step = even_step + (dt - even_step) / 16.0;
        const double err = double(now) - (double(even_ns) + step);
        if (!even_now || dt > 4.0 * kVblankNs || std::fabs(err) > 4.0 * kVblankNs) {   // the first frame, or a hitch: afresh
            even_ns = now;
            if (!even_now) even_step = k45Step;
        } else {
            even_step = step;
            even_ns = std::uint64_t(double(even_ns) + step + err / 8.0);
        }
        even_now = now;
        return std::min(now, std::max(floor_ns, even_ns - std::uint64_t(kVblankNs * 0.5)));
    }

    // ---- the state shown and the stats ----
    bool held = false;   // the last race frame was held at 30 (applies to the next frame's planning)
    std::uint64_t ns60 = 0, ns30 = 0, ns60_all = 0, ns30_all = 0, switches = 0, switches_all = 0, downs = 0, ups = 0;
    std::uint64_t sum_at = 1800;

    // the FRAME RATE row's stored value (settings.h vita_frame_rate)
    static int from_setting(int v) { return v == 1 ? k30 : v == 2 ? k60 : v == 3 ? k45 : kAuto; }
    static const char* name(int m) { return m == k30 ? "30" : m == k45 ? "45" : m == kAuto ? "60 (Auto)" : "60"; }

    FrameRateCtl() {
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE"); e && *e) {
            env_set = true;
            if (!std::strcmp(e, "30")) mode = k30;
            else if (!std::strcmp(e, "45")) mode = k45;
            else if (!std::strcmp(e, "60")) mode = k60;
            else if (!std::strcmp(e, "60auto") || !std::strcmp(e, "auto") || !std::strcmp(e, "0")) mode = kAuto;
            else {
                mode = kAuto;
                std::printf("[b3live] FRAMERATE: B3NATIVE_FRAMERATE=%s not known (60auto, 30, 45, 60): 60 (Auto)\n", e);
            }
        }
#if defined(__vita__)
        if (!env_set) mode = kAuto;   // the setting's default until the page's settings are loaded
#endif
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_CATCHUP"); e && *e) cu_rule = std::atoi(e) != 0;
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_QUICK_MS"); e && *e)
            quick_fall_ns = std::uint64_t(std::clamp(std::atoi(e), 0, 60000)) * 1000000ull;
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_GRACE_MS"); e && *e)
            grace_ns = std::uint64_t(std::clamp(std::atoi(e), 0, 60000)) * 1000000ull;
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_LATE"); e && *e) late_max = std::clamp(std::atoi(e), 1, 60);
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_LATE_RACE"); e && *e) late_max_race = std::clamp(std::atoi(e), 0, 60);
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_GPU_MS"); e && *e) gpu_ms = std::clamp(std::atof(e), 5.0, 60.0);
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_UP_GPU_MS"); e && *e) up_gpu_ms = std::clamp(std::atof(e), 5.0, 60.0);
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_UP_MS"); e && *e)
            dwell_base = std::uint64_t(std::clamp(std::atoi(e), 100, 30000)) * 1000000ull;
        dwell = dwell_base;
        used = mode != k60;
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_LOAD"); e && *e) load = std::clamp(std::atoi(e), 0, 2);
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_LOAD_GAME_MS"); e && *e) load_game_fit = std::clamp(std::atof(e), 1.0, 200.0);
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_LOAD_GAME_OVER_MS"); e && *e) load_game_over = std::clamp(std::atof(e), 1.0, 200.0);
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_LOAD_OWN_MS"); e && *e) load_own_fit = std::clamp(std::atof(e), 1.0, 200.0);
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_LOAD_OWN_OVER_MS"); e && *e) load_own_over = std::clamp(std::atof(e), 1.0, 200.0);
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_LOAD_GPU_MS"); e && *e) load_gpu_fit = std::clamp(std::atof(e), 0.0, 60.0);
        if (const char* e = std::getenv("B3NATIVE_FRAMERATE_LOAD_HOLD_MS"); e && *e)
            load_hold = std::uint64_t(std::clamp(std::atoi(e), 100, 30000)) * 1000000ull;
    }
    // the game's ms a step (0: unknown: never handed over, or older than 250 ms)
    static double game_load_ms(std::uint64_t now) {
        const std::uint64_t at = g_game_load_ns.load(std::memory_order_acquire);
        if (!at || (now > at && now - at > kSec / 4)) return 0;
        return double(g_game_load_us.load(std::memory_order_relaxed)) * 1e-3;
    }
    void start_line() const {
        char lt[320] = "", lr[160] = "";
        if (late_max_race > 0)
            std::snprintf(lr, sizeof lr, "; LATE_RACE (B3NATIVE_FRAMERATE_LATE_RACE): %d+ late flips a second outside Crash Mode (Crash Mode %d)",
                          late_max_race, late_max);
        if (load > 0)
            std::snprintf(lt, sizeof lt, "; LOAD %d (B3NATIVE_FRAMERATE_LOAD): up after %.1f s with game <= %.1f ms a step, loop <= "
                          "%.1f ms a pass, GPU p90 <= %.1f ms; no blind probe while known and not fitting (over: game >= %.1f, "
                          "loop >= %.1f, GPU p90 > %.1f)%s", load, double(load_hold) * 1e-9, load_game_fit, load_own_fit, load_gpu_fit,
                          load_game_over, load_own_over, gpu_ms, load == 2 ? "; down on game or loop over x 10 frames" : "");
        std::printf("[b3live] FRAMERATE: %s (%s); Auto: down on CATCHUP, GPU p90 > %.1f ms x %d frames or %d+ late flips a "
                    "second, up after %.1f s clean (GPU p90 <= %.1f ms)%s%s\n", name(mode),
                    env_set ? "B3NATIVE_FRAMERATE" :
#if defined(__vita__)
                              "the FRAME RATE setting",
#else
                              "the default",
#endif
                    gpu_ms, gpu_n, late_max, double(dwell_base) * 1e-9, up_gpu_ms, lr, lt);
        std::fflush(stdout);
    }
    // The setting row (live): a change applies from the next race frame
    void set_mode(int m, std::uint64_t frame) {
        if (env_set || m == mode) return;
        std::printf("[b3live] FRAMERATE: the setting %s -> %s at frame %llu\n", name(mode), name(m), (unsigned long long)frame);
        std::fflush(stdout);
        mode = m;
        if (m != k60) used = true;
        low = false;
        dwell = dwell_base;
        gpu_over = 0;
        count = 0;
        fit_since = 0;
        load_over_n = 0;
        late_spared_on = false;
    }

    // One loop pass. `race`: a race frame drawn in one view (not photo mode); `forced`: CRASH30 wants the hold;
    // `catchup`: the clock saw records of 2-4 steps (clock.h spans_now); `gpu_p90_ms`: 0 when not known
    bool frame(bool race, std::uint64_t now, std::uint64_t frame_no, bool forced, bool catchup, double gpu_p90_ms,
               std::uint64_t pipe_total, std::uint64_t pipe_one, double own_ms, double game_ms, bool crash_mode) {
        cad45 = race && mode == k45 && !forced;
        if (!cad45) even_now = 0;
        if (!race) {
            prev_race_ns = 0;
            if (last_race_ns && now > last_race_ns + kSec && (low || count)) {   // out of the race: Auto afresh at 60
                low = false;
                count = 0;
                gpu_over = 0;
                dwell = dwell_base;
                race_start_ns = 0;
                fit_since = 0;
                load_over_n = 0;
                own_ema = 0;
                late_spared_on = false;
            }
            set_held(false, frame_no, "not a race frame", now);
            return held;
        }
        if (prev_race_ns && now > prev_race_ns && now - prev_race_ns < kSec / 4) {   // this frame's time, by the state shown
            const std::uint64_t dt = now - prev_race_ns;
            (held ? ns30 : ns60) += dt;
            (held ? ns30_all : ns60_all) += dt;
            const double dv = std::floor(double(dt) / kVblankNs + 0.5);
            ++own_total;
            if (dv >= 2.0) ++own_late;
        }
        prev_race_ns = last_race_ns = now;
        if (!race_start_ns) race_start_ns = now;
        ring[head] = {now, pipe_total, pipe_total >= pipe_one ? pipe_total - pipe_one : 0, own_total, own_late};
        head = (head + 1) % 128;
        count = std::min(count + 1, 128u);
        if (catchup) {
            cu_ns[0] = cu_ns[1];
            cu_ns[1] = cu_ns[2];
            cu_ns[2] = now;
        }
        gpu_over = gpu_p90_ms > gpu_ms ? gpu_over + 1 : 0;
        if (load > 0 && own_ms > 0) own_ema = own_ema > 0 ? own_ema + (own_ms - own_ema) / 16.0 : own_ms;
        const char* why = nullptr;
        char buf[160];
        if (mode == kAuto) {
            const bool cu = cu_ns[0] && now - cu_ns[0] < kSec / 2;
            const int ld = load > 0 ? load_state(game_ms, gpu_p90_ms) : 0;   // 0 unknown, 1 fits, 2 between, 3 over
            if (!low && now - race_start_ns < grace_ns) {
                // the race's first second(s) (the start, the loading tail) flip late and latched Auto at 30
            } else if (!low) {
                std::uint64_t total = 0, late = 0;
                window(now, total, late);
                const int lm = (!crash_mode && late_max_race > 0) ? late_max_race : late_max;   // the race threshold
                if (load == 2)   // the game or the loop at its over level, race frames in a row
                    load_over_n = (game_ms > 0 && game_ms >= load_game_over) || (own_ema > 0 && own_ema >= load_own_over) ? load_over_n + 1 : 0;
                if (cu && cu_rule) why = "CATCHUP engaged (3 frames in 0.5 s)";
                else if (gpu_over >= gpu_n) {
                    std::snprintf(buf, sizeof buf, "GPU p90 %.1f ms over %.1f for %d frames", gpu_p90_ms, gpu_ms, gpu_over);
                    why = buf;
                } else if (total >= 20 && late >= std::uint64_t(lm)) {
                    std::snprintf(buf, sizeof buf, "%llu of %llu flips at 2+ VBlanks in 1 s%s", (unsigned long long)late,
                                  (unsigned long long)total, lm != late_max ? " (LATE_RACE)" : "");
                    why = buf;
                    if (lm != late_max) ++late_race_falls;
                } else if (load == 2 && load_over_n >= 10) {
                    std::snprintf(buf, sizeof buf, "load over (game %.1f ms a step, loop %.1f ms a pass, GPU p90 %.1f ms) for %d frames",
                                  game_ms, own_ema, gpu_p90_ms, load_over_n);
                    why = buf;
                    ++load_downs;
                }
                if (lm != late_max) {   // a window at _LATE or more that did not fall (counted once a run of frames)
                    const bool sp = !why && total >= 20 && late >= std::uint64_t(late_max);
                    late_spared += sp && !late_spared_on;
                    late_spared_on = sp;
                }
                if (why) {
                    low = true;
                    late_spared_on = false;
                    ++downs;
                    if (load > 0 && ld == 3) {   // an explained fall (the meters over): the dwell at its base
                        dwell = dwell_base;
                        ++load_explained;
                    } else {
                        dwell = last_up_ns && now - last_up_ns < quick_fall_ns ? std::min(dwell * 2, dwell_max) : dwell_base;
                    }
                    last_down_ns = clean_since = now;
                    fit_since = 0;
                    load_over_n = 0;
                }
            } else {
                // CATCHUP's clock records (spans_now) fire all the time at the 30 hold (a 30 Hz step against a 2-VBlank
                // frame), so the hold cannot tell whether 60 would keep up
                (void)cu;
                if (load > 0 && ld != 0) {
                    // the meters known: up only after a fit of load_hold; otherwise no blind probe (one counted each
                    // time the dwell's probe would have fired)
                    if (ld == 1) {
                        if (!fit_since) fit_since = now;
                        if (now - fit_since >= load_hold) {
                            low = false;
                            ++ups;
                            ++load_ups;
                            last_up_ns = now;
                            std::snprintf(buf, sizeof buf, "load fits %.1f s (game %.1f ms a step, loop %.1f ms a pass, GPU p90 %.1f ms)",
                                          double(now - fit_since) * 1e-9, game_ms, own_ema, gpu_p90_ms);
                            why = buf;
                            dwell = dwell_base;
                            fit_since = 0;
                        }
                    } else {
                        fit_since = 0;
                        if (now - clean_since >= dwell) {
                            ++probes_skipped;
                            if (probes_skipped <= 50)
                                std::printf("[b3live] FRAMERATE LOAD: frame %llu: the probe after %.1f s skipped: load %s (game %.1f ms a "
                                            "step, loop %.1f ms a pass, GPU p90 %.1f ms) (skip %llu)\n", (unsigned long long)frame_no,
                                            double(now - clean_since) * 1e-9, ld == 3 ? "over" : "between fit and over", game_ms,
                                            own_ema, gpu_p90_ms, (unsigned long long)probes_skipped);
                            clean_since = now;
                        }
                    }
                } else {
                    fit_since = 0;   // the meters unknown break the fit's run (load_hold is continuous)
                    const bool clean = !(gpu_p90_ms > 0 && gpu_p90_ms > up_gpu_ms);
                    if (!clean) clean_since = now;
                    else if (now - clean_since >= dwell) {
                        low = false;
                        ++ups;
                        last_up_ns = now;
                        std::snprintf(buf, sizeof buf, "%.1f s clean (GPU p90 %.1f ms)", double(now - clean_since) * 1e-9, gpu_p90_ms);
                        why = buf;
                    }
                }
                if (load > 0 && ++load_low_frames % 300 == 0) {
                    std::printf("[b3live] FRAMERATE LOAD: frame %llu low: game %.1f (<=%.1f/>=%.1f) loop %.1f (<=%.1f/>=%.1f) GPU p90 %.1f "
                                "(<=%.1f): %s; probes skipped %llu\n", (unsigned long long)frame_no, game_ms, load_game_fit,
                                load_game_over, own_ema, load_own_fit, load_own_over, gpu_p90_ms, load_gpu_fit,
                                ld == 1 ? "fits" : ld == 2 ? "between" : ld == 3 ? "over" : "unknown", (unsigned long long)probes_skipped);
                    std::fflush(stdout);
                }
            }
        }
        const bool want = forced || mode == k30 || (mode == kAuto && low);
        if (!why) why = forced ? "CRASH30" : mode == k30 ? "FRAME RATE 30" : "race";
        set_held(want, frame_no, why, now);
        return held;
    }
    // The summary every 1800 loop frames (race time at 60 / 30 since the last one; switches)
    void summary(std::uint64_t frame_no) {
        if (frame_no < sum_at) return;
        sum_at = frame_no + 1800;
        if (!used && ns30 == 0 && ns60 == 0) return;
        const double t = double(ns60 + ns30) * 1e-9;
        char lt[192] = "", lr[160] = "";
        if (late_max_race > 0)
            std::snprintf(lr, sizeof lr, "; late rule: %llu falls at the race threshold %d, %llu late-flip windows at or above %d that did not fall",
                          (unsigned long long)late_race_falls, late_max_race, (unsigned long long)late_spared, late_max);
        if (load > 0)
            std::snprintf(lt, sizeof lt, "; LOAD %d: %llu up on a fit, %llu down on load over, %llu falls explained, %llu probes skipped",
                          load, (unsigned long long)load_ups, (unsigned long long)load_downs, (unsigned long long)load_explained,
                          (unsigned long long)probes_skipped);
        if (t > 0)
            std::printf("[b3live] FRAMERATE %s summary at frame %llu: race %.1f s not held, %.1f s at 30 (%.0f %% at 30), %llu "
                        "switches (all: %.1f s / %.1f s, %llu switches, Auto %llu down / %llu up, dwell %.1f s)%s%s\n",
                        name(mode), (unsigned long long)frame_no, double(ns60) * 1e-9, double(ns30) * 1e-9, 100.0 * double(ns30) * 1e-9 / t,
                        (unsigned long long)switches, double(ns60_all) * 1e-9, double(ns30_all) * 1e-9, (unsigned long long)switches_all,
                        (unsigned long long)downs, (unsigned long long)ups, double(dwell) * 1e-9, lr, lt);
        std::fflush(stdout);
        ns60 = ns30 = switches = 0;
    }

private:
    // the meters against their levels: 0 unknown (neither the game's nor the loop's meter), 1 every known one at most
    // its fit level, 2 between, 3 over (a known one at its over level, or the GPU p90 over gpu_ms)
    int load_state(double game_ms, double gpu_p90_ms) const {
        const bool g = game_ms > 0, o = own_ema > 0;
        if (!g && !o) return 0;
        if (gpu_p90_ms > gpu_ms || (g && game_ms >= load_game_over) || (o && own_ema >= load_own_over)) return 3;
        const bool fits = (!g || game_ms <= load_game_fit) && (!o || own_ema <= load_own_fit) &&
                          !(load_gpu_fit > 0 && gpu_p90_ms > 0 && gpu_p90_ms > load_gpu_fit);
        return fits ? 1 : 2;
    }
    void window(std::uint64_t now, std::uint64_t& total, std::uint64_t& late) const {
        // the last second's flips, from the last rise's frames on (150 ms: the 30 hold's frames still in flight)
        const std::uint64_t from = std::max(now > kSec ? now - kSec : 0, last_up_ns ? last_up_ns + kSec * 15 / 100 : 0);
        const Sample& n = ring[(head + 127) % 128];
        const Sample* o = nullptr;
        for (unsigned i = 1; i < count; ++i) {   // the oldest sample in the window
            const Sample& s = ring[(head + 127 - i) % 128];
            if (s.ns < from) break;
            o = &s;
        }
        if (!o) return;
        if (n.pt > o->pt && n.pt - o->pt >= 10) {   // the pipe's flips (the display's own intervals)
            total = n.pt - o->pt;
            late = n.pl >= o->pl ? n.pl - o->pl : 0;
        } else {   // no pipe flips (no pipe): the loop's race-frame intervals
            total = n.ot - o->ot;
            late = n.ol - o->ol;
        }
    }
    void set_held(bool want, std::uint64_t frame_no, const char* why, std::uint64_t now) {
        if (want == held) return;
        held = want;
        ++switches;
        ++switches_all;
        if (switches_all <= 200 || switches_all % 100 == 0)
            std::printf("[b3live] FRAMERATE %s: %s at frame %llu: %s (switch %llu%s)\n", name(mode),
                        want ? "60 -> 30 (2-VBlank hold, the clock's x)" : "30 -> 60", (unsigned long long)frame_no, why,
                        (unsigned long long)switches_all,
                        want && mode == kAuto && low ? (dwell > dwell_base ? ", dwell doubled" : "") : "");
        (void)now;
    }
};

}   // namespace b3replay

#endif
