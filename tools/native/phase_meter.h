// phase_meter.h -- native mode: B3NATIVE_PHASES=1 times the game thread's race frame in phases (host wall clock) and
// prints a game-speed line; B3NATIVE_PHASES_SEC=<s> the period (default 5 wall seconds). Off: no hook.
// 0x132090, then N steps
// (N = gGame + 0x2DA84 = 0x51BAC4), each starting with 0x1D3D20 (++ the step counter; Recomp's "step begin", from
// 0x132DC0), then UpdatePostSimulation 0x131F90 (sound, cameras; Recomp's "loop end", from 0x132F30), the RW DMA kick
// 0x1F43B0 (Recomp's "frame wait", from 0x132F38: in our port the VBlank / audio host work charged there, not a
// wait), the frame-rate manager, the graphics update and the draw (viewport to present). The phases of a race frame:
// Frames in other states (menus, loading) are counted, not split.
//   pre    frame entry to the first step (UpdatePreSimulation, the frame-rate manager's read)
//   step   the N steps (pads, world 0x19A550, stage rules, sleep 0x131B90, menus) -- also per step
//   post   0x131F90 (and the gap to the kick)
//   kick   0x1F43B0 called right after 0x131F90
//   draw   the rest of the frame (frame-rate manager, graphics update, render submission, present)
//   out    frame exit to the next frame's entry (the VBlank waits, the pacer, the renderer hand-over, the boot loop)
#ifndef B3NATIVE_PHASE_METER_H
#define B3NATIVE_PHASE_METER_H

#include "hook_table.h"
#include "platform.h"

#include "b3host/call.h"
#include "b3host/host.h"
#include "b3live/clock.h"      // the long-flip ring's clock
#include "b3live/game_waits.h" // FIXAB: thread_cpu_ns (B3NATIVE_PHASES_STEPMS)
#include "b3live/longflip.h"   // each race frame's phases for the LONG-FLIP line (B3VITA_LONGFLIP on)

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#else
#include <chrono>
#endif

namespace b3native {

class PhaseMeter {
public:
    static constexpr b3host::gaddr kFrame = 0x00132600u, kStepBegin = 0x001D3D20u, kLoopEnd = 0x00131F90u,
                                   kKick = 0x001F43B0u;
    static constexpr b3host::gaddr kState = 0x0051BAD0u, kSteps = 0x0051BAC4u, kWorldTime = 0x00522680u,
                                   kStepDt = 0x004E2740u, kWorldUp = 0x00522660u + 0x12AD10u,
                                   kCarCount = 0x00522660u + 0x12AD1Cu, kCarList = 0x00522660u + 0x12AD28u,
                                   kCar0 = 0x00522660u + 0x12AD50u;

    // in game with a world and its race cars (the front end is a state-5 stage too); race1: also native_play's
    // per-VBlank test for the lagged IOP (platform::set_audio_race)
    static bool race_now() {
        const std::uint32_t ncars = b3host::load<std::uint32_t>(kCarCount);
        const bool world = (b3host::load<std::uint32_t>(kWorldUp) | b3host::load<std::uint32_t>(kWorldUp + 4)) != 0;
        return b3host::load<std::int32_t>(kState) == 5 && world && ncars >= 1 && ncars <= 6 &&
               b3host::load<std::uint32_t>(kCarList) == kCar0;
    }
    static bool requested() {
        const char* e = std::getenv("B3NATIVE_PHASES");
        return e && *e && std::strcmp(e, "0") != 0;
    }
    static std::uint64_t wall_us() {
#ifdef __vita__
        return static_cast<std::uint64_t>(sceKernelGetProcessTimeWide());
#else
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
    }

    bool install(HookTable& hooks) {
        for (b3host::gaddr a : {kFrame, kStepBegin, kLoopEnd, kKick})
            if (!hooks.has_row(a)) {
                std::fprintf(stderr, "phases: %08X has no native row: no phase meter\n", unsigned(a));
                return false;
            }
        const std::vector<Hook> set = {bind_hook(kFrame, HookLayer::kPort, &frame, this),
                                       bind_hook(kStepBegin, HookLayer::kPort, &step_begin, this),
                                       bind_hook(kLoopEnd, HookLayer::kPort, &loop_end, this),
                                       bind_hook(kKick, HookLayer::kPort, &kick, this)};
        for (const Hook& h : set)
            if (!h.fn) {
                std::fprintf(stderr, "phases: no bound hook slot left: no phase meter\n");
                return false;
            }
        std::string error;
        if (!hooks.install("port:phase_meter", set, &error)) {
            std::fprintf(stderr, "phases: %s: no phase meter\n", error.c_str());
            return false;
        }
        const char* p = std::getenv("B3NATIVE_PHASES_SEC");
        const double sec = p && *p ? std::atof(p) : 5.0;
        period_us_ = static_cast<std::uint64_t>((sec > 0.1 ? sec : 0.1) * 1e6);
        std::printf("phases: the race frame's phases and the game speed every %.1f wall seconds (B3NATIVE_PHASES)\n",
                    double(period_us_) / 1e6);
        if (const char* e = std::getenv("B3NATIVE_PHASES_STEPMS"); e && *e == '1') {   // FIXAB
            stepms_ = true;
            std::printf("phases: STEPMS (B3NATIVE_PHASES_STEPMS=1): every race frame's game-thread CPU and phase wall times, "
                        "32 a line (\"phases stepms: v/steps/cpu_us/frame_us/sim_us/kick_us/draw_us\")\n");
        }
        std::fflush(stdout);
        installed_ = true;
        return true;
    }
    ~PhaseMeter() {
        if (!installed_ || first_us_ == 0) return;
        stepms_flush();
        const std::uint64_t now = wall_us();
        flush(now);
        print("total", total_, now - first_us_);
    }

private:
    enum Bucket { kPre, kStep, kPost, kKickB, kDraw, kOut, kBuckets };
    enum Stage : std::uint8_t { kIdle, kInPre, kInStep, kInPost, kAfterPost, kInDraw };
    struct Acc {
        std::uint64_t us[kBuckets] = {};
        std::uint64_t frames = 0, race_frames = 0, steps = 0, other_us = 0, vblanks = 0, race_vblanks = 0;
        double world = 0;
        void add(const Acc& o) {
            for (int i = 0; i < kBuckets; ++i) us[i] += o.us[i];
            frames += o.frames, race_frames += o.race_frames, steps += o.steps, other_us += o.other_us;
            vblanks += o.vblanks, race_vblanks += o.race_vblanks, world += o.world;
        }
    };

