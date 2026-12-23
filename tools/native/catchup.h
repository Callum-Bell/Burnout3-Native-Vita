// catchup.h -- CATCHUP: the race keeps REAL-TIME game speed when a step costs more than its share of the frame, by
// running extra game steps before one render (the PS2's own catch-up)
//   B3NATIVE_CATCHUP=<maxN> (0..3; 0 / unset: off, no hook; B3NATIVE_PILEUP_CATCHUP is an alias)
//   B3NATIVE_CATCHUP_SCOPE=race (default) | crash | racecrash
//   B3NATIVE_CATCHUP_IDLE_DRAIN=1 (default 0): the debt can shrink.
//   B3NATIVE_CATCHUP_FIXED=<k> (0..maxN; unset: the controller)
//   B3NATIVE_CATCHUP_SOUND=1 (default; 0 = once a frame)
//   - NextFrame (0x1D3D20, the step's start): the step counter goes on by k, not 1
//   - CGtTimer::Update (0x1D3A60): after the game's own update
//     e.g. a slow-mo change, is taken as its new own value). The cameras' dt (UpdatePostSimulation: N x 0x52267C =
//     0x51BAC8) follows. The tick length 0x4E2740 is never touched (the timers' times are ticks x it);
// The controller is CATCHUP's debt (wall time since the last frame minus the game time it stood for, the pacer's sleeps
// taken off: IDLE_DRAIN always on) with no hysteresis
//   - CB3World::UpdateSound (0x199DC0): run k times with the world timer's one-tick dt
//   - UpdatePostRenderWait (0x376570, this class's hook)
//   - UpdatePreSimulation (0x132090), only without the 30 Hz step (step_rate.h holds it off there): in a race view the
//     half-rate request 0x51BAA5 is cleared (the PS2's 2-ticks-a-frame crash camera latch would run N = 2: REALTIME
//     owns the step's length). B3NATIVE_REALTIME_LATCH=0: left alone.
//   B3NATIVE_REALTIME_SCOPE=race (default: every race view, as CATCHUP's "race") | racecrash | crash.
//   B3NATIVE_REALTIME_FIXED=<k> (1..4): every eligible frame k units (deterministic; RAM-hash pairs).
//   B3NATIVE_REALTIME_SPAN_PREV=1 (REALTIME and CATCHUP)
//   B3NATIVE_REALTIME_HYST=1 (REALTIME's controller only, not with _FIXED or a replay's logged k)
//     B3NATIVE_REALTIME_HYST_HOLD (default 4).
//     unit). Outside the scope k is 1 with the hold run out. NON-EXACT as REALTIME (the steps' k differ). Lines: the
//     install's "REALTIME HYST ..." / "...
//     off OFF hold HOLD: changes C, raw k overridden O (this window)".
#ifndef B3NATIVE_CATCHUP_H
#define B3NATIVE_CATCHUP_H

#include "catchup_shared.h"
#include "fast_load.h"
#include "hook_table.h"
#include "phase_meter.h"

