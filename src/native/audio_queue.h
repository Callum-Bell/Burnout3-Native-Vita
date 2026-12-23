// src/native/audio_queue.h (audioq): the sound's output queue between the game's mix and the playback device, without
// SDL (tests/test_audio_device.cpp; tools/native/audio_sim.cpp plays a captured mix through it).
//   - rate: the device's stream is told to read the queue a fraction of a percent slower or faster
//   - starving (the game thread late: a stall, a load; the queue holds less than the device asks for)
//   - too much (a burst: the pacer catching up): above target + band the oldest frames are dropped down to the target
#ifndef B3_NATIVE_AUDIO_QUEUE_H
#define B3_NATIVE_AUDIO_QUEUE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace b3native {

class OutputQueue {
public:
    static constexpr std::size_t kFade = 128;              // frames (2.7 ms): fades and crossfades
    static constexpr std::size_t kCapacity = 48000 * 2;    // frames (2 s): beyond it the oldest go at once
    static constexpr double kMaxAdjust = 0.005;            // the ratio at most 0.5 % off 1 (under 9 cents)
    static constexpr double kP = 0.1;                      // ratio change per second of level error
    static constexpr double kI = 0.01;                     // per second of error, per second
    static constexpr double kSlew = 0.00005;               // the ratio's change at most this per push (~0.3 % a second)
    static constexpr double kSmooth = 0.05;                // the level's smoothing per push (~20 pushes)
    static constexpr double kIntegrateWithin = 0.02;       // s: the integral moves only within 20 ms of the target
    static constexpr double kRateSmooth = 0.3;
    static constexpr double kFollowSlew = 0.004;
    static constexpr std::size_t kLateFrames = 1200;       // 25 ms of output without a push

    explicit OutputQueue(std::size_t target = 2880, std::size_t band = 7200) : target_(target), band_(band) { buf_.resize(2 * kCapacity); }

    void set_target(std::size_t target) { std::lock_guard<std::mutex> l(mu_); target_ = std::max<std::size_t>(target, kFade * 2); }
    std::size_t target() const { std::lock_guard<std::mutex> l(mu_); return target_; }
    // The target for a device pulling `block` frames at a time: at least `target`, and the block plus a fade and two
    // VBlanks (a pull always finds a block while the game is on time, one late VBlank included)
    static std::size_t target_for(std::size_t target, std::size_t block) { return std::max(target, block + kFade + 2 * 800); }

    // Game thread: `n` frames of the mix (L, R interleaved). Then: a drop down to the target when above target + band
    // (crossfaded), and the rate control's next ratio.
    void push(const std::int16_t* lr, std::size_t n) {
        std::lock_guard<std::mutex> l(mu_);
        pushed_ += n;
        if (follow_) {   // the game's rate against the device's, every ~100 ms of the device (smoothed)
            win_push_ += double(n);
            if (win_dev_ >= 4800.0) {
                const double r = win_push_ / win_dev_;
                rate_ = rate_ < 0.0 ? r : rate_ + (r - rate_) * kRateSmooth;
                win_push_ = win_dev_ = 0.0;
            }
        }
        since_push_ = 0;
        if (!playing_ && starving_) pushed_in_starve_ = true;
        for (std::size_t k = 0; k < n; ++k) {
            if (size_ == kCapacity) {   // (2 s queued: the oldest frame goes)
                head_ = (head_ + 1) % kCapacity;
                --size_;
                ++dropped_;
            }
            const std::size_t i = (head_ + size_) % kCapacity;
            buf_[2 * i] = lr[2 * k];
            buf_[2 * i + 1] = lr[2 * k + 1];
            ++size_;
        }
        if (size_ > target_ + band_) drop_to(target_);
        control(n);
    }

