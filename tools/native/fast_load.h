// fast_load.h -- PC SETTINGS > GAME > STARTING AND LOADING > FAST LOADING: native_play stops pacing the guest to real
// time while the game shows its loading screen, so a load takes as long as this PC needs
//   - the loading screen's own animations (the LOADING strip, the car icons, the bar) run as fast as the load does
//   - the load's sound (the game mixes on virtual time, 800 frames per VBlank) would arrive faster than the device
// 0x01E90430) is CB3LoadingScreenPage D_01E9583C. The game tests exactly this itself: CB3MenuPageManager::Update
// (0x30D7C0, src/nonmatching/Update__18CB3MenuPageManagerFv.cpp: the controller-removed check skips the loading page)
// and SetMenuPage (0x30D5C0, B3MenuPageManager_0030D5C0.cpp: leaving the loading page releases it, phase 6).
#ifndef B3NATIVE_FAST_LOAD_H
#define B3NATIVE_FAST_LOAD_H

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace b3native {

constexpr std::uint32_t kMenuCurrentPage = 0x01E90430u;     // [C] CB3MenuPageManager D_01E90240 +0x1F0 (field_1F0)
constexpr std::uint32_t kLoadingScreenPage = 0x01E9583Cu;   // [C] the CB3LoadingScreenPage object (vtable 0x4DE460)
constexpr std::uint32_t kLoadingKind = 0x01E900B0u;         // [C] D_01E900B0: the page's look (above)
constexpr int kQuietPeak = 512;                              // a VBlank's mix below this (-36 dBFS) is quiet
constexpr std::uint64_t kMaxTail = 30;                       // VBlanks of a load paced at most, for its sound's tail

// The loading screen is up: the page manager's current page word (guest RAM at kMenuCurrentPage).
inline bool loading_page_up(std::uint32_t current_page) { return (current_page & 0x01FFFFFFu) == kLoadingScreenPage; }

// The per-VBlank decision. step() once per VBlank with the setting, the detector and whether the last VBlank's mix was
// quiet
class FastLoad {
public:
    struct Step {
        bool fast = false;    // this VBlank is not paced
        bool began = false;   // the first fast VBlank of a span
        bool ended = false;   // the first paced VBlank after a span (re-anchor here, then pace from the next one)
    };
    // `enabled`: FAST LOADING on and the run paced; `loading`: loading_page_up() this VBlank; `quiet`: the mix's peak
    // of the VBlank before was below kQuietPeak.
    Step step(bool enabled, bool loading, bool quiet = true) {
        Step s;
        if (!loading) tail_ = 0;
        else if (!fast_) ++tail_;
        s.fast = enabled && loading && (fast_ || quiet || tail_ > kMaxTail);
        s.began = s.fast && !fast_;
        s.ended = !s.fast && fast_;
        if (s.began) { ++spans_; span_vblanks_ = 0; }
        if (s.fast) { ++vblanks_; ++span_vblanks_; }
        fast_ = s.fast;
        return s;
    }
    bool fast() const { return fast_; }
    std::uint64_t spans() const { return spans_; }
    std::uint64_t vblanks() const { return vblanks_; }              // fast VBlanks over the run
    std::uint64_t span_vblanks() const { return span_vblanks_; }    // of the current / last span

private:
    bool fast_ = false;
    std::uint64_t tail_ = 0;   // paced VBlanks of the current load so far
    std::uint64_t spans_ = 0, vblanks_ = 0, span_vblanks_ = 0;
};

// the renderer builds the race's route from the STATIC.DAT header the game reads during the load (~160 ticks before the
// race; src/b3replay/live.cpp LiveScene::preload).
constexpr int kSceneHoldMaxMs = 3000;
inline int scene_hold_ms(double paced_s, double spent_s) {
    const double ms = (paced_s - spent_s) * 1000.0;
    return ms <= 0 ? 0 : ms >= kSceneHoldMaxMs ? kSceneHoldMaxMs : int(ms);
}

// native_play's VBlank pacer (play1's rule, moved here so that it can be tested with a fake clock): VBlank n of the
// paced stretch is due at base + n periods; a host more than 250 ms behind resyncs (counted) instead of bursting.
inline std::atomic<std::int64_t> g_pacer_deadline_ns{0};
struct Pacer {
    static constexpr std::int64_t kNow = std::numeric_limits<std::int64_t>::min();
    std::int64_t period = 16683350;   // 1 / 59.94 Hz
    std::int64_t base = 0;
    std::uint64_t paced = 0, resyncs = 0;
    std::int64_t deadline = 0;        // the last paced VBlank's deadline (0: unpaced), as published
    // VBlanks of slack a re-anchor leaves (native_play sets it per VBlank: 1 in the front end with B3NATIVE_FE_PACE)
    std::int64_t slack = 0;
    // native_play's B3NATIVE_PACE_RESYNC_MS, set for race VBlanks only: how far behind its due time a VBlank re-anchors
    // instead of catching up.
    std::int64_t resync_ns = 250000000;
    std::uint64_t soft_resyncs = 0;
    // `waiting`: --pace-from not reached yet (unpaced); `first`: --pace-from's first paced VBlank (base = now)
    std::int64_t vblank(std::int64_t now, bool waiting, bool first, const FastLoad::Step& fl) {
        on = false;
        behind = 0;
        if (fl.fast || waiting) { sched_ = 0; publish(0); return kNow; }
        on = true;
        if (fl.ended) { ++paced; base = now - period * std::int64_t(paced); sched_ = now; publish(now); return kNow; }
        if (first) { base = now; ++paced; sched_ = now; publish(now); return kNow; }
        ++paced;
        const std::int64_t due = base + period * std::int64_t(paced);
        sched_ = due;
        if (now < due) { publish(due); return due; }
        behind = now - due;
        if (behind > resync_ns) {
            base = now - period * std::int64_t(paced + slack);
            if (behind > 250000000) ++resyncs;
            else ++soft_resyncs;
            sched_ = now;
            publish(now);
            return kNow;
        }
        publish(due);   // late: the deadline it missed (the stamp clamps it, gameview_native.cpp)
        return kNow;
    }
    // A hold (the window lost the focus): the game goes on as if no time had passed.
    void hold_ended(std::int64_t now) { base = now - period * std::int64_t(paced); }
    // this VBlank's place on the schedule (its due time; 0: not paced: a fast load).
    std::int64_t stamp_ns() const { return on ? sched_ : 0; }
    bool on = false;   // the last vblank() was paced
    // how late the last vblank() started against its due time (0: on time, not paced, re-anchored), ns
    std::int64_t behind = 0;
    bool late() const { return behind > period; }
private:
    void publish(std::int64_t d) {
        deadline = d;
        g_pacer_deadline_ns.store(d, std::memory_order_relaxed);
    }
    std::int64_t sched_ = 0;   // stamp_ns
};

// native_play's wait for an offscreen shot runner's full hold (b3r_feed_full / b3r_feed_hold).
struct FeedWait {
    static constexpr std::int64_t kLimitNs = 120000000000;   // 120 s without the hold moving
    static constexpr unsigned kNone = 0xFFFFFFFFu;
    unsigned gave_up = kNone;   // the hold a wait ran out on
    // Whether to wait now: the hold is full, and not the one a wait gave up on
    bool should_wait(bool full, unsigned hold) {
        if (hold != gave_up) gave_up = kNone;   // (the hold moved on: waiting is allowed again)
        return full && (gave_up == kNone || hold != gave_up);
    }
    // A wait ended because it ran out on `hold`
    void ran_out(unsigned hold) { gave_up = hold; }
};

// the game behind real time. On a slow CPU the game's own work in a race can take longer than a VBlank; the pacer then
// lets it fall behind (and resyncs past 250 ms: slow motion).
struct BehindWatch {
    static constexpr std::int64_t kLate = 2 * 16683350;      // a VBlank more than two VBlanks late
    static constexpr int kLateCount = 3;
    static constexpr std::uint64_t kLateWindow = 60;         // 1 s
    static constexpr std::uint64_t kResyncWindow = 300;      // 5 s
    static constexpr std::int64_t kOnTime = 16683350 / 2;
    static constexpr std::uint64_t kRetrigger = 600;         // 10 s
    static constexpr std::uint64_t kDecay = 7200;            // 2 minutes
    static constexpr std::uint64_t kForever = ~std::uint64_t(0);
    static constexpr std::uint64_t kHolds[4] = {180, 600, 1800, kForever};   // 3 s, 10 s, 30 s, the rest of the race
    bool behind = false;
    int level = 0;                    // index into kHolds
    std::uint64_t on_time = 0, released_at = 0, triggered_at = 0;
    std::int64_t prev_late = 0;       // the last step's lateness (a new delay is later than it)
    bool released = false;            // released at least once since the last reset
    std::uint64_t late_at[kLateCount]{}, resync_at[2]{};
    int late_n = 0, resync_n = 0;     // how many of each are recorded (at most the array's size)
    std::uint64_t resyncs_seen = 0;
    std::uint64_t hold() const { return kHolds[level]; }
    // a paced VBlank `v` (`late`: Pacer::behind, `resyncs`: Pacer::resyncs); true when `behind` changed
    bool step(std::uint64_t v, std::int64_t late, std::uint64_t resyncs) {
        const bool resynced = resyncs != resyncs_seen;
        resyncs_seen = resyncs;
        if (late > kLate && late > prev_late) push(late_at, late_n, v);   // a new delay
        prev_late = late;
        if (resynced) push(resync_at, resync_n, v);
        if (!behind) {
            if (level > 0 && level < 3 && v - triggered_at >= kDecay) {   // two minutes without a trigger: one step back
                --level;
                triggered_at = v;
            }
            const bool lates = late_n == kLateCount && v - late_at[0] <= kLateWindow;
            const bool resyncs2 = resync_n == 2 && v - resync_at[0] <= kResyncWindow;
            if (!lates && !resyncs2) return false;
            if (released && v - released_at <= kRetrigger && level < 3) ++level;
            behind = true;
            on_time = 0;
            triggered_at = v;
            return true;
        }
        on_time = late < kOnTime && !resynced ? on_time + 1 : 0;
        if (hold() == kForever || on_time < hold()) return false;
        behind = false;
        released = true;
        released_at = v;
        on_time = 0;
        late_n = resync_n = 0;
        return true;
    }
    // a new race (a loading screen gone): from the first hold again; true when it was behind (released now)
    bool reset() {
        const bool was = behind;
        const std::uint64_t seen = resyncs_seen;
        *this = BehindWatch{};
        resyncs_seen = seen;
        return was;
    }

private:
    template <std::size_t N>
    static void push(std::uint64_t (&a)[N], int& n, std::uint64_t v) {   // the newest N, oldest first
        if (n < int(N)) { a[n++] = v; return; }
        for (std::size_t k = 1; k < N; ++k) a[k - 1] = a[k];
        a[N - 1] = v;
    }
};

// The sound of a fast load: muted. One VBlank's frames (s16 stereo) at a time; set_muted() per VBlank.
class AudioGate {
public:
    void set_muted(bool m) {
        if (m == muted_) return;
        muted_ = m;
        edge_ = true;
    }
    bool muted() const { return muted_; }
    std::uint64_t dropped() const { return dropped_; }
    const std::int16_t* apply(const std::int16_t* lr, std::size_t n) {
        if (!edge_ && !muted_) return lr;
        if (!edge_) { dropped_ += n; return nullptr; }
        edge_ = false;   // the VBlank of a change: a linear ramp over its frames (out when muting, in when not)
        buf_.assign(lr, lr + 2 * n);
        for (std::size_t k = 0; k < n; ++k) {
            const double t = n > 1 ? double(k) / double(n - 1) : 1.0;
            const double g = muted_ ? 1.0 - t : t;
            buf_[2 * k] = std::int16_t(double(buf_[2 * k]) * g);
            buf_[2 * k + 1] = std::int16_t(double(buf_[2 * k + 1]) * g);
        }
        return buf_.data();
    }

private:
    bool muted_ = false, edge_ = false;
    std::uint64_t dropped_ = 0;
    std::vector<std::int16_t> buf_;
};

}  // namespace b3native

#endif