#include "b3host/call.h"
#include "b3host/host.h"
#include "b3live/clock.h"
#include "b3live/longflip.h"   // the long-flip line's game frames (B3VITA_LONGFLIP)

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace b3native {

class Catchup {
public:
    static constexpr b3host::gaddr kFrameSkip = 0x00376570u;    // CGtFramerateManager::UpdatePostRenderWait(fm, min, max)
    static constexpr b3host::gaddr kWorldSound = 0x00199DC0u;   // CB3World::UpdateSound (UpdatePostSimulation 0x131F90)
    static constexpr b3host::gaddr kSteps = 0x0051BAC4u;        // CB3Game +0x2DA84: N of the frame being run
    static constexpr b3host::gaddr kMinVsync = 0x004E17DCu;     // u8 rwDMAMinVsyncCnt
    static constexpr b3host::gaddr kPauseNow = 0x0051BA94u;     // s32 CB3Game +0x2DA54: the active pause (-1 none)
    static constexpr b3host::gaddr kPauseReq = 0x0051BA98u;     // s32 CB3Game +0x2DA58: a pause request (-1 none)
    static constexpr b3host::gaddr kReplayPlaying = 0x00665E53u;   // u8 the world's replay flag (replay_view.h kPlaying)
    static constexpr b3host::gaddr kIsCrashMode = 0x00131E40u, kGame = 0x004EE040u;   // CB3Game::IsCrashMode(&D_004EE040)
    static constexpr b3host::gaddr kPlayerCrashing = 0x0064EC9Au;   // CB3RaceCar+0x18EA of the player's car
    static constexpr std::int64_t kPeriod = 16683350;   // 1 / 59.94 s (native_play's pacer)
    // REALTIME
    static constexpr b3host::gaddr kNextFrame = 0x001D3D20u;     // NextFrame: mguFrames (the step counter) + 1
    static constexpr b3host::gaddr kTimerUpdate = 0x001D3A60u;   // CGtTimer::Update (field_1C: the per-tick dt)
    static constexpr b3host::gaddr kPreSim = 0x00132090u;        // UpdatePreSimulation (the half-rate latch)
    static constexpr b3host::gaddr kStepCounter = 0x004E273Cu;   // s32 mguFrames
    static constexpr b3host::gaddr kGameState = 0x0051BAD0u;     // s32 func_00132600's state (5: in game)
    static constexpr b3host::gaddr kHalfRequest = 0x0051BAA5u;   // u8 CB3Game +0x2DA65
    static constexpr b3host::gaddr kWorldTimer = 0x00522660u;    // the world timer (dt +0x1C = 0x52267C, time +0x20)
    static constexpr b3host::gaddr kWorldTime = 0x00522680u;     // f32 the world time (s)
    static constexpr b3host::gaddr kReplayNext = 0x00155020u;    // CB3ReplaySystem::NextFrame (one input frame a step)

    static int requested() {
        const char* e = std::getenv("B3NATIVE_CATCHUP");
        if (!e || !*e) e = std::getenv("B3NATIVE_PILEUP_CATCHUP");
        if (!e || !*e) return 0;
        return std::clamp(std::atoi(e), 0, 3);
    }
    // B3NATIVE_REALTIME=1 (default 0)
    static bool realtime_requested() {
        const char* e = std::getenv("B3NATIVE_REALTIME");
        return e && *e == '1';
    }

    bool install(HookTable& hooks) {
        rt_ = realtime_requested();
        max_ = rt_ ? kRtMaxUnits - 1 : requested();   // (the units' bound for the sound hook; never extra steps)
        if (max_ <= 0) return false;
        const char* scope_env = rt_ ? std::getenv("B3NATIVE_REALTIME_SCOPE") : std::getenv("B3NATIVE_CATCHUP_SCOPE");
        if (scope_env && std::strcmp(scope_env, "crash") == 0) scope_ = kScopeCrash;
        else if (scope_env && std::strcmp(scope_env, "racecrash") == 0) scope_ = kScopeRaceCrash;
        if (rt_) {
            idle_drain_ = true;   // always (the frames are held k units: the sleeps are how the debt drains)
            if (const char* e = std::getenv("B3NATIVE_REALTIME_MAX_VB"); e && *e) rt_max_vb_ = std::clamp(std::atoi(e), 1, 8);
            if (const char* e = std::getenv("B3NATIVE_REALTIME_FIXED"); e && *e) rt_fixed_ = std::clamp(std::atoi(e), 1, kRtMaxUnits);
            if (const char* e = std::getenv("B3NATIVE_REALTIME_SOUND"); e && *e == '0') sound_ = false;
            const char* hz = std::getenv("B3NATIVE_STEP_HZ");
            const bool step30 = hz && std::strcmp(hz, "30") == 0;
            const char* l = std::getenv("B3NATIVE_REALTIME_LATCH");
            rt_latch_ = !step30 && !(l && *l == '0');   // (the 30 Hz step's own hook holds the latch off)
            // the controller's hysteresis (B3NATIVE_REALTIME_HYST=1, default 0)
            if (const char* e = std::getenv("B3NATIVE_REALTIME_HYST"); e && *e == '1') rt_hyst_ = true;
            if (const char* e = std::getenv("B3NATIVE_REALTIME_HYST_ON"); e && *e) rt_hyst_on_ = std::clamp(std::atof(e), 1.0, 4.0);
            if (const char* e = std::getenv("B3NATIVE_REALTIME_HYST_OFF"); e && *e) rt_hyst_off_ = std::clamp(std::atof(e), 0.0, 1.0);
            if (const char* e = std::getenv("B3NATIVE_REALTIME_HYST_HOLD"); e && *e) rt_hyst_hold_ = std::clamp(std::atoi(e), 1, 60);
        } else {
            if (const char* e = std::getenv("B3NATIVE_CATCHUP_IDLE_DRAIN"); e && *e == '1') idle_drain_ = true;
            if (const char* e = std::getenv("B3NATIVE_CATCHUP_FIXED"); e && *e) fixed_ = std::clamp(std::atoi(e), 0, max_);
            if (const char* e = std::getenv("B3NATIVE_CATCHUP_SOUND"); e && *e == '0') sound_ = false;
        }
        const char* who = rt_ ? "REALTIME" : "CATCHUP";
        // B3NATIVE_REALTIME_SPAN_PREV=1, default 0: REALTIME and CATCHUP alike
        if (const char* e = std::getenv("B3NATIVE_REALTIME_SPAN_PREV"); e && *e == '1') span_prev_ = true;
        std::vector<b3host::gaddr> rows = {kFrameSkip, kWorldSound};
        if (rt_) rows.insert(rows.end(), {kNextFrame, kTimerUpdate});
        if (rt_latch_) rows.push_back(kPreSim);
        for (b3host::gaddr a : rows)
            if (!hooks.has_row(a)) {
                std::fprintf(stderr, "%s: %08X has no native row: off\n", who, unsigned(a));
                return false;
            }
        std::vector<Hook> set = {bind_hook(kFrameSkip, HookLayer::kPort, &on_frame_skip, this)};
        if (sound_) set.push_back(bind_hook(kWorldSound, HookLayer::kPort, &on_world_sound, this));
        if (rt_) {
            set.push_back(bind_hook(kNextFrame, HookLayer::kPort, &on_next_frame, this));
            set.push_back(bind_hook(kTimerUpdate, HookLayer::kPort, &on_timer_update, this));
        }
        if (rt_latch_) set.push_back(bind_hook(kPreSim, HookLayer::kPort, &on_pre_sim, this));
        rt_replay_ = rt_ && hooks.has_row(kReplayNext);   // (optional: without it replays are not k-logged)
        if (rt_replay_) set.push_back(bind_hook(kReplayNext, HookLayer::kPort, &on_replay_next, this));
        for (const Hook& h : set)
            if (!h.fn) {
                std::fprintf(stderr, "%s: no bound hook slot left: off\n", who);
                return false;
            }
        std::string error;
        if (!hooks.install(rt_ ? "port:realtime" : "port:catchup", set, &error)) {
            std::fprintf(stderr, "%s: the hooks were refused: %s (off)\n", who, error.c_str());
            return false;
        }
        installed_ = true;
        if (rt_) {
            std::printf("REALTIME (non-exact; B3NATIVE_REALTIME=1): one game step every rendered frame, standing for the real time "
                        "since the last (k ticks, at most %d VBlanks; scope %s; %s): the step counter + k, every timer's tick dt "
                        "x k, min vsync base x k, the record's span k; world sound %s; half-rate latch %s; CATCHUP's extra steps "
                        "off (no step without a render); replays %s\n", rt_max_vb_, scope_name(),
                        rt_fixed_ > 0 ? "FIXED: every eligible frame" : "the debt controller, idle drain on",
                        sound_ ? "k calls at the one-tick dt" : "once with the k-tick dt",
                        rt_latch_ ? "cleared in race views" : "as the step rate leaves it (the 30 Hz step holds it off)",
                        rt_replay_ ? "replay each step's recorded k" : "NOT k-logged (no row for 0x155020): a replay re-simulates at k 1");
            if (rt_fixed_ > 0) std::printf("REALTIME FIXED %d: every eligible frame stands for %d units (deterministic)\n", rt_fixed_, rt_fixed_);
            if (rt_hyst_)
                std::printf("REALTIME HYST (B3NATIVE_REALTIME_HYST=1, non-exact): k up at a debt of k - 1 + %.2f units, down below "
                            "k - 2 + %.2f, each k held at least %d frames%s\n", rt_hyst_on_, rt_hyst_off_, rt_hyst_hold_,
                            rt_fixed_ > 0 ? " (FIXED: not used)" : "");
            if (span_prev_)
                std::printf("REALTIME SPAN_PREV (B3NATIVE_REALTIME_SPAN_PREV=1): each record stamped with the units of the step "
                            "that made its state (not the next step's)\n");
            std::fflush(stdout);
            return true;
        }
        std::printf("CATCHUP (non-exact): up to %d extra game steps a frame while the game is behind real time (scope %s; %s; "
                    "sound update %s; idle drain %s); the later steps skip the render, the post camera and the capture\n", max_,
                    scope_ == kScopeCrash ? "crash: Crash Mode with the player crashed"
                    : scope_ == kScopeRaceCrash ? "racecrash: any race view with the player crashed" : "race: every race view",
                    fixed_ >= 0 ? (fixed_ == 0 ? "FIXED 0: never" : "FIXED: every eligible frame") : "the lateness controller",
                    sound_ ? "every step" : "once a frame",
                    idle_drain_ ? "on: the pacer's sleeps are taken off the debt, whole units only" : "off");
        if (fixed_ > 0) std::printf("CATCHUP FIXED %d: every eligible frame runs %d extra steps (deterministic)\n", fixed_, fixed_);
        if (span_prev_)
            std::printf("CATCHUP SPAN_PREV (B3NATIVE_REALTIME_SPAN_PREV=1): each record stamped with the steps of the frame that "
                        "made its state (not the next frame's)\n");
        std::fflush(stdout);
        return true;
    }
    bool installed() const { return installed_; }
    // the scope held at the last frame (native_play: the pacer's resync kept at >= 250 ms)
    bool in_scope() const { return installed_ && prev_elig_; }
    // RT_PACE (rt_meter.h R2; native_play, only with B3NATIVE_RT_PACE=1): the debt's cap follows the pacer's race
    // resync
    void set_debt_cap(std::int64_t ns) { debt_cap_ns_ = std::max<std::int64_t>(ns, 0); }
    void forgive(std::int64_t ns) {
        if (ns > 0) debt_ns_ = std::max<std::int64_t>(0, debt_ns_ - ns);
    }
    std::uint64_t steps_norender() const { return steps_norender_; }

    // native_play: each paced VBlank (`due`: its place on the pacer's schedule, `now`: when it started)
    void vblank(std::int64_t due, std::int64_t now) {
        if (!installed_) return;
        vb_due_ = due;
        vb_at_ = std::max(due, now);   // it goes on at its due time (a sleep) or now (late)
        if (due > now) idle_ns_ += due - now;   // IDLE_DRAIN: the pacer's sleep before this VBlank
        if (render_from_) {   // the render's time: from the hook to the frame's first VBlank
            const double ms = double(vb_at_ - render_from_) * 1e-6;
            if (ms >= 0 && ms < 200) render_ms_ = render_ms_ <= 0 ? ms : render_ms_ + 0.125 * (ms - render_ms_);
            render_from_ = 0;
        }
    }

    // native_play's VBlank loop: the line every 300 game VBlanks
    void vblank_line(std::uint64_t v) {
        if (!installed_ || v % 300 != 0) return;
        const std::int64_t now = std::int64_t(b3live::clock_ns());
        double ratio = 0;
        if (line_ns_ && now > line_ns_) ratio = double(v - line_v_) * double(kPeriod) / double(now - line_ns_);
        line_ns_ = now;
        line_v_ = v;
        const CatchupShared& c = catchup_shared();
        if (rt_) {
            rt_line(v, ratio);
            return;
        }
        std::printf("native_play: VBlank %llu: CATCHUP max %d (scope %s%s): frames %llu (eligible %llu, catch-up %llu), steps %llu "
                    "(without render %llu), max units %d, polls skipped %llu (records %llu), engaged %d (entries %llu), lateness now "
                    "%.1f ms (max %.1f), render %.1f ms, min vsync timing %s (votes now %llu, late %llu, "
                    "neither %llu), game/wall %.3f (this window)\n",
                    static_cast<unsigned long long>(v), max_, scope_name(),
                    fixed_ >= 0 ? (fixed_ ? ", FIXED" : ", FIXED 0") : "", ull(frames_), ull(elig_frames_), ull(cu_frames_),
                    ull(steps_), ull(steps_norender_), max_units_, ull(c.polls_skipped), ull(c.records), engaged_ ? 1 : 0,
                    ull(entries_), late_ms_, late_max_ms_, render_ms_, vote_late_ > vote_now_ ? "late" : "now", ull(vote_now_),
                    ull(vote_late_), ull(vote_none_), ratio);
        if (idle_drain_) {
            std::printf("native_play: VBlank %llu: CATCHUP IDLE_DRAIN: %.1f ms of pacer sleep taken off the debt in %llu frames "
                        "(this window; %.1f ms in all), debt now %.1f ms\n", static_cast<unsigned long long>(v),
                        double(drained_win_ns_) * 1e-6, ull(drained_win_frames_), double(drained_ns_) * 1e-6,
                        double(debt_ns_) * 1e-6);
            drained_win_ns_ = 0;
            drained_win_frames_ = 0;
        }
        std::fflush(stdout);
    }

    // the units the current / last frame's step stood for (1 when off; native_play's Impact Time marker)
    int rt_units() const { return rt_ ? std::max(1, rt_apply_) : 1; }
    bool realtime() const { return installed_ && rt_; }

    ~Catchup() {
        if (!installed_) return;
        if (rt_) {
            std::printf("REALTIME: %llu frames (in scope %llu), steps %llu (without render %llu); dt VBlanks 1:%llu 2:%llu 3:%llu "
                        "4:%llu 5+:%llu; clamped %llu (debt dropped %.0f ms); game/wall %.3f, world/wall %.3f (in-scope frames); "
                        "timers scaled %llu (table full %llu), k not applied %llu, half-rate requests cleared %llu\n",
                        ull(frames_), ull(elig_frames_), ull(steps_), ull(steps_norender_), ull(rt_hist_all_[0]),
                        ull(rt_hist_all_[1]), ull(rt_hist_all_[2]), ull(rt_hist_all_[3]), ull(rt_hist_all_[4]), ull(rt_clamped_),
                        double(rt_dropped_ns_) * 1e-6, rt_wall_all_ns_ > 0 ? double(rt_game_all_ns_) / double(rt_wall_all_ns_) : 0.0,
                        rt_wall_all_ns_ > 0 ? rt_world_all_s_ / (double(rt_wall_all_ns_) * 1e-9) : 0.0, ull(rt_timer_writes_),
                        ull(rt_table_full_), ull(rt_unapplied_), ull(rt_latch_cleared_));
            std::fflush(stdout);
            return;
        }
        std::printf("CATCHUP: %llu frames (eligible %llu, catch-up %llu), steps %llu (without render %llu), max units %d, "
                    "polls skipped %llu, entries %llu, spikes cut %llu\n", ull(frames_), ull(elig_frames_), ull(cu_frames_), ull(steps_),
                    ull(steps_norender_), max_units_, ull(catchup_shared().polls_skipped), ull(entries_), ull(spikes_));
        std::fflush(stdout);
    }

private:
    static unsigned long long ull(std::uint64_t x) { return static_cast<unsigned long long>(x); }
    enum Scope { kScopeRace, kScopeCrash, kScopeRaceCrash };
    const char* scope_name() const { return scope_ == kScopeCrash ? "crash" : scope_ == kScopeRaceCrash ? "racecrash" : "race"; }

    bool eligible() {
        if (!PhaseMeter::race_now()) return false;   // state 5 with a world and its race cars (not the front end)
        if (loading_page_up(b3host::load<std::uint32_t>(kMenuCurrentPage))) return false;
        if (b3host::load<std::int32_t>(kPauseNow) != -1 || b3host::load<std::int32_t>(kPauseReq) != -1) return false;
        if (b3host::load<std::uint8_t>(kReplayPlaying) != 0) return false;
        if (scope_ == kScopeRaceCrash) return b3host::load<std::uint8_t>(kPlayerCrashing) != 0;   // (Crash Mode's crash too)
        if (scope_ == kScopeCrash) {
            const b3host::gaddr stage = b3host::load<std::uint32_t>(kGame + 0x2DA48u);
            const b3host::gaddr obj = stage ? b3host::load<std::uint32_t>(stage + 0x1B4u) : 0u;
            if (!obj) { mode_obj_ = 0; crash_mode_ = false; return false; }
            const b3host::gaddr vt = b3host::load<std::uint32_t>(obj);
            if (obj != mode_obj_ || vt != mode_vt_) {   // a new game mode: ask the game once (as pileup_opts.h)
                mode_obj_ = obj;
                mode_vt_ = vt;
                crash_mode_ = (b3host::call_guest<int>(kIsCrashMode, kGame) & 0xFF) != 0;
            }
            if (!crash_mode_ || b3host::load<std::uint8_t>(kPlayerCrashing) == 0) return false;
        }
        return true;
    }

    // UpdatePostRenderWait(fm, min, max): after the frame's steps and UpdatePostSimulation, before the render
    static void on_frame_skip(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        Catchup& c = *static_cast<Catchup*>(user);
        const int amin = std::max(1, int(a.gpr[1].w[0]));
        const int ran = int(b3host::load<std::uint32_t>(kSteps));   // the steps of the frame just simulated
        const std::uint64_t lfl_t = b3live::longflip_on() ? b3live::clock_ns() : 0;   // the frame's end (B3VITA_LONGFLIP)
        next(a, r);
        const int guest_n = int(r.v0.w[0]);
        CatchupShared& sh = catchup_shared();
        sh.hooked = true;
        const std::int64_t now = std::int64_t(b3live::clock_ns());
        ++c.frames_;
        // the units the frame just simulated stood for (its NextFrame applied them), not its step count
        if (c.rt_ && c.rt_pending_ != 0) { ++c.rt_unapplied_; c.rt_pending_ = 0; }   // (no step ran since the last hook)
        const int ran_units = c.rt_ ? (c.rt_stepped_ ? std::max(1, c.rt_apply_) : 1) : std::max(1, ran / amin);
        c.rt_stepped_ = false;
        if (lfl_t) {   // B3VITA_LONGFLIP: the frame's k and busy span (its step's start to here) for the long-flip line
            b3live::LongflipStep ls;
            ls.end_ns = lfl_t;
            ls.busy_ns = c.lfl_step_ns_ && lfl_t > c.lfl_step_ns_ ? lfl_t - c.lfl_step_ns_ : 0;
            ls.vblank = platform::vblank_count();
            ls.k = ran_units;
            b3live::longflip_steps().push(ls);
            c.lfl_step_ns_ = 0;
        }
        const bool was_elig = c.prev_elig_;
        c.steps_ += std::uint64_t(std::max(ran, 0));
        // (one step a frame, ran == amin: counted only if the guest ever ran more, which would be a bug)
        if (c.rt_ ? ran > amin : (sh.skip && ran_units > 1)) c.steps_norender_ += std::uint64_t(ran - amin);
        // the min vsync's base: the game's own value (anything but the value this hook last wrote is the game's)
        const std::uint8_t mv = b3host::load<std::uint8_t>(kMinVsync);
        if (!c.wrote_ || mv != c.written_) { c.base_ = mv; c.wrote_ = false; }
        const bool elig = c.eligible() && c.base_ > 0 && guest_n == amin;
        if (elig) ++c.elig_frames_;
        // the projected lateness at this frame's end, against the pacer's schedule
        double late = 0;
        const std::int64_t unit_ns = std::int64_t(c.base_ > 0 ? c.base_ : 1) * kPeriod;
        // DEBT (the pacer's due times move on when it runs late, so the lateness against them read ~0 while the game
        // ran at 0.8: 118 catch-up frames of 1545 eligible).
        static const bool debt_mode = [] { const char* e = std::getenv("B3NATIVE_CATCHUP_DEBT"); return !(e && *e == '0'); }();
        if (debt_mode || c.rt_) {   // (always the debt)
            if (elig && c.prev_elig_ && c.debt_prev_ns_ > 0) {
                // SPIKE (B3NATIVE_CATCHUP_SPIKE_MS=<ms>, default 0: off; Crash Mode felt "floating and jumpy")
                static const std::int64_t spike_ns = [] { const char* e = std::getenv("B3NATIVE_CATCHUP_SPIKE_MS"); return e && *e ? std::int64_t(std::clamp(std::atoi(e), 0, 1000)) * 1000000 : std::int64_t(0); }();
                std::int64_t add = (now - c.debt_prev_ns_) - std::int64_t(ran_units) * unit_ns;
                if (!c.rt_ && spike_ns > 0 && add > spike_ns) { add = spike_ns; ++c.spikes_; }
                c.debt_ns_ += add;
                if (c.idle_drain_ && c.idle_ns_ > 0) {   // IDLE_DRAIN: the frame's pacer sleeps prove the game was on time
                    const std::int64_t d = std::min(c.idle_ns_, std::max<std::int64_t>(c.debt_ns_, 0));
                    c.debt_ns_ -= c.idle_ns_;
                    if (d > 0) { c.drained_ns_ += d; c.drained_win_ns_ += d; ++c.drained_win_frames_; }
                }
                // no more debt than one frame can repay (k max units); the rest is dropped (a hitch stays a hitch)
                const std::int64_t cap = c.rt_ ? std::min<std::int64_t>(c.debt_cap_ns_, std::int64_t(c.rt_max_units()) * unit_ns)
                                               : c.debt_cap_ns_;
                if (c.rt_ && c.debt_ns_ > cap) c.rt_dropped_ns_ += c.debt_ns_ - cap;
                c.debt_ns_ = std::clamp<std::int64_t>(c.debt_ns_, 0, cap);
            } else if (!elig) {
                c.debt_ns_ = 0;
            }
            c.idle_ns_ = 0;   // (consumed, or outside the scope: reset)
            c.debt_prev_ns_ = now;
            late = double(c.debt_ns_);
        } else if (c.vb_due_ > 0) {
            const std::int64_t behind = c.vb_at_ - c.vb_due_;
            late = double(behind + (now - c.vb_at_) - std::int64_t(ran_units) * unit_ns) + c.render_ms_ * 1e6;
        }
        c.late_ms_ = late * 1e-6;
        if (elig) c.late_max_ms_ = std::max(c.late_max_ms_, c.late_ms_);
        int extra = 0;
        int rt_next = 1;   // the units the next frame's one step stands for
        const int rt_play = c.rt_ ? c.rt_replay_k() : 0;   // a replay playing: the k its step was recorded with
        if (rt_play > 0 && c.rt_replay_running()) {
            rt_next = rt_play;
            ++c.rt_replay_frames_;
            c.engaged_ = rt_next > 1;
        } else if (c.rt_) {
            if (elig) {
                const int maxu = c.rt_max_units();
                const int want = c.rt_fixed_ > 0 ? c.rt_fixed_ : 1 + int(late / double(unit_ns));   // whole units owed
                if (want > maxu) ++c.rt_clamped_;
                rt_next = std::clamp(want, 1, maxu);
                if (c.rt_hyst_ && c.rt_fixed_ <= 0) rt_next = c.rt_hyst_k(late / double(unit_ns), rt_next, maxu);
            } else {
                c.rt_hyst_cur_ = 1;   // out of the scope k is 1, the hold run out
                c.rt_hyst_age_ = 1 << 20;
            }
            c.engaged_ = rt_next > 1;
        } else if (!elig) {
            c.engaged_ = false;
            c.enter_n_ = c.calm_n_ = 0;
        } else if (c.fixed_ >= 0) {
            extra = c.fixed_;
        } else if (c.vb_due_ > 0 || debt_mode) {
            const double unit = double(unit_ns);
            if (!c.engaged_) {
                if (late > unit) {
                    if (++c.enter_n_ >= 2) { c.engaged_ = true; c.calm_n_ = 0; ++c.entries_; }
                } else {
                    c.enter_n_ = 0;
                }
            }
            if (c.engaged_) {
                // IDLE_DRAIN: whole units owed only (66.6 ms = 1.996 units rounded to 2 extra steps for good)
                extra = std::clamp(int(late / unit + (c.idle_drain_ ? 0.0 : 0.5)), 0, c.max_);
                if (late < unit * 0.25) {
                    if (++c.calm_n_ >= 15) { c.engaged_ = false; c.enter_n_ = 0; extra = 0; }
                } else {
                    c.calm_n_ = 0;
                }
            }
        }
        c.prev_elig_ = elig;
        // Either the value written at the last hook applied to it ("now": the wait after a frame's render follows that
        // frame's hook) or the one written a hook before (RW's async flip: "late").
        const std::uint64_t vc = platform::vblank_count();
        if (c.vc_prev_ && c.mv1_ != c.mv2_) {
            const std::uint64_t dv = vc - c.vc_prev_;
            if (dv == c.mv1_) ++c.vote_now_;
            else if (dv == c.mv2_) ++c.vote_late_;
            else ++c.vote_none_;
        }
        c.vc_prev_ = vc;
        const bool late_mv = c.vote_late_ > c.vote_now_;
        // the VBlanks of the wait this write governs: "now" this frame's (the units it ran), "late" the next frame's
        // DRAIN (crash_2vblank_analysis.md; B3NATIVE_CATCHUP_DRAIN=1, default 0)
        static const bool drain = [] { const char* e = std::getenv("B3NATIVE_CATCHUP_DRAIN"); return e && *e == '1'; }();
        // the same rule with the step's units (k) in place of the steps: "now" this frame's k, "late" the next's
        const int want_units = c.rt_ ? (late_mv ? rt_next : ran_units)
                                     : drain && c.engaged_ ? 1 : late_mv ? 1 + extra : (sh.skip ? ran_units : 1);
        const int want_mv = c.base_ * want_units;
        if (c.base_ > 0 && want_mv != c.base_ && want_mv <= 255) {
            b3host::store<std::uint8_t>(kMinVsync, std::uint8_t(want_mv));
            c.written_ = std::uint8_t(want_mv);
            c.wrote_ = true;
        } else if (c.wrote_) {
            b3host::store<std::uint8_t>(kMinVsync, c.base_);   // back to the game's own value
            c.wrote_ = false;
        }
        c.mv2_ = c.mv1_;
        c.mv1_ = b3host::load<std::uint8_t>(kMinVsync);
        // the frame just ended (its dt in VBlanks, game and world time against wall time, in-scope frames only)
        if (c.rt_) {
            const float wt = b3host::load<float>(kWorldTime);
            if (elig) {
                const int vb = std::clamp(ran_units * std::max<int>(c.base_, 1), 1, 5);
                ++c.rt_hist_[vb - 1];
                ++c.rt_hist_all_[vb - 1];
                if (was_elig && c.rt_prev_hook_ns_ > 0 && now > c.rt_prev_hook_ns_) {
                    const std::int64_t wall = now - c.rt_prev_hook_ns_;
                    const std::int64_t game = std::int64_t(ran_units) * std::max<int>(c.base_, 1) * kPeriod;
                    const double dw = double(wt) - double(c.rt_prev_world_);
                    c.rt_wall_ns_ += wall;
                    c.rt_wall_all_ns_ += wall;
                    c.rt_game_ns_ += game;
                    c.rt_game_all_ns_ += game;
                    if (dw > 0 && dw < 1.0) { c.rt_world_s_ += dw; c.rt_world_all_s_ += dw; }
                }
            }
            c.rt_prev_hook_ns_ = now;
            c.rt_prev_world_ = wt;
        }
        // the next frame
        if (c.rt_) {   // the guest's N (one step) unchanged; the next step stands for rt_next units
            c.rt_pending_ = rt_next;
            // the frame-rate manager told the ticks the next frame stands for (+0x28, as CATCHUP's extra steps)
            const b3host::gaddr fm = a.gpr[0].w[0];
            if (fm && guest_n == amin && b3host::load<std::uint8_t>(fm + 0x34u) == 0)
                b3host::store<std::int32_t>(fm + 0x28u, amin * rt_next);
            sh.skip = rt_next > 1;   // (one poll a frame: nothing is skipped; the record carries the span)
            sh.span = rt_next;
            if (rt_next > 1) c.max_units_ = std::max(c.max_units_, rt_next);
        } else if (extra > 0) {
            const int units = 1 + extra;
            r.v0.w[0] = std::uint32_t(amin * units);
            r.v0.w[1] = 0;
            // the frame-rate manager's own count of the steps it handed out (+0x28, added to its total +0x2C at the
            // next call)
            const b3host::gaddr fm = a.gpr[0].w[0];
            if (fm && b3host::load<std::uint8_t>(fm + 0x34u) == 0) b3host::store<std::int32_t>(fm + 0x28u, amin * units);
            sh.skip = true;
            sh.span = units;
            ++c.cu_frames_;
            c.max_units_ = std::max(c.max_units_, units);
        } else {
            sh.skip = false;
            sh.span = 1;
        }
        // the next poll's record holds the state this frame's steps made: its span is this frame's units
        sh.stamp_span = c.span_prev_ ? std::clamp(ran_units, 1, kRtMaxUnits) : 0;
        c.render_from_ = now;
    }

    // CB3World::UpdateSound: once per step unit of a catch-up frame (its timers count calls)
    static void on_world_sound(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        // (this frame's skip / span: set by the hook at the end of the frame before; UpdateSound runs before this
        // frame's)
        Catchup& c = *static_cast<Catchup*>(user);
        if (c.rt_) {   // k calls with the world timer's one-tick dt (the step's k-tick dt put back after)
            const int k = c.rt_stepped_ ? std::clamp(c.rt_apply_, 1, kRtMaxUnits) : 1;
            if (k <= 1) { next(a, r); return; }
            TimerSlot* w = c.timer_slot(kWorldTimer, false);
            const bool swap = w && w->wrote && b3host::load<std::uint32_t>(kWorldTimer + 0x1Cu) == w->written;
            if (swap) b3host::store<std::uint32_t>(kWorldTimer + 0x1Cu, w->base);
            for (int i = 0; i < k; ++i) next(a, r);
            if (swap) b3host::store<std::uint32_t>(kWorldTimer + 0x1Cu, w->written);
            ++c.rt_sound_frames_;
            return;
        }
        const CatchupShared& sh = catchup_shared();
        const int k = sh.skip ? std::clamp(sh.span, 1, c.max_ + 1) : 1;
        for (int i = 0; i < k; ++i) next(a, r);
    }

    // ---- REALTIME ----
    static constexpr int kRtMaxUnits = 4;   // the stamp's span bits (sched_stamp.h) hold 1..4
    int rt_max_units() const { return std::clamp(rt_max_vb_ / std::max<int>(base_, 1), 1, kRtMaxUnits); }
    // NextFrame (the step's start): the step counter on by k (every timer counts k ticks at its update)
    static void on_next_frame(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        Catchup& c = *static_cast<Catchup*>(user);
        if (b3live::longflip_on()) c.lfl_step_ns_ = b3live::clock_ns();   // the step's start (B3VITA_LONGFLIP)
        next(a, r);
        const int k = c.rt_pending_;
        c.rt_pending_ = 0;
        c.rt_apply_ = 1;
        if (k > 1 && b3host::load<std::int32_t>(kGameState) == 5) {
            b3host::store<std::int32_t>(kStepCounter, b3host::load<std::int32_t>(kStepCounter) + (k - 1));
            c.rt_apply_ = k;
        }
        c.rt_stepped_ = true;
    }
    // CGtTimer::Update: the timer's per-tick dt (field_1C) k x its own value for a k-unit step, its own value otherwise
    static void on_timer_update(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        Catchup& c = *static_cast<Catchup*>(user);
        const b3host::gaddr t = a.gpr[0].w[0];
        const std::uint32_t pre = t ? b3host::load<std::uint32_t>(t + 0x1Cu) : 0u;
        const std::uint32_t pre18 = t ? b3host::load<std::uint32_t>(t + 0x18u) : 0u;
        next(a, r);
        if (!t) return;
        const int k = c.rt_apply_;
        TimerSlot* s = c.timer_slot(t, k > 1);
        if (!s) return;
        const std::uint32_t cur = b3host::load<std::uint32_t>(t + 0x1Cu);
        // the game's own value: it wrote one in this update (a slow-mo change: field_18 or field_1C moved, even to a
        // value bit-equal to ours, e.g. tick/4 x 4 = tick), or the value there was never ours
        const bool game_wrote = cur != pre || b3host::load<std::uint32_t>(t + 0x18u) != pre18;
        if (game_wrote || !(s->wrote && cur == s->written)) s->base = cur;
        if (k <= 1) {
            if (s->wrote) b3host::store<std::uint32_t>(t + 0x1Cu, s->base);
            s->wrote = false;
            return;
        }
        float b;
        std::memcpy(&b, &s->base, sizeof b);
        const float w = b * float(k);
        std::uint32_t wb;
        std::memcpy(&wb, &w, sizeof wb);
        if (wb != cur) {
            b3host::store<std::uint32_t>(t + 0x1Cu, wb);
            ++c.rt_timer_writes_;
        }
        s->written = wb;
        s->wrote = true;
    }
    // CB3ReplaySystem::NextFrame (one input frame a step; field_84 0: recording at field_80, else playing at field_7C)
    static void on_replay_next(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        Catchup& c = *static_cast<Catchup*>(user);
        const b3host::gaddr sys = a.gpr[0].w[0];
        const bool rec = sys && b3host::load<std::uint8_t>(sys + 0x84u) == 0;
        const std::int32_t idx = sys ? b3host::load<std::int32_t>(sys + 0x80u) : -1;
        next(a, r);
        if (!sys) return;
        c.rt_replay_sys_ = sys;
        if (!rec || idx < 0 || idx >= (1 << 20)) return;
        std::vector<std::uint8_t>* v = nullptr;
        for (auto& e : c.rt_replay_log_)
            if (e.first == sys) v = &e.second;
        if (!v) {
            if (c.rt_replay_log_.size() >= 16) return;
            c.rt_replay_log_.emplace_back(sys, std::vector<std::uint8_t>());
            v = &c.rt_replay_log_.back().second;
        }
        if (idx == 0) v->clear();   // a new recording
        if (std::size_t(idx) >= v->size()) v->resize(std::size_t(idx) + 1, 1);
        (*v)[std::size_t(idx)] = std::uint8_t(c.rt_stepped_ ? std::clamp(c.rt_apply_, 1, kRtMaxUnits) : 1);
    }
    // a replay playing on, not paused and no loading page (else k 1: the pause menu over a replay holds field_7C)
    bool rt_replay_running() const {
        if (loading_page_up(b3host::load<std::uint32_t>(kMenuCurrentPage))) return false;
        return b3host::load<std::int32_t>(kPauseNow) == -1 && b3host::load<std::int32_t>(kPauseReq) == -1;
    }
    // the k for the next step of a replay playing (0: none playing / nothing logged)
    int rt_replay_k() const {
        if (!rt_replay_ || !rt_replay_sys_ || b3host::load<std::uint8_t>(kReplayPlaying) == 0) return 0;
        if (b3host::load<std::uint8_t>(rt_replay_sys_ + 0x84u) == 0) return 0;
        const std::int32_t idx = b3host::load<std::int32_t>(rt_replay_sys_ + 0x7Cu);
        for (const auto& e : rt_replay_log_)
            if (e.first == rt_replay_sys_)
                return idx >= 0 && std::size_t(idx) < e.second.size() ? int(e.second[std::size_t(idx)]) : 1;
        return 0;
    }
    // UpdatePreSimulation (without the 30 Hz step): the half-rate request cleared in a race view (REALTIME owns the dt)
    static void on_pre_sim(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        Catchup& c = *static_cast<Catchup*>(user);
        if (PhaseMeter::race_now() && b3host::load<std::uint8_t>(kHalfRequest) != 0) {
            b3host::store<std::uint8_t>(kHalfRequest, 0);
            ++c.rt_latch_cleared_;
        }
        next(a, r);
    }
    struct TimerSlot {
        b3host::gaddr addr = 0;
        std::uint32_t base = 0, written = 0;   // f32 bits: the game's per-tick dt, the value written last
        bool wrote = false;
    };
    TimerSlot* timer_slot(b3host::gaddr t, bool make) {
        for (TimerSlot& s : rt_timers_)
            if (s.addr == t) return &s;
        if (!make) return nullptr;
        for (TimerSlot& s : rt_timers_)
            if (s.addr == 0) { s.addr = t; return &s; }
        ++rt_table_full_;
        return nullptr;
    }
    // k with hysteresis, from the debt in units (u) and the raw k (1 + floor(u), clamped); the k in force: rt_hyst_cur_
    int rt_hyst_k(double u, int raw, int maxu) {
        const int cur = std::clamp(rt_hyst_cur_, 1, maxu);
        int k = cur;
        if (cur < maxu && u >= double(cur - 1) + rt_hyst_on_) k = std::clamp(2 + int(std::floor(u - rt_hyst_on_)), cur + 1, maxu);
        else if (cur > 1 && u < double(cur - 2) + rt_hyst_off_) k = std::clamp(2 + int(std::floor(u - rt_hyst_off_)), 1, cur - 1);
        if (k != cur && rt_hyst_age_ < rt_hyst_hold_) k = cur;   // held at least HOLD frames
        if (k != cur) { rt_hyst_age_ = 0; ++rt_hyst_changes_; }
        if (rt_hyst_age_ < (1 << 20)) ++rt_hyst_age_;
        if (k != raw) ++rt_hyst_overrides_;
        rt_hyst_cur_ = k;
        return k;
    }
    void rt_line(std::uint64_t v, double vb_ratio) {
        const auto& h = rt_hist_;
        std::uint64_t n = 0;
        for (std::uint64_t x : h) n += x;
        std::printf("native_play: VBlank %llu: REALTIME (scope %s%s, base %u VBlank%s a tick, max %d units): frames %llu (in scope "
                    "%llu), dt VBlanks 1:%llu 2:%llu 3:%llu 4:%llu 5+:%llu (this window; %llu frames), clamped %llu (debt dropped "
                    "%.0f ms in all), game/wall %.3f, world/wall %.3f (in-scope frames, this window), VBlanks/wall %.3f, debt now "
                    "%.1f ms, steps without render %llu, timers scaled %llu, world sound repeated in %llu frames, min vsync timing "
                    "%s (votes now %llu, late %llu), k not applied %llu, half-rate cleared %llu, replay frames at their logged k %llu\n",
                    static_cast<unsigned long long>(v), scope_name(), rt_fixed_ > 0 ? ", FIXED" : "", unsigned(base_),
                    base_ == 1 ? "" : "s", rt_max_units(), ull(frames_), ull(elig_frames_), ull(h[0]), ull(h[1]), ull(h[2]),
                    ull(h[3]), ull(h[4]), ull(n), ull(rt_clamped_), double(rt_dropped_ns_) * 1e-6,
                    rt_wall_ns_ > 0 ? double(rt_game_ns_) / double(rt_wall_ns_) : 0.0,
                    rt_wall_ns_ > 0 ? rt_world_s_ / (double(rt_wall_ns_) * 1e-9) : 0.0, vb_ratio, double(debt_ns_) * 1e-6,
                    ull(steps_norender_), ull(rt_timer_writes_), ull(rt_sound_frames_), vote_late_ > vote_now_ ? "late" : "now",
                    ull(vote_now_), ull(vote_late_), ull(rt_unapplied_), ull(rt_latch_cleared_), ull(rt_replay_frames_));
        if (rt_hyst_)
            std::printf("native_play: VBlank %llu: REALTIME | HYST on %.2f off %.2f hold %d: changes %llu, raw k overridden %llu (this "
                        "window)\n", static_cast<unsigned long long>(v), rt_hyst_on_, rt_hyst_off_, rt_hyst_hold_,
                        ull(rt_hyst_changes_), ull(rt_hyst_overrides_));
        rt_hyst_changes_ = rt_hyst_overrides_ = 0;
        std::fflush(stdout);
        for (std::uint64_t& x : rt_hist_) x = 0;
        rt_wall_ns_ = rt_game_ns_ = 0;
        rt_world_s_ = 0;
    }
    bool rt_ = false, rt_latch_ = false, rt_stepped_ = false, rt_replay_ = false;
    b3host::gaddr rt_replay_sys_ = 0;
    std::vector<std::pair<b3host::gaddr, std::vector<std::uint8_t>>> rt_replay_log_;   // per replay system: k by frame
    std::uint64_t rt_replay_frames_ = 0;
    int rt_max_vb_ = 4, rt_fixed_ = 0, rt_pending_ = 0, rt_apply_ = 1;
    // F4 SPAN_PREV (REALTIME and CATCHUP), F6 HYST (REALTIME)
    bool span_prev_ = false, rt_hyst_ = false;
    double rt_hyst_on_ = 1.25, rt_hyst_off_ = 0.5;
    int rt_hyst_hold_ = 4, rt_hyst_cur_ = 1, rt_hyst_age_ = 1 << 20;
    std::uint64_t rt_hyst_changes_ = 0, rt_hyst_overrides_ = 0;
    TimerSlot rt_timers_[16];
    std::uint64_t rt_hist_[5] = {}, rt_hist_all_[5] = {};   // frames by their step's VBlanks of game time 1..4, 5+
    std::uint64_t rt_clamped_ = 0, rt_timer_writes_ = 0, rt_table_full_ = 0, rt_unapplied_ = 0, rt_latch_cleared_ = 0,
                  rt_sound_frames_ = 0;
    std::int64_t rt_dropped_ns_ = 0, rt_prev_hook_ns_ = 0;
    std::int64_t rt_game_ns_ = 0, rt_wall_ns_ = 0, rt_game_all_ns_ = 0, rt_wall_all_ns_ = 0;
    double rt_world_s_ = 0, rt_world_all_s_ = 0;
    float rt_prev_world_ = 0;
    std::uint64_t lfl_step_ns_ = 0;   // B3VITA_LONGFLIP: the step's start (NextFrame), 0: none since the last frame

    int max_ = 0, fixed_ = -1;
    Scope scope_ = kScopeRace;
    bool sound_ = true, installed_ = false;
    // IDLE_DRAIN: the pacer's sleeps since the last hook, and what was taken off the debt (all / this 300-VBlank
    // window)
    bool idle_drain_ = false;
    std::int64_t idle_ns_ = 0, drained_ns_ = 0, drained_win_ns_ = 0;
    std::uint64_t drained_win_frames_ = 0;
    // the min vsync
    std::uint8_t base_ = 0, written_ = 0;
    bool wrote_ = false;
    std::uint64_t vc_prev_ = 0, vote_now_ = 0, vote_late_ = 0, vote_none_ = 0;   // the min vsync's timing
    unsigned mv1_ = 0, mv2_ = 0;   // the min vsync after the last hook, and after the one before
    // the controller
    std::int64_t vb_due_ = 0, vb_at_ = 0, render_from_ = 0;
    double render_ms_ = 0, late_ms_ = 0, late_max_ms_ = 0;
    std::int64_t debt_ns_ = 0, debt_prev_ns_ = 0;   // DEBT: the game's own time debt (B3NATIVE_CATCHUP_DEBT)
    std::uint64_t spikes_ = 0;                        // SPIKE: frames whose debt was cut
    std::int64_t debt_cap_ns_ = 600000000;           // its cap (RT_PACE: the race resync)
    bool engaged_ = false, prev_elig_ = false;
    int enter_n_ = 0, calm_n_ = 0, max_units_ = 1;
    // Crash scope: the game mode object (cached as pileup_opts.h)
    b3host::gaddr mode_obj_ = 0, mode_vt_ = 0;
    bool crash_mode_ = false;
    // counters
    std::uint64_t frames_ = 0, elig_frames_ = 0, cu_frames_ = 0, steps_ = 0, steps_norender_ = 0, entries_ = 0;
    std::int64_t line_ns_ = 0;
    std::uint64_t line_v_ = 0;
};

}  // namespace b3native

#endif