    // Audio thread: exactly `n` frames into `out` (the device asks; silence where the queue has nothing to give).
    void pull(std::int16_t* out, std::size_t n) {
        std::lock_guard<std::mutex> l(mu_);
        if (!playing_) {
            // B3NATIVE_AUDIO_QUIET_SPAN: a late that a silent span (set_quiet) overtakes is that span's silence from
            // then on (its refill after the span too): its frames before the span stay the late's
            if (quiet_span_ && quiet_ && starving_ && !starve_quiet_) {
                starve_quiet_ = true;
                ++into_quiet_;
                into_quiet_frames_ += cur_pad_;
            }
            const std::size_t want = resume_ && started_ && starving_ && !starve_quiet_ ? std::min(resume_, target_) : target_;
            if (size_ < want) {   // filling (at the start, after starving): silence until the cushion is there
                std::fill(out, out + 2 * n, std::int16_t(0));
                if (started_) {
                    (starve_quiet_ ? quiet_padded_ : padded_) += n;
                    cur_pad_ += n;
                    (pushed_in_starve_ ? cur_refill_ : cur_gap_) += n;
                    if (quiet_) cur_quiet_ += n;
                }
                return;
            }
            if (starving_) {
                last_ = Starve{cur_pad_, cur_gap_, cur_refill_, cur_quiet_, size_, want, quiet_at_starve_, starve_into_ != into_quiet_};
                ++starve_seq_;
                if (want < target_) ++early_resumes_;
            }
            if (starving_ && !starve_quiet_ && refill_ > 0.0 && started_) refill_on_ = true, ++refills_;
            // AUDIO D2-b (B3NATIVE_AUDIO_FOLLOW_FIX bit 2): the follow's window starts again when the sound is back.
            if (follow_ && follow_refill_fix_ && starving_) {
                win_push_ = win_dev_ = 0.0;
                ++follow_window_resets_;
            }
            starving_ = pushed_in_starve_ = false;
            playing_ = true;
            fade_in_ = 0;   // the next kFade frames fade in
        }
        started_ = true;
        // the game late (no push for kLateFrames of output before this pull) and this block would leave less than a
        // fade
        const bool late_end = size_ < n + kFade && since_push_ > kLateFrames;
        since_push_ += n;
        if (follow_) win_dev_ += double(n) / ratio_;
        if (size_ >= n && !late_end) {   // the usual case
            take(out, n);
            return;
        }
        // starving (less than the device asks for, or late at this block's end): what there is up to the block, its
        // last frames faded out to silence, then silence for the rest of the block
        const std::size_t m = std::min(size_, n);
        take(out, m);
        if (size_ > 0) {   // (late at the block's end: the few frames left after it would come after the gap: dropped)
            dropped_ += size_;
            head_ = (head_ + size_) % kCapacity;
            size_ = 0;
        }
        const std::size_t f = std::min(kFade, m);
        for (std::size_t k = 0; k < f; ++k) {
            const double g = double(f - 1 - k) / double(f);   // to 0 at the last frame
            scale(out + 2 * (m - f + k), g);
        }
        std::fill(out + 2 * m, out + 2 * n, std::int16_t(0));
        // a starve while the game is silent on purpose (set_quiet) is that silence, not the game late
        starve_quiet_ = quiet_;
        (starve_quiet_ ? quiet_padded_ : padded_) += n - m;
        ++(starve_quiet_ ? quiet_underruns_ : underruns_);
        playing_ = false;
        starving_ = true;
        pushed_in_starve_ = false;
        cur_pad_ = cur_gap_ = n - m;
        cur_refill_ = 0;
        cur_quiet_ = quiet_ ? n - m : 0;
        quiet_at_starve_ = quiet_;
        starve_into_ = into_quiet_;
    }
    // the last starve that ended (the sound back): its silence, split at the game's first push after it (gap: the game
    // late, no push; refill: the game back, the queue filling to `want`)
    struct Starve {
        std::uint64_t pad = 0, gap = 0, refill = 0, quiet_frames = 0;
        std::size_t level = 0, want = 0;
        bool quiet = false, into_quiet = false;
    };
    std::uint64_t last_starve(Starve& s) const { std::lock_guard<std::mutex> l(mu_); s = last_; return starve_seq_; }
    void set_resume(std::size_t frames) { std::lock_guard<std::mutex> l(mu_); resume_ = frames; }
    void set_quiet_span(bool on) { std::lock_guard<std::mutex> l(mu_); quiet_span_ = on; }
    void set_refill_reach(double r) { std::lock_guard<std::mutex> l(mu_); refill_ = r > 0.0 ? std::clamp(r, kMaxAdjust, 0.4) : 0.0; if (!refill_) refill_on_ = false; }
    bool refilling() const { std::lock_guard<std::mutex> l(mu_); return refill_on_; }
    std::uint64_t refills() const { std::lock_guard<std::mutex> l(mu_); return refills_; }
    std::uint64_t into_quiet() const { std::lock_guard<std::mutex> l(mu_); return into_quiet_; }               // lates a span overtook
    std::uint64_t into_quiet_frames() const { std::lock_guard<std::mutex> l(mu_); return into_quiet_frames_; } // ... their silence before it
    std::uint64_t early_resumes() const { std::lock_guard<std::mutex> l(mu_); return early_resumes_; }
    // the game's sound is silent on purpose from here (a fast load's or a hidden save screen's muted span, its wait for
    // the renderer's race scene included: tools/native/fast_load.h AudioGate) until set_quiet(false) at the span's
    void set_quiet(bool on) { std::lock_guard<std::mutex> l(mu_); quiet_ = on; }
    // the slow side's reach (see the header) As before for r <= 0.2 at the default cap 0.2.
    void set_reach_low(double r, double gain_cap = 0.2) {
        std::lock_guard<std::mutex> l(mu_);
        reach_lo_ = std::clamp(r, kMaxAdjust, 0.4);
        gain_lo_ = std::clamp(std::min(reach_lo_, gain_cap), kMaxAdjust, 0.2);
    }
    double reach_low() const { std::lock_guard<std::mutex> l(mu_); return reach_lo_; }
    // The P + I control alone cannot hold a game at 0.68 of real time (the level would have to sit 0.32 / kp under the
    // target, below empty, and the slew takes seconds)
    void set_follow_prior(double prior, double fast_slew) {
        std::lock_guard<std::mutex> l(mu_);
        follow_prior_ = prior > 0.0 && prior < 1.0 ? prior : 0.0;
        follow_fast_slew_ = std::clamp(fast_slew, kFollowSlew, 0.05);
    }
    // AUDIO D2-b (B3NATIVE_AUDIO_FOLLOW_FIX bit 2): the follow's window reset when a starve ends (pull, above)
    void set_follow_refill_fix(bool on) { std::lock_guard<std::mutex> l(mu_); follow_refill_fix_ = on; }
    void set_follow(bool on) {
        std::lock_guard<std::mutex> l(mu_);
        if (on == follow_) return;
        follow_ = on;
        rate_ = -1.0;
        win_push_ = win_dev_ = 0.0;
        fast_to_ = 0.0;
        if (on && follow_prior_ > 0.0) {   // D2-a: the seed, and the fast way down to it
            rate_ = std::min(ratio_, follow_prior_);
            fast_to_ = rate_;
            ++follow_seeds_;
        }
    }
    double rate() const { std::lock_guard<std::mutex> l(mu_); return rate_; }
    std::uint64_t follow_seeds() const { std::lock_guard<std::mutex> l(mu_); return follow_seeds_; }                   // D2-a
    std::uint64_t follow_window_resets() const { std::lock_guard<std::mutex> l(mu_); return follow_window_resets_; }   // D2-b

