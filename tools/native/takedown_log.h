// The camera [C gen/native Update__24CB3TakedownCameraManagerFv 0x394C30]: CB3OfflineStageLogic::Update 0x395490 (a
// native row; called once a race step) updates two CB3TakedownCameraManager at stage + 0x20 + 0x10 i.
//   "takedown_cam: VBlank N: crash K game-thread waits (B3NATIVE_GAME_WAITS 1): W s wall, T ticks (VBlanks / 2)
#ifndef B3NATIVE_TAKEDOWN_LOG_H
#define B3NATIVE_TAKEDOWN_LOG_H

#include "b3host/call.h"
#include "b3live/audio_scene.h"   // the player's crash for the sound's output queue
#include "b3live/game_waits.h"    // the game thread's waits over each crash (B3NATIVE_GAME_WAITS)
#include "hook_table.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace b3native {

class TakedownLog {
public:
    static constexpr b3host::gaddr kStageLogicUpdate = 0x00395490u;   // CB3OfflineStageLogic::Update (matched row)
    static constexpr b3host::gaddr kPlayerCrashing = 0x0064EC9Au;     // CB3RaceCar+0x18EA of the player's car (impact_repress.h)

    static bool requested() {
        const char* e = std::getenv("B3NATIVE_TAKEDOWN_LOG");
        return !(e && std::strcmp(e, "0") == 0);
    }

    bool install(HookTable& hooks) {
        if (!hooks.has_row(kStageLogicUpdate)) return false;
        std::string error;
        std::vector<Hook> set = {{kStageLogicUpdate, HookLayer::kPort, &on_update, &next_}};
        if (!hooks.install("port:takedown_log", set, &error)) {
            std::fprintf(stderr, "takedown_cam: %s: no log\n", error.c_str());
            return false;
        }
        stage_ = 0;
        installed_ = true;
        std::printf("takedown_cam: on (CB3OfflineStageLogic::Update 0x%08X wrapped; reads only)\n", unsigned(kStageLogicUpdate));
        return true;
    }