    static float f32(b3host::gaddr g) {
        const std::uint32_t w = b3host::load<std::uint32_t>(g);
        float f;
        std::memcpy(&f, &w, sizeof f);
        return f;
    }
    void mark(Bucket b, std::uint64_t t) {
        cur_.us[b] += t - mark_;
        mark_ = t;
    }

    static void frame(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        PhaseMeter& m = *static_cast<PhaseMeter*>(user);
        const std::uint64_t t0 = wall_us();
        const std::uint64_t v0 = platform::vblank_count();
        if (m.first_us_ == 0) m.first_us_ = m.last_print_ = t0, m.world_ = f32(kWorldTime);
        if (m.last_exit_ != 0) {   // the gap since the last frame, to the class of that frame
            if (m.last_race_) m.cur_.us[kOut] += t0 - m.last_exit_;
            else m.cur_.other_us += t0 - m.last_exit_;
        }
        if (m.last_v_ != 0) {
            m.cur_.vblanks += v0 - m.last_v_;
            if (m.last_race_) m.cur_.race_vblanks += v0 - m.last_v_;
        }
        m.last_v_ = v0;
        const bool race = race_now();
        m.race_ = race;
        m.mark_ = t0;
        m.stage_ = race ? kInPre : kIdle;
        // this frame's own phases for the long-flip ring (the totals before it; its out gap)
        const bool lfl = race && b3live::longflip_on();
        const bool sms = race && m.stepms_;   // FIXAB
        std::uint64_t us0[kBuckets] = {}, steps0 = 0;
        const std::uint64_t out_gap = m.last_exit_ != 0 && m.last_race_ ? t0 - m.last_exit_ : 0;
        if (lfl || sms) {
            for (int b = 0; b < kBuckets; ++b) us0[b] = m.cur_.us[b];
            steps0 = m.cur_.steps;
        }
        const std::uint64_t cpu0 = sms ? b3live::game_waits::thread_cpu_ns() : 0;
        next(a, r);
        const std::uint64_t cpu1 = sms ? b3live::game_waits::thread_cpu_ns() : 0;
        const std::uint64_t t1 = wall_us();
        if (race) {
            m.mark(m.stage_ == kInPre ? kPre : m.stage_ == kInStep ? kStep : m.stage_ == kInPost || m.stage_ == kAfterPost ? kPost : kDraw, t1);
            ++m.cur_.race_frames;
            if (lfl) {
                b3live::LongflipPhases p;
                p.end_ns = b3live::clock_ns();
                p.vblank = platform::vblank_count();
                const Bucket order[5] = {kPre, kStep, kPost, kKickB, kDraw};
                for (int i = 0; i < 5; ++i) {
                    const std::uint64_t d = m.cur_.us[order[i]] - us0[order[i]];
                    p.us[i] = std::uint32_t(d > 0xFFFFFFFFull ? 0xFFFFFFFFull : d);
                }
                p.us[5] = std::uint32_t(out_gap > 0xFFFFFFFFull ? 0xFFFFFFFFull : out_gap);
                p.steps = std::uint32_t(m.cur_.steps - steps0);
                b3live::longflip_phases().push(p);
            }
            if (sms) {   // FIXAB: this race frame's record
                auto d = [&](Bucket b) { return static_cast<unsigned long long>(m.cur_.us[b] - us0[b]); };
                char rec[128];
                const int n = std::snprintf(rec, sizeof rec, " %llu/%llu/%llu/%llu/%llu/%llu/%llu",
                                            static_cast<unsigned long long>(platform::vblank_count()),
                                            static_cast<unsigned long long>(m.cur_.steps - steps0),
                                            static_cast<unsigned long long>(cpu0 && cpu1 >= cpu0 ? (cpu1 - cpu0) / 1000u : 0u),
                                            static_cast<unsigned long long>(t1 - t0), d(kPre) + d(kStep) + d(kPost), d(kKickB),
                                            d(kDraw));
                if (n > 0) m.stepms_buf_.append(rec, std::size_t(n < int(sizeof rec) ? n : int(sizeof rec) - 1));
                if (++m.stepms_n_ >= 32) m.stepms_flush();
            }
        } else {
            m.cur_.other_us += t1 - t0;
            if (m.stepms_n_) m.stepms_flush();   // FIXAB: the race's last records out at its end
        }
        ++m.cur_.frames;
        m.stage_ = kIdle;
        m.last_exit_ = t1;
        m.last_race_ = race;
        if (t1 - m.last_print_ >= m.period_us_) m.flush(t1);
    }
    static void step_begin(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        PhaseMeter& m = *static_cast<PhaseMeter*>(user);
        if (m.race_) {
            if (m.stage_ == kInPre) {
                m.mark(kPre, wall_us());
                m.stage_ = kInStep;
            }
            ++m.cur_.steps;
        }
        next(a, r);
    }
    static void loop_end(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        PhaseMeter& m = *static_cast<PhaseMeter*>(user);
        if (m.race_ && (m.stage_ == kInStep || m.stage_ == kInPre)) {
            m.mark(m.stage_ == kInStep ? kStep : kPre, wall_us());
            m.stage_ = kInPost;
            next(a, r);
            m.mark(kPost, wall_us());
            m.stage_ = kAfterPost;
            return;
        }
        next(a, r);
    }
    static void kick(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        PhaseMeter& m = *static_cast<PhaseMeter*>(user);
        if (m.race_ && m.stage_ == kAfterPost) {
            m.mark(kPost, wall_us());
            next(a, r);
            m.mark(kKickB, wall_us());
            m.stage_ = kInDraw;
            return;
        }
        next(a, r);
    }