    std::size_t level() const { std::lock_guard<std::mutex> l(mu_); return size_; }
    double ratio() const { std::lock_guard<std::mutex> l(mu_); return ratio_; }
    bool playing() const { std::lock_guard<std::mutex> l(mu_); return playing_; }
    std::uint64_t pushed() const { std::lock_guard<std::mutex> l(mu_); return pushed_; }
    std::uint64_t dropped() const { std::lock_guard<std::mutex> l(mu_); return dropped_; }       // frames dropped (crossfaded, or past the capacity)
    std::uint64_t padded() const { std::lock_guard<std::mutex> l(mu_); return padded_; }         // frames of silence given while starving (after the start)
    std::uint64_t underruns() const { std::lock_guard<std::mutex> l(mu_); return underruns_; }   // times the queue ran dry while playing (the game late)
    std::uint64_t quiet_underruns() const { std::lock_guard<std::mutex> l(mu_); return quiet_underruns_; }   // ... in a silent span
    std::uint64_t quiet_padded() const { std::lock_guard<std::mutex> l(mu_); return quiet_padded_; }         // ... its frames of silence
    std::uint64_t drops() const { std::lock_guard<std::mutex> l(mu_); return drops_; }           // times frames were dropped down to the target
    void reset() {
        std::lock_guard<std::mutex> l(mu_);
        head_ = size_ = 0;
        since_push_ = 0;
        playing_ = started_ = false;
        starve_quiet_ = false;
        starving_ = pushed_in_starve_ = false;
        cur_pad_ = cur_gap_ = cur_refill_ = cur_quiet_ = 0;
        quiet_at_starve_ = false;
        fade_in_ = kFade;
        ratio_ = 1.0;
        ema_ = -1.0;
        integ_ = 0.0;
    }

private:
    static void scale(std::int16_t* s, double g) {
        s[0] = std::int16_t(double(s[0]) * g);
        s[1] = std::int16_t(double(s[1]) * g);
    }
    // the oldest `n` frames into `out` (a pending fade in applied)
    void take(std::int16_t* out, std::size_t n) {
        for (std::size_t k = 0; k < n; ++k) {
            const std::size_t i = (head_ + k) % kCapacity;
            out[2 * k] = buf_[2 * i];
            out[2 * k + 1] = buf_[2 * i + 1];
            if (fade_in_ < kFade) {
                scale(out + 2 * k, double(fade_in_ + 1) / double(kFade + 1));
                ++fade_in_;
            }
        }
        head_ = (head_ + n) % kCapacity;
        size_ -= n;
    }
    // drop the oldest frames down to `keep`, crossfading from what was next into what now comes next
    void drop_to(std::size_t keep) {
        if (size_ <= keep) return;
        const std::size_t d = size_ - keep;
        if (d < kFade || !playing_) {   // (filling: nothing playing to cross from)
            head_ = (head_ + d) % kCapacity;
            size_ -= d;
            dropped_ += d;
            ++drops_;
            return;
        }
        const std::size_t f = std::min(kFade, keep);
        for (std::size_t k = 0; k < f; ++k) {
            const std::size_t a = (head_ + k) % kCapacity, b = (head_ + d + k) % kCapacity;
            const double w = double(k + 1) / double(f + 1);
            buf_[2 * b] = std::int16_t(double(buf_[2 * a]) * (1.0 - w) + double(buf_[2 * b]) * w);
            buf_[2 * b + 1] = std::int16_t(double(buf_[2 * a + 1]) * (1.0 - w) + double(buf_[2 * b + 1]) * w);
        }
        head_ = (head_ + d) % kCapacity;
        size_ -= d;
        dropped_ += d;
        ++drops_;
    }
    // the rate: the level (smoothed, right after a push) against the target, P + I, slew-limited
    void control(std::size_t n) {
        if (!playing_) return;
        ema_ = ema_ < 0.0 ? double(size_) : ema_ + (double(size_) - ema_) * kSmooth;
        const double err = (ema_ - double(target_)) / 48000.0;   // seconds; positive: too much queued, read faster
        const double dt = double(n) / 48000.0;
        // the integral learns the steady drift only near the target (a burst or a stall is the P term's: no wind-up)
        if (err > -kIntegrateWithin && err < kIntegrateWithin) integ_ = std::clamp(integ_ + kI * err * dt, -kMaxAdjust, kMaxAdjust);
        // under the target the slow side reaches reach_lo_ (P and slew scaled with it)
        if (refill_on_ && size_ >= target_ && ratio_ >= 1.0 - reach_lo_) refill_on_ = false;
        const double reach_lo = refill_on_ ? std::max(reach_lo_, refill_) : reach_lo_;
        const double gain_lo = refill_on_ ? std::max(gain_lo_, std::clamp(std::min(refill_, 0.06), kMaxAdjust, 0.2)) : gain_lo_;
        const double scale = gain_lo / kMaxAdjust;
        const double kp = err < 0.0 ? kP * scale : kP;
        const double ff = follow_ && rate_ > 0.0 ? rate_ - 1.0 : 0.0;
        const double want = 1.0 + std::clamp(ff + kp * err + integ_, -reach_lo, kMaxAdjust);
        const double slew = follow_ ? kFollowSlew : (want < 1.0 - kMaxAdjust || ratio_ < 1.0 - kMaxAdjust) ? kSlew * scale : kSlew;
        // AUDIO D2-a: down to the follow's seed at up to follow_fast_slew_ a push (only down, never past the aim or the
        // seed); over once the ratio is at the seed or the aim is no longer below the ratio
        if (follow_ && fast_to_ > 0.0) {
            if (ratio_ <= fast_to_ || want >= ratio_) fast_to_ = 0.0;
            else {
                ratio_ = std::max(ratio_ - follow_fast_slew_, std::max(want, fast_to_));
                if (ratio_ <= fast_to_) fast_to_ = 0.0;
                return;
            }
        }
        ratio_ += std::clamp(want - ratio_, -slew, slew);
    }

