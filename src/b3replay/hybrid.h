// the 60 mode's HYBRID of whole frames and the reprojection (B3NATIVE_SIXTY_HYBRID, default 1 while the render pipeline
// is on and WP-R2's paced reprojection is the mode).
#ifndef B3REPLAY_HYBRID_H
#define B3REPLAY_HYBRID_H

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace b3replay {

class HybridCtl {
public:
    HybridCtl() {
        if (const char* e = std::getenv("B3NATIVE_SIXTY_HYBRID_WIN"); e && *e) win_ = std::max(8, std::atoi(e));
        if (const char* e = std::getenv("B3NATIVE_SIXTY_HYBRID_FPS"); e && *e) fps_ = std::clamp(std::atof(e), 20.0, 60.0);
        if (const char* e = std::getenv("B3NATIVE_SIXTY_HYBRID_INC"); e && *e) inc_ = std::clamp(std::atof(e), 1.0, 100.0) / 100.0;
        if (const char* e = std::getenv("B3NATIVE_SIXTY_HYBRID_DEC"); e && *e) dec_ = std::clamp(std::atof(e), 0.0, 99.0) / 100.0;
    }
    static bool wanted() { const char* e = std::getenv("B3NATIVE_SIXTY_HYBRID"); return !(e && *e == '0'); }

    // An in-between frame (WP-R2's plan 2): true = draw it whole, false = reproject it. `total` / `vbl`: the flips so
    // far and the VBlanks they took (their intervals' sum); `can_reproject`: the device holds a kept tick frame.
    bool whole(std::uint64_t total, std::uint64_t vbl, bool can_reproject) {
        if (!started_ || total < t0_ || vbl < v0_) {
            started_ = true;
            t0_ = total;
            v0_ = vbl;
        }
        if (total - t0_ >= std::uint64_t(win_) && vbl > v0_) {   // a window: the rate over it against the target
            const double rate = 60.0 * double(total - t0_) / double(vbl - v0_);
            win_flips_ += total - t0_;
            win_vbl_ += vbl - v0_;
            if (rate >= fps_) {
                p_ = std::min(1.0, p_ + inc_);
                ++at_;
            } else {
                p_ *= dec_;
                ++under_;
            }
            t0_ = total;
            v0_ = vbl;
        }
        p_lo_ = std::min(p_lo_, p_);
        p_hi_ = std::max(p_hi_, p_);
        acc_ += p_;
        bool w = acc_ >= 1.0;
        if (w) acc_ -= 1.0;
        if (!can_reproject) {
            if (!w) ++forced_;
            w = true;
        }
        ++(w ? whole_n_ : rp_n_);
        return w;
    }
    // every race frame (for the share), and the line every 600 of them
    void frame_done(bool race, bool tick_frame) {
        if (!race) return;
        ++race_n_;
        tick_n_ += tick_frame;
        if (race_n_ % 600 != 0) return;
        const std::uint64_t full_frames = tick_n_ + whole_n_;
        auto pct = [](std::uint64_t a, std::uint64_t b) { return b ? 100.0 * double(a) / double(b) : 0.0; };
        std::printf("[b3live] RES-P hybrid (B3NATIVE_SIXTY_HYBRID 1: whole share by the display's rate, target %.0f fps, window %d flips, "
                    "+%.0f / x%.2f): %llu race frames: %llu tick frames, in-between %llu whole / %llu reprojected (%llu whole for want of "
                    "a kept frame); fully rendered %.1f%%; whole share now %.2f (%.2f-%.2f in the last 600); windows at the target %llu, "
                    "under %llu; their rate %.1f fps\n",
                    fps_, win_, inc_ * 100.0, dec_, (unsigned long long)race_n_, (unsigned long long)tick_n_, (unsigned long long)whole_n_,
                    (unsigned long long)rp_n_, (unsigned long long)forced_, pct(full_frames, race_n_), p_, p_lo_, p_hi_,
                    (unsigned long long)at_, (unsigned long long)under_, win_vbl_ ? 60.0 * double(win_flips_) / double(win_vbl_) : 0.0);
        std::fflush(stdout);
        p_lo_ = p_hi_ = p_;
    }

private:
    int win_ = 32;
    double fps_ = 55.0, inc_ = 0.10, dec_ = 0.60, p_ = 1.0, p_lo_ = 1.0, p_hi_ = 1.0, acc_ = 0.0;
    bool started_ = false;
    std::uint64_t t0_ = 0, v0_ = 0;
    std::uint64_t whole_n_ = 0, rp_n_ = 0, forced_ = 0, at_ = 0, under_ = 0, win_flips_ = 0, win_vbl_ = 0;
    std::uint64_t race_n_ = 0, tick_n_ = 0;
};

}  // namespace b3replay

#endif
