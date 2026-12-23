// step_rate.h -- native mode: B3NATIVE_STEP_HZ=30 runs races at 30 game steps a second (dt 1/30 s, one step for every
// two VBlanks) through the game's own 30 Hz configuration. 60 or unset: off (no hook; the retail rate).
// 0x52267C, world time at 0x522680) is prepared later, at the world's load (0x19A950), so it takes the rate set here.
// Every step clock takes its dt from 0x4E2740 (Recomp TS1; the world timer's dt is read by the cars, physics, AI and
// sound). The online race starts (0x38D9B0 / 0x38E5B0, a1 = 0) are never reached offline; they stay at 60.
//   0x131100  marks "inside the menus' exit" while it runs.
//   0x1D3EE0  inside the menus' exit an a1 = 0 call runs with a1 = 1 (the game's own 30 Hz path, min vsync 2: in our
//             virtual-time model each drawn frame then takes 1/30 s of virtual VBlanks, so the IOP / SPU2 / RWA mix,
//             alarms and pads stay level with game time), and the race's frame-rate manager period 0x4E11D8 (read
//             only by 0x1322B0 when the race stage starts: CGtFramerateManager::Construct) becomes 33.333 ms. Any other
//             a1 = 0 call puts the period back (16.667 ms) and ends the 30 Hz race; an a1 = 1 call (the menus) ends it.
//   0x132090  UpdatePreSimulation (CRASH60): while a race runs at 30 Hz, the half-rate request 0x51BAA5 (gGame +
// Left as the game has them: a pause-menu restart does not call 0x1D3EE0 (the race stays at 30 Hz); the results and the
// replay run in the race's own stage (30 Hz).
//             0x2DA65; the crash camera and split screen set it) is cleared at entry, so the latch never switches:
//             without this a crash camera would give two 1/30 steps a frame and its end would call 0x1F4290(1)
//             (min vsync back to 1). At 30 Hz a crash camera is one 1/30 step every two VBlanks, the same game time per
//             VBlank as the 60 Hz half rate (two 1/60 steps). func_00441590's dt * 2 under the active latch 0x51BAA6 is
//             not taken (the latch stays 0), as it should not be with dt already 1/30.
// 0x1F4290 value: SetFrontendFrameRate's a1, and the half-rate latch gGame + 0x2DA66 that UpdatePreSimulation moves with
// the request this port clears; func_00132600's case 6 zeroes the latch without a call, so a crash camera still on at a
// stage change leaves retail at 2: walk B's results load, 274 VBlanks exact, stays as it was).
#ifndef B3NATIVE_STEP_RATE_H
#define B3NATIVE_STEP_RATE_H

#include "fast_load.h"
#include "hook_table.h"

#include "b3host/call.h"
#include "b3host/host.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace b3native {

class StepRate {
public:
    static constexpr b3host::gaddr kMenusExit = 0x00131100u;    // CB3FrontEnd release (vfunc 0x18)
    static constexpr b3host::gaddr kSetRate = 0x001D3EE0u;      // SetFrontendFrameRate__7CB3GameFb
    static constexpr b3host::gaddr kPreSim = 0x00132090u;       // UpdatePreSimulation__7CB3GameFv
    static constexpr b3host::gaddr kRacePeriod = 0x004E11D8u;   // f32 ms, the race stage's frame-rate manager period
    static constexpr b3host::gaddr kHalfRequest = 0x0051BAA5u;  // u8, gGame + 0x2DA65
    static constexpr b3host::gaddr kStepDt = 0x004E2740u;       // f32 s, 1 / rate
    static constexpr b3host::gaddr kMinVsync = 0x004E17DCu;     // u8 rwDMAMinVsyncCnt (0x1F4290 writes it)
    static constexpr b3host::gaddr kGameState = 0x0051BAD0u;    // s32 gGame (0x4EE040) + 0x2DA90: func_00132600's state
    static constexpr b3host::gaddr kDebugOn = 0x004EB1E0u;      // u8 D_004EB1E0 (UpdatePreSimulation returns early at 0)
    static constexpr std::uint32_t kPeriod30 = 0x42055555u;     // 33.333332f
    static constexpr std::uint32_t kPeriod60 = 0x41855555u;     // 16.666666f (retail's value)