    // native_play's VBlank loop, after the game's VBlank: the managers' state (reads only)
    void vblank(std::uint64_t v) {
        const b3host::gaddr stage = stage_;
        if (!stage) return;
        if (stage != last_stage_) {   // another race's stage: its managers start off
            last_stage_ = stage;
            for (Cam& c : cam_) c.on = false;
        }
        // read only while the stage updates (a step every 2 VBlanks): paused, between races or after the stage's end
        // the memory is left alone (a camera held over a pause is still on)
        bool updating = true;
        if (calls_ == last_calls_) {
            if (++idle_ > 8) updating = false;
        } else {
            idle_ = 0;
            last_calls_ = calls_;
        }
        const auto now = std::chrono::steady_clock::now();
        crash(v, now, updating);
        if (!updating) return;
        for (int i = 0; i < 2; ++i) {
            const b3host::gaddr m = stage + 0x20u + 0x10u * std::uint32_t(i);
            const bool on = b3host::load<std::uint8_t>(m + 0xEu) != 0;
            const float clock = b3host::load<float>(m + 0x4u);
            Cam& c = cam_[i];
            if (on && !c.on) {
                c.on = true;
                c.v0 = v;
                c.t0 = now;
                c.slow_end = 0;
                ++count_;
                c.n = count_;
                std::printf("takedown_cam: VBlank %llu: camera %u on (car %d, manager %d)\n", static_cast<unsigned long long>(v), c.n,
                            int(b3host::load<std::int32_t>(m + 0x8u)), i);
                std::fflush(stdout);
            }
            if (on && c.on && !c.slow_end && !(clock < 2.8f)) c.slow_end = v;
            if (!on && c.on) {
                c.on = false;
                const std::uint64_t n = v - c.v0;
                const double wall = std::chrono::duration<double>(now - c.t0).count();
                total_vb_ += n;
                total_wall_ += wall;
                std::printf("takedown_cam: VBlank %llu: camera %u off after %llu VBlanks (%.2f s game time; slow motion to VBlank %llu); "
                            "%.2f s wall, game speed %.2f\n",
                            static_cast<unsigned long long>(v), c.n, static_cast<unsigned long long>(n), double(n) / 59.94,
                            static_cast<unsigned long long>(c.slow_end), wall, wall > 0 ? double(n) / 59.94 / wall : 0.0);
                std::fflush(stdout);
            }
        }
    }
    unsigned cameras() const { return count_; }   // takedown cameras started so far (the play log, B3VITA_PLAYLOG)
    void report() const {
        if (!installed_) return;
        std::printf("takedown_cam: %u cameras, %llu VBlanks in all (%.1f s game time), %.1f s wall; %u player crashes, %llu VBlanks "
                    "in all (%.1f s game time), %.1f s wall; %llu stage logic updates\n",
                    count_, static_cast<unsigned long long>(total_vb_), double(total_vb_) / 59.94, total_wall_, crash_n_,
                    static_cast<unsigned long long>(crash_vb_), double(crash_vb_) / 59.94, crash_wall_,
                    static_cast<unsigned long long>(calls_));
        std::fflush(stdout);
    }

private:
    // the player's crash, by the crash flag (read while the stage updates; the end also when it stops updating)
    void crash(std::uint64_t v, std::chrono::steady_clock::time_point now, bool updating) {
        // a pause keeps the stage idle with the flag set: the crash stays on; it ends with the flag
        const bool flag = b3host::load<std::uint8_t>(kPlayerCrashing) != 0;
        if (updating) {
            step_v_ = v;
            step_t_ = now;
            if (crash_on_ && b3live::game_waits::on()) gw_step_ = b3live::game_waits::Snapshot::take();   // a stopped span's end
        }
        if (flag && !crash_on_ && updating) {
            crash_on_ = true;
            crash_v0_ = v;
            crash_t0_ = now;
            ++crash_n_;
            b3live::audio_scene::crash().store(true, std::memory_order_relaxed);
            if (b3live::game_waits::on()) gw0_ = gw_step_ = b3live::game_waits::Snapshot::take();   // the span's start
            std::printf("takedown_cam: VBlank %llu: crash %u on (the player's car)\n", static_cast<unsigned long long>(v), crash_n_);
            std::fflush(stdout);
        } else if (crash_on_ && (!flag || idle_ > 600)) {
            crash_on_ = false;
            b3live::audio_scene::crash().store(false, std::memory_order_relaxed);
            const bool stopped = flag;
            const std::uint64_t ve = stopped ? step_v_ : v;
            const auto te = stopped ? step_t_ : now;
            const std::uint64_t n = ve - crash_v0_;
            const double wall = std::chrono::duration<double>(te - crash_t0_).count();
            crash_vb_ += n;
            crash_wall_ += wall;
            std::printf("takedown_cam: VBlank %llu: crash %u off after %llu VBlanks (%.2f s game time); %.2f s wall, game speed %.2f%s\n",
                        static_cast<unsigned long long>(ve), crash_n_, static_cast<unsigned long long>(n), double(n) / 59.94, wall,
                        wall > 0 ? double(n) / 59.94 / wall : 0.0, stopped ? " (the stage stopped stepping with the flag set)" : "");
            std::fflush(stdout);
            if (b3live::game_waits::on())   // RACE-60 M3 (a stopped span: the meter at its last step, as its wall time)
                game_waits_line(ve, n, wall, stopped ? gw_step_ : b3live::game_waits::Snapshot::take());
        }
    }
    // the game thread's waits over the crash just ended (the meter now less at its "on"; the span's VBlanks n and wall
    // seconds as the "off" line's; `now` the meter at the span's end).
    void game_waits_line(std::uint64_t v, std::uint64_t n, double wall, const b3live::game_waits::Snapshot& now) const {
        using namespace b3live::game_waits;
        std::uint64_t d[kCount], c[kCount];
        for (int k = 0; k < kCount; ++k) {
            d[k] = now.ns[k] - gw0_.ns[k];
            c[k] = now.n[k] - gw0_.n[k];
        }
        const double ticks = n >= 2 ? double(n) / 2.0 : 1.0;
        auto ms = [](std::uint64_t ns) { return double(ns) / 1e6; };
        auto tk = [&](std::uint64_t ns) { return double(ns) / 1e6 / ticks; };
        const std::uint64_t in_hook = d[kLagBound] + d[kPacer] + d[kFeedFull];
        const std::uint64_t rest = d[kHook] > in_hook ? d[kHook] - in_hook : 0;
        const std::uint64_t metered = d[kHook] + d[kAudioJoin] + d[kCapJoin] + d[kCapQueue];
        const std::uint64_t wall_ns = std::uint64_t(wall * 1e9);
        const std::uint64_t unmetered = wall_ns > metered ? wall_ns - metered : 0;
        std::printf("takedown_cam: VBlank %llu: crash %u game-thread waits (B3NATIVE_GAME_WAITS 1): %.2f s wall, %.0f ticks (VBlanks / 2); ms in all "
                    "(ms a tick, count): VBlank hook %.1f (%.2f, %llu) = lag bound %.1f (%.2f, %llu) + pacer sleeps %.1f (%.2f, %llu) + feed full %.1f "
                    "(%.2f, %llu) + the rest of the hook %.1f (%.2f); audio join %.1f (%.2f, %llu); capture helper join %.1f (%.2f, %llu); capture "
                    "queue full %.1f (%.2f, %llu); the metered waits %.1f ms (%.2f a tick), unmetered %.1f ms (%.2f a tick: the game's own CPU and "
                    "any wait not listed)\n",
                    static_cast<unsigned long long>(v), crash_n_, wall, ticks, ms(d[kHook]), tk(d[kHook]), static_cast<unsigned long long>(c[kHook]),
                    ms(d[kLagBound]), tk(d[kLagBound]), static_cast<unsigned long long>(c[kLagBound]), ms(d[kPacer]), tk(d[kPacer]),
                    static_cast<unsigned long long>(c[kPacer]), ms(d[kFeedFull]), tk(d[kFeedFull]), static_cast<unsigned long long>(c[kFeedFull]),
                    ms(rest), tk(rest), ms(d[kAudioJoin]), tk(d[kAudioJoin]), static_cast<unsigned long long>(c[kAudioJoin]), ms(d[kCapJoin]),
                    tk(d[kCapJoin]), static_cast<unsigned long long>(c[kCapJoin]), ms(d[kCapQueue]), tk(d[kCapQueue]),
                    static_cast<unsigned long long>(c[kCapQueue]), ms(metered), tk(metered), ms(unmetered), tk(unmetered));
        std::fflush(stdout);
    }
    struct Cam {
        bool on = false;
        unsigned n = 0;
        std::uint64_t v0 = 0, slow_end = 0;
        std::chrono::steady_clock::time_point t0;
    };
    static void on_update(const b3host::CallArgs& a, b3host::CallResult& r) {
        next_(a, r);
        stage_ = a.gpr[0].w[0] & 0x01FFFFFFu;
        ++calls_;
    }
    static inline HookEntry next_ = nullptr;
    static inline b3host::gaddr stage_ = 0;
    static inline std::uint64_t calls_ = 0;
    b3host::gaddr last_stage_ = 0;
    std::uint64_t last_calls_ = 0;
    unsigned idle_ = 0;
    bool installed_ = false;
    Cam cam_[2];
    unsigned count_ = 0;
    std::uint64_t total_vb_ = 0;
    double total_wall_ = 0;
    bool crash_on_ = false;
    std::uint64_t step_v_ = 0;   // the VBlank of the stage's last step (and its wall time)
    std::chrono::steady_clock::time_point step_t_;
    unsigned crash_n_ = 0;
    std::uint64_t crash_v0_ = 0, crash_vb_ = 0;
    std::chrono::steady_clock::time_point crash_t0_;
    double crash_wall_ = 0;
    b3live::game_waits::Snapshot gw0_, gw_step_;   // the meter at the crash's on / at its last stage step
};

}  // namespace b3native

#endif
