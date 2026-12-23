// impact_repress.h -- crashmode. Input-side, opt-in on the PC, the default in the Vita's native eboot: Impact Time on a
// fresh R1 press only.
// 0x64D3B0, set to 1 by CB3RaceCar::StartCrashing (0x1519F0), cleared by StopCrashing (0x1519E0). Read only while the
// game reads the player's accelerator (the key map's driving context: in a race, crashes included). IMPACT_REPRESS_FLAG
// (B3NATIVE_IMPACT_REPRESS_FLAG=1, default 0): the crash's end by the crash flag alone.
#ifndef B3NATIVE_IMPACT_REPRESS_H
#define B3NATIVE_IMPACT_REPRESS_H

#include "input_keys.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace b3native {

class ImpactRepress {
public:
    static constexpr std::uint32_t kCrashing = 0x0064EC9Au;
    static constexpr std::uint32_t kWorldDt = 0x0051BAC8u;   // f32 (the marker above)
    static constexpr unsigned kOutEnd = 30;                  // IMPACT_REPRESS_FLAG: VBlanks out of driving that end a crash
    static constexpr unsigned kLineBudget = 600;

    // B3NATIVE_IMPACT_REPRESS (see above)
    static bool requested() {
        if (const char* e = std::getenv("B3NATIVE_IMPACT_REPRESS"); e && *e) return *e != '0';
#if defined(__vita__) && defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        return true;
#else
        return false;
#endif
    }
    // B3NATIVE_IMPACT_REPRESS_FLAG (see above; default 0)
    static bool flag_requested() {
        const char* e = std::getenv("B3NATIVE_IMPACT_REPRESS_FLAG");
        return e && *e == '1';
    }

    explicit ImpactRepress(bool on, bool flag_end = false) : on_(on), flag_end_(flag_end) {}

    // r: port 1's report for VBlank v (changed in place while R1 is withheld); driving: the key map's context;
    // crashing: the crash flag's byte; world_dt: D_0051BAC8 (0: not read). True when R1 was withheld this VBlank.
    bool apply(std::array<unsigned char, 32>& r, std::uint64_t v, bool driving, bool crashing, float world_dt = 0.0f) {
        using input::Ds2;
        const int b = static_cast<int>(Ds2::R1), p = input::pressure_byte(Ds2::R1);
        const bool held = (r[std::size_t(b >> 3)] & (1u << (b & 7))) == 0;
        const bool flag = crashing;
        if (!flag_end_ || !crashing_) {
            crashing = flag && driving;   // a start needs the driving context (both modes); the old end: any flip
            out_ = 0;
        } else {   // IMPACT_REPRESS_FLAG: in a crash, only the flag (or a long stay out of driving) ends it
            out_ = driving ? 0 : out_ + 1;
            crashing = flag && out_ < kOutEnd;
        }
        const bool impact = world_dt > 0.0f && world_dt < 1.0f / 120.0f;
        if (crashing && !crashing_) {
            ++crashes_;
            start_ = v;
            withheld_now_ = 0;
            it_now_ = 0;
            it_said_ = false;
            masked_ = on_ && held;
            if (line())
                std::printf("impact_repress: VBlank %llu: crash %u started, R1 %s%s (world dt %s)\n", static_cast<unsigned long long>(v), crashes_,
                            held ? "held" : "up", masked_ ? ": R1 withheld until released (Impact Time on a fresh press)" : "", dt_name(world_dt));
        } else if (!crashing && crashing_) {
            if (line())
                std::printf("impact_repress: VBlank %llu: crash %u ended after %llu VBlanks (R1 withheld %u of them; Impact Time %u VBlanks%s)%s\n",
                            static_cast<unsigned long long>(v), crashes_, static_cast<unsigned long long>(v - start_), withheld_now_, it_now_,
                            it_now_ ? ", world dt 1/300" : "", flag_end_ && flag ? " (left driving with the flag set)" : "");
            masked_ = false;
        }
        crashing_ = crashing;
        if (crashing_) {
            if (impact) {
                ++it_now_;
                ++it_;
                if (!it_said_) {
                    it_said_ = true;
                    if (line())
                        std::printf("impact_repress: VBlank %llu: Impact Time in crash %u (world dt %s, R1 %s)\n", static_cast<unsigned long long>(v),
                                    crashes_, dt_name(world_dt), held ? "held" : "up");
                }
            }
            if (held && !prev_held_ && !masked_ && line())
                std::printf("impact_repress: VBlank %llu: R1 pressed in crash %u: passed\n", static_cast<unsigned long long>(v), crashes_);
        }
        prev_held_ = held;
        if (masked_ && !held) {
            masked_ = false;
            if (line())
                std::printf("impact_repress: VBlank %llu: R1 released in crash %u: a new press is passed\n", static_cast<unsigned long long>(v), crashes_);
        }
        if (pending_flush_) {
            pending_flush_ = false;
            std::fflush(stdout);
        }
        if (!masked_) return false;
        r[std::size_t(b >> 3)] = static_cast<unsigned char>(r[std::size_t(b >> 3)] | (1u << (b & 7)));
        if (p >= 0) r[std::size_t(p)] = 0;
        ++withheld_now_;
        ++withheld_;
        return true;
    }
    void report() const {
        std::printf("impact_repress: %s%s; %u crashes, R1 withheld for %u VBlanks, Impact Time %u crash VBlanks (%u lines not printed)\n",
                    on_ ? "on (B3NATIVE_IMPACT_REPRESS)" : "off", flag_end_ ? ", crash ends by the flag (B3NATIVE_IMPACT_REPRESS_FLAG 1)" : "",
                    crashes_, withheld_, it_, suppressed_);
        std::fflush(stdout);
    }

private:
    // the shared line budget: true when a line may be printed (apply flushes once after its lines)
    bool line() {
        if (lines_ < kLineBudget) {
            ++lines_;
            pending_flush_ = true;
            return true;
        }
        ++suppressed_;
        return false;
    }
    static const char* dt_name(float dt) {
        if (!(dt > 0.0f)) return "?";
        if (dt < 1.0f / 120.0f) return "1/300 (Impact Time)";
        return dt < 1.0f / 45.0f ? "1/60" : "1/30 or more";
    }

    bool on_, flag_end_;
    bool crashing_ = false, masked_ = false, prev_held_ = false, it_said_ = false, pending_flush_ = false;
    unsigned out_ = 0;
    std::uint64_t start_ = 0;
    unsigned crashes_ = 0, withheld_ = 0, withheld_now_ = 0, it_now_ = 0, it_ = 0, lines_ = 0, suppressed_ = 0;
};

}  // namespace b3native

#endif