    // B3NATIVE_STEP_HZ: 30 on; 60 or unset off; anything else refused (off)
    static bool requested() {
        const char* e = std::getenv("B3NATIVE_STEP_HZ");
        if (!e || !*e || std::strcmp(e, "60") == 0) return false;
        if (std::strcmp(e, "30") == 0) return true;
        std::fprintf(stderr, "step_rate: B3NATIVE_STEP_HZ=%s: only 30 (or 60, off): the retail rate\n", e);
        return false;
    }

    // B3NATIVE_STEP_AT_RACE: 1 (default) the loads at min vsync 1 (above)
    static bool at_race_requested() {
        const char* e = std::getenv("B3NATIVE_STEP_AT_RACE");
        return !e || !*e || *e != '0';
    }

    bool install(HookTable& hooks) {
        for (b3host::gaddr a : {kMenusExit, kSetRate, kPreSim})
            if (!hooks.has_row(a)) {
                std::fprintf(stderr, "step_rate: %08X has no native row: the retail rate\n", unsigned(a));
                return false;
            }
        const std::vector<Hook> set = {bind_hook(kMenusExit, HookLayer::kPort, &menus_exit, this),
                                       bind_hook(kSetRate, HookLayer::kPort, &set_rate, this),
                                       bind_hook(kPreSim, HookLayer::kPort, &pre_sim, this)};
        for (const Hook& h : set)
            if (!h.fn) {
                std::fprintf(stderr, "step_rate: no bound hook slot left: the retail rate\n");
                return false;
            }
        std::string error;
        if (!hooks.install("port:step_rate", set, &error)) {
            std::fprintf(stderr, "step_rate: %s: the retail rate\n", error.c_str());
            return false;
        }
        std::printf("step_rate: races run 30 game steps a second (B3NATIVE_STEP_HZ=30: the game's a1 = 1 rate, min vsync "
                    "2, frame period 33.333 ms; the half-rate latch held off)\n");
        std::fflush(stdout);
        at_race_ = at_race_requested();
        std::printf("step_rate: loads at the retail rate %s (B3NATIVE_STEP_AT_RACE=%d: %s)\n", at_race_ ? "on" : "off",
                    at_race_ ? 1 : 0, at_race_ ? "min vsync 1 while the loading screen is up, 2 from the race stage's start"
                                               : "the loads at min vsync 2, twice the VBlanks");
        std::fflush(stdout);
        installed_ = true;
        return true;
    }
    // Once a VBlank (native_play's loop; `loading` = fast_load.h loading_page_up this VBlank, `v` the VBlank, for the
    // log)
    void vblank(bool loading, std::uint64_t v) {
        if (!at_race_) return;
        vblank_ = v;
        if (!loading) raced_ = false;   // re-armed for the next loading screen
        const bool sim = sim_vb_ != 0 && v - sim_vb_ <= 3;
        if (b3host::load<std::uint32_t>(kGameState) == 6) shadow66_ = 0;   // func_00132600 case 6 zeroes the latch, no call
        if (race30_ && loading && !raced_ && !sim && retail_min_ == 1) {
            if (b3host::load<std::uint8_t>(kMinVsync) == 2) {
                b3host::store<std::uint8_t>(kMinVsync, 1);
                if (!lowered_) {
                    lowered_ = true;
                    load_from_ = v;
                    ++loads_;
                    if (loads_ <= 16) {
                        std::printf("step_rate: VBlank %llu: a load in the 30 Hz race: min vsync 1 while the loading screen "
                                    "is up\n", static_cast<unsigned long long>(v));
                        std::fflush(stdout);
                    }
                }
            }
        } else if (lowered_) {
            end_load(!race30_ ? "the game set its own rate" : loading ? "race frames" : "the loading screen gone");
        }
    }
    ~StepRate() { report(); }
    void report() const {
        if (!installed_) return;
        std::printf("step_rate: %u races at 30 Hz, %u half-rate requests cleared (%u crash-camera / split-screen "
                    "starts); %u loads at min vsync 1 (%llu VBlanks)\n", races_, cleared_, starts_, loads_,
                    static_cast<unsigned long long>(load_vblanks_));
        std::fflush(stdout);
    }
    bool race30() const { return race30_; }

private:
    static void menus_exit(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        StepRate& s = *static_cast<StepRate*>(user);
        ++s.in_exit_;
        next(a, r);
        --s.in_exit_;
    }
    static void set_rate(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        StepRate& s = *static_cast<StepRate*>(user);
        const std::uint32_t a1 = a.gpr[1].w[0];
        if (s.in_exit_ > 0 && a1 == 0) {
            b3host::CallArgs b = a;
            b.gpr[1] = b3host::make_u128(1u, 0u, 0u, 0u);
            next(b, r);
            b3host::store<std::uint32_t>(kRacePeriod, kPeriod30);
            s.race30_ = true;
            s.retail_min_ = 1;   // retail's a1 = 0: 0x1F4290(1)
            ++s.races_;
            if (s.races_ <= 8) {
                const std::uint32_t dt = b3host::load<std::uint32_t>(kStepDt);
                float f;
                std::memcpy(&f, &dt, sizeof f);
                std::printf("step_rate: the menus' exit: race %u at 30 game steps a second (dt %.6f s)\n", s.races_, f);
                std::fflush(stdout);
            }
            return;
        }
        next(a, r);
        if (a1 == 0) b3host::store<std::uint32_t>(kRacePeriod, kPeriod60);
        s.race30_ = false;
        s.retail_min_ = a1 != 0 ? 2 : 1;
    }
    // the load's end: min vsync 2 again (the 30 Hz race). The VBlank rule ends it otherwise (a loading screen gone
    // without a race frame).
    void end_load(const char* why) {
        lowered_ = false;
        if (race30_ && b3host::load<std::uint8_t>(kMinVsync) == 1) b3host::store<std::uint8_t>(kMinVsync, 2);
        load_vblanks_ += vblank_ - load_from_;
        if (loads_ <= 16) {
            std::printf("step_rate: VBlank %llu: the load's end after %llu VBlanks (%s): min vsync %u\n",
                        static_cast<unsigned long long>(vblank_), static_cast<unsigned long long>(vblank_ - load_from_), why,
                        unsigned(b3host::load<std::uint8_t>(kMinVsync)));
            std::fflush(stdout);
        }
    }
    static void pre_sim(const b3host::CallArgs& a, b3host::CallResult& r, void* user, HookEntry next) {
        StepRate& s = *static_cast<StepRate*>(user);
        s.sim_vb_ = s.vblank_ ? s.vblank_ : 1;
        // the retail latch (UpdatePreSimulation: gGame + 0x2DA66 follows the request 0x2DA65 with a 0x1F4290(2 / 1)
        // call on each change, when D_004EB1E0 is set), shadowed from the request before it is cleared below
        if (b3host::load<std::uint8_t>(kDebugOn) != 0) {
            const std::uint8_t q = b3host::load<std::uint8_t>(kHalfRequest) != 0 ? 1 : 0;
            if (q != s.shadow66_) {
                s.shadow66_ = q;
                s.retail_min_ = q ? 2 : 1;
            }
        }
        if (s.lowered_) {
            s.raced_ = true;   // the loading page may stay up a VBlank longer: not lowered again until it goes
            s.end_load("the race stage's first frame");
        }
        if (s.race30_) {
            const std::uint8_t q = b3host::load<std::uint8_t>(kHalfRequest);
            if (q != 0) {
                b3host::store<std::uint8_t>(kHalfRequest, 0);
                ++s.cleared_;
                if (!s.requesting_) ++s.starts_;
            }
            s.requesting_ = q != 0;
        }
        next(a, r);
    }

    int in_exit_ = 0;
    bool race30_ = false, requesting_ = false, installed_ = false;
    // B3NATIVE_STEP_AT_RACE; min vsync held at 1 for a load now; the race began under this loading screen
    bool at_race_ = false, lowered_ = false, raced_ = false;
    unsigned races_ = 0, cleared_ = 0, starts_ = 0, loads_ = 0;
    std::uint64_t vblank_ = 0, sim_vb_ = 0, load_from_ = 0, load_vblanks_ = 0;   // sim_vb_: the last UpdatePreSimulation's
    // the min vsync retail would have now (its last 0x1F4290 value: SetFrontendFrameRate's, the half-rate latch's) and
    // retail's latch gGame + 0x2DA66 (held at 0 here by the cleared requests)
    std::uint8_t retail_min_ = 1, shadow66_ = 0;
};

}  // namespace b3native

#endif