    void stepms_flush() {   // FIXAB: the buffered race frames, one line
        if (stepms_n_ == 0) return;
        std::printf("phases stepms:%s\n", stepms_buf_.c_str());
        stepms_buf_.clear();
        stepms_n_ = 0;
    }
    void flush(std::uint64_t now) {
        const float w = f32(kWorldTime);
        float d = w - world_;
        if (d < 0) d = w > 0 ? w : 0;   // the world timer restarted (a new race): count from its zero
        cur_.world = d;
        world_ = w;
        print("", cur_, now - last_print_);
        total_.add(cur_);
        cur_ = Acc{};
        last_print_ = now;
    }
    void print(const char* what, const Acc& c, std::uint64_t wall) const {
        const double ws = double(wall) / 1e6;
        const double rf = c.race_frames ? double(c.race_frames) : 1.0;
        auto ms = [&](int b) { return double(c.us[b]) / 1000.0 / rf; };
        double sum = 0;
        for (int b = 0; b < kBuckets; ++b) sum += ms(b);
        const float dt = f32(kStepDt);
        std::printf("phases%s%s: v=%llu wall %.2f s: %llu frames (%llu race, %.2f VBlanks/race frame, %.2f steps/race frame, "
                    "step %.0f Hz)",
                    *what ? " " : "", what, static_cast<unsigned long long>(platform::vblank_count()), ws,
                    static_cast<unsigned long long>(c.frames), static_cast<unsigned long long>(c.race_frames),
                    c.race_frames ? double(c.race_vblanks) / rf : 0.0, c.race_frames ? double(c.steps) / rf : 0.0,
                    dt > 0 ? 1.0 / dt : 0.0);
        if (c.race_frames)
            std::printf(" | race ms/frame: pre %.2f step %.2f (%.2f a step) post %.2f kick %.2f draw %.2f out %.2f = %.2f",
                        ms(kPre), ms(kStep), c.steps ? double(c.us[kStep]) / 1000.0 / double(c.steps) : 0.0, ms(kPost),
                        ms(kKickB), ms(kDraw), ms(kOut), sum);
        if (c.frames > c.race_frames)
            std::printf(" | other %.2f ms/frame", double(c.other_us) / 1000.0 / double(c.frames - c.race_frames));
        std::printf(" | game speed %.3f (world %.2f s in %.2f s wall; VBlank time %.3f)\n", ws > 0 ? c.world / ws : 0.0,
                    c.world, ws, ws > 0 ? double(c.vblanks) / 59.94 / ws : 0.0);
        std::fflush(stdout);
    }

    Acc cur_, total_;
    std::uint64_t period_us_ = 5000000, first_us_ = 0, last_print_ = 0, last_exit_ = 0, mark_ = 0, last_v_ = 0;
    float world_ = 0;
    Stage stage_ = kIdle;
    bool race_ = false, last_race_ = false, installed_ = false;
    bool stepms_ = false;       // FIXAB (B3NATIVE_PHASES_STEPMS=1)
    std::string stepms_buf_;    // FIXAB: the records since the last line
    int stepms_n_ = 0;
};

}  // namespace b3native

#endif