    mutable std::mutex mu_;
    std::vector<std::int16_t> buf_;
    std::size_t head_ = 0, size_ = 0;
    std::size_t target_, band_;
    bool playing_ = false, started_ = false;
    std::size_t fade_in_ = kFade;   // < kFade: fading in
    double ratio_ = 1.0, ema_ = -1.0, integ_ = 0.0;
    double reach_lo_ = kMaxAdjust;
    bool follow_ = false;
    double rate_ = -1.0, win_push_ = 0.0, win_dev_ = 0.0;
    double gain_lo_ = kMaxAdjust;    // the reach the P gain and the slew scale by (reach_lo_ unless capped)
    std::uint64_t pushed_ = 0, dropped_ = 0, padded_ = 0, underruns_ = 0, drops_ = 0;
    std::uint64_t quiet_padded_ = 0, quiet_underruns_ = 0;   // loadaudio
    bool quiet_ = false, starve_quiet_ = false;
    std::size_t since_push_ = 0;   // frames pulled since the last push
    // the starve under way (after the start) and its figures; the last one ended; the switches' state
    bool starving_ = false, pushed_in_starve_ = false, quiet_span_ = false, quiet_at_starve_ = false;
    std::uint64_t cur_pad_ = 0, cur_gap_ = 0, cur_refill_ = 0, cur_quiet_ = 0, starve_seq_ = 0, starve_into_ = 0;
    std::uint64_t into_quiet_ = 0, into_quiet_frames_ = 0, early_resumes_ = 0;
    std::size_t resume_ = 0;
    Starve last_;
    double refill_ = 0.0;
    bool refill_on_ = false;
    std::uint64_t refills_ = 0;
    // AUDIO D2 (B3NATIVE_AUDIO_FOLLOW_FIX)
    double follow_prior_ = 0.0, follow_fast_slew_ = kFollowSlew, fast_to_ = 0.0;
    bool follow_refill_fix_ = false;
    std::uint64_t follow_seeds_ = 0, follow_window_resets_ = 0;
};

}  // namespace b3native

#endif
