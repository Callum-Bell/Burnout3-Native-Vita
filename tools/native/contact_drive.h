// contact_drive.h -- CONTACT-FPS (2026-12-19): B3NATIVE_CONTACT_DRIVE=1, a closed-loop test driver for contact-heavy
// benchmarks (owner: "your averages are higher than mine because you don't interact with the AI"). Default off; a
// measuring tool only (it presses the window pad's keys, like --keys; the game is not touched).
//   While the player's race car is racing (CB3Score state +0x133C == 2, the world not paused) it holds accelerate
//   (Z = Cross) and steers (A / D) toward the nearest rival race car or live traffic vehicle ahead (within +-75 deg and
//   B3NATIVE_CONTACT_DRIVE_RANGE m, default 90; rivals preferred within 60 m), so it rams them repeatedly; every
//   B3NATIVE_CONTACT_DRIVE_WALL VBlanks (default 600) it swerves hard to one side for 40 VBlanks (alternating) to hit the
//   side walls / props at speed; when the car is under 3 m/s for 40 VBlanks outside a crash it reverses (S = Square,
//   accelerate released) for 60 VBlanks, steering the other way, then goes on (never pinned against a barrier).
//   The steering's sense (which key turns the heading which way) is learnt from the heading's turn while a key is held.
//   Rivals are chased to 250 m (+-45 deg past the range). Boost (Left Shift = R1) is held above 8 m/s outside crashes.
//   Reads (gWorld 0x522660, race_probe.h's addresses): the car list +0x12AD28, car i's position +0x30, crashing +0x18EA,
//   health +0x16B4; the physics list +0x3C98C (+0xBC speed m/s); traffic +0x4DE0 + 0x127D0, 254 x 0x180 (+0x174 flags:
//   1 live, 4 crashing; +0xA0 position).
//   Lines "contact_drive: VBlank N: ..." every 600 race VBlanks: speed avg / min, slow VBlanks, recoveries, the steering
//   sense, targets (rival / traffic VBlanks), closes (< 6 m) on rivals / traffic, the player's crashes, rival crash
//   starts, rival damage steps, traffic crashing (max at once).
#ifndef B3NATIVE_CONTACT_DRIVE_H
#define B3NATIVE_CONTACT_DRIVE_H

#include "b3host/call.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

namespace b3native {

class ContactDrive {
public:
    struct Key { int scancode; int down; };
    static constexpr b3host::gaddr kWorld = 0x00522660u;
    static constexpr b3host::gaddr kCarCount = kWorld + 0x12AD1Cu, kCarList = kWorld + 0x12AD28u, kCar0 = kWorld + 0x12AD50u;
    static constexpr b3host::gaddr kPhysList = kWorld + 0x3C98Cu, kTraffic = kWorld + 0x4DE0u + 0x127D0u;
    static constexpr unsigned kTrafficN = 254;
    static constexpr std::uint32_t kTrafficSize = 0x180u;
    // SDL scancodes (src/native/input_keys.cpp default_key_map): Z Cross, S Square (brake / reverse while driving),
    // A / D steer, Left Shift R1 (boost)
    static constexpr int kAccel = 29, kBrake = 22, kLeft = 4, kRight = 7, kBoost = 225;

    static std::unique_ptr<ContactDrive> from_env() {
        const char* e = std::getenv("B3NATIVE_CONTACT_DRIVE");
        if (!e || *e != '1') return nullptr;
        auto d = std::make_unique<ContactDrive>();
        if (const char* r = std::getenv("B3NATIVE_CONTACT_DRIVE_RANGE"); r && *r) d->range_ = float(std::atof(r));
        if (const char* w = std::getenv("B3NATIVE_CONTACT_DRIVE_WALL"); w && *w) d->wall_every_ = std::atoi(w);
        std::printf("contact_drive: on (B3NATIVE_CONTACT_DRIVE 1): rams the nearest rival / traffic within %.0f m ahead, a side-wall "
                    "swerve every %d race VBlanks, reverses out after 40 VBlanks under 3 m/s (keys only; measuring)\n",
                    double(range_of(*d)), d->wall_every_);
        std::fflush(stdout);
        return d;
    }

    std::vector<Key> step(std::uint64_t v) {
        std::vector<Key> out;
        const std::uint32_t ncars = u32(kCarCount);
        const bool race = ncars >= 1 && ncars <= 6 && u32(kCarList) == kCar0;
        const bool paused = race && (b3host::load<std::uint8_t>(kWorld + 0x1437F0u) != 0 || b3host::load<std::uint8_t>(kWorld + 0x1437F1u) != 0);
        const bool racing = race && !paused && b3host::load<std::int32_t>(kCar0 + 0x133Cu) == 2;
        if (!racing) {
            if (active_) release_all(out);
            active_ = false;
            return out;
        }
        if (!active_) {   // the race (again): accelerate held by us from here
            active_ = true;
            have_prev_ = false;
            set(out, kAccel, true);
        }
        ++race_vb_;
        const V p = pos(kCar0);
        const b3host::gaddr ph0 = u32(kPhysList);
        const float speed = b3host::host_pointer(ph0, 0xC0) ? f32(ph0 + 0xBCu) : 0.0f;
        const bool crashing = b3host::load<std::uint8_t>(kCar0 + 0x18EAu) != 0;
        // heading from the travelled path (0.4 m at least)
        if (!have_prev_) { prev_ = p; have_prev_ = true; }
        const float dx = p.x - prev_.x, dz = p.z - prev_.z, dd = std::sqrt(dx * dx + dz * dz);
        if (dd > 0.4f && dd < 30.0f) {
            const float hx = dx / dd, hz = dz / dd;
            if (have_head_) {   // learn the steering sense: the heading's turn while a key has been held 8+ VBlanks
                const float turn = hx_ * hz - hz_ * hx;   // + = counter-clockwise (x toward z)
                if (steer_ != 0 && steer_held_ >= 8 && speed > 8.0f && !crashing && std::fabs(turn) > 0.002f) {
                    sense_acc_ += (steer_ > 0 ? 1.0f : -1.0f) * (turn > 0 ? 1.0f : -1.0f);
                    ++sense_n_;
                }
            }
            hx_ = hx; hz_ = hz; have_head_ = true;
            prev_ = p;
        } else if (dd >= 30.0f) {
            prev_ = p;   // a reset onto the track
        }
        // the right key turns the heading counter-clockwise when sense_ > 0
        const float sense = sense_n_ >= 12 ? (sense_acc_ >= 0 ? 1.0f : -1.0f) : 1.0f;
        // stats
        sp_sum_ += speed; ++sp_n_;
        sp_min_ = std::min(sp_min_, speed);
        if (speed < 3.0f) ++slow_vb_;
        if (crashing && !was_crashing_) ++player_crashes_;
        was_crashing_ = crashing;
        for (std::uint32_t i = 1; i < ncars && i < 6; ++i) {
            const b3host::gaddr c = u32(kCarList + 4u * i);
            if (!b3host::host_pointer(c, 0x27D0u)) continue;
            const bool cr = b3host::load<std::uint8_t>(c + 0x18EAu) != 0;
            if (cr && !rival_cr_[i]) ++rival_crashes_;
            rival_cr_[i] = cr;
            const float h = f32(c + 0x16B4u);
            if (rival_h_[i] != 0.0f && h != rival_h_[i]) ++rival_damage_;
            rival_h_[i] = h;
        }
        unsigned tcrash = 0;
        // the target
        float best = 1e9f, bangle = 0.0f;
        int bkind = 0;
        bool near_r = false, near_t = false;
        auto consider = [&](const V& q, int kind) {
            const float qx = q.x - p.x, qz = q.z - p.z, d = std::sqrt(qx * qx + qz * qz);
            if (d < 6.0f) (kind == 1 ? near_r : near_t) = true;
            if (!have_head_ || d < 1.0f || d > (kind == 1 ? 250.0f : range_)) return;
            const float fwd = (qx * hx_ + qz * hz_) / d, side = (hx_ * qz - hz_ * qx) / d;   // side + = counter-clockwise
            const float ang = std::atan2(side, fwd);
            if (std::fabs(ang) > (kind == 1 && d > range_ ? 0.79f : 1.31f)) return;   // +-75 deg (rivals past the range: +-45)
            const float score = kind == 1 ? d * 0.4f : d;
            if (score < best) { best = score; bangle = ang; bkind = kind; }
        };
        for (std::uint32_t i = 1; i < ncars && i < 6; ++i) {
            const b3host::gaddr c = u32(kCarList + 4u * i);
            if (b3host::host_pointer(c, 0x27D0u)) consider(pos(c), 1);
        }
        for (unsigned k = 0; k < kTrafficN; ++k) {
            const b3host::gaddr t = kTraffic + kTrafficSize * k;
            const std::uint8_t fl = b3host::load<std::uint8_t>(t + 0x174);
            if (!(fl & 1)) continue;
            if (fl & 4) ++tcrash;
            consider({f32(t + 0xA0), f32(t + 0xA4), f32(t + 0xA8)}, 2);
        }
        tcrash_max_ = std::max(tcrash_max_, tcrash);
        if (near_r && !was_near_r_) ++closes_r_;
        if (near_t && !was_near_t_) ++closes_t_;
        was_near_r_ = near_r; was_near_t_ = near_t;
        if (bkind == 1) ++tgt_r_; else if (bkind == 2) ++tgt_t_;
        // the mode
        int want_steer = 0;   // +1 right key, -1 left key
        bool want_accel = true, want_brake = false, want_boost = false;
        if (recover_left_ > 0) {
            --recover_left_;
            want_accel = false;
            want_brake = true;
            want_steer = recover_dir_;
            if (recover_left_ == 0) slow_run_ = 0;
        } else if (!crashing && speed < 3.0f && ++slow_run_ >= 40) {
            ++recoveries_;
            recover_left_ = 60;
            recover_dir_ = last_dir_ != 0 ? -last_dir_ : (recoveries_ & 1 ? 1 : -1);
            want_accel = false;
            want_brake = true;
            want_steer = recover_dir_;
        } else {
            if (speed >= 3.0f || crashing) slow_run_ = 0;
            const int phase = int(race_vb_ % std::uint64_t(wall_every_ > 0 ? wall_every_ : 600));
            if (wall_every_ > 0 && phase < 40 && race_vb_ > 300) {   // the side-wall swerve
                want_steer = wall_side_;
                if (phase == 39) wall_side_ = -wall_side_;
                ++wall_vb_;
            } else if (bkind != 0 && !crashing) {
                const float a = bangle * sense;   // > 0: the target is on the right key's side
                if (std::fabs(bangle) > 0.05f) want_steer = a > 0 ? 1 : -1;
            }
            want_boost = speed > 8.0f;   // boost held whenever it is there (keeps up with the rivals)
        }
        if (crashing) { want_steer = 0; want_boost = false; }
        if (want_steer != 0) last_dir_ = want_steer;
        set(out, kAccel, want_accel);
        set(out, kBrake, want_brake);
        set(out, kBoost, want_boost);
        set(out, kRight, want_steer > 0);
        set(out, kLeft, want_steer < 0);
        if (want_steer != 0 && want_steer == steer_) ++steer_held_;
        else steer_held_ = 0;
        steer_ = want_steer;
        if (race_vb_ % 600 == 0) {
            std::printf("contact_drive: VBlank %llu: race VBlanks %llu, speed avg %.1f min %.1f m/s, slow (<3 m/s) %u VBlanks, recoveries %u, "
                        "sense %+.0f (%u), targets rival %u / traffic %u VBlanks, wall swerve %u VBlanks, closes (<6 m) rival %u / "
                        "traffic %u, player crashes %u, rival crash starts %u, rival damage steps %u, traffic crashing max %u\n",
                        static_cast<unsigned long long>(v), static_cast<unsigned long long>(race_vb_), double(sp_n_ ? sp_sum_ / float(sp_n_) : 0.0f),
                        double(sp_min_ > 1e8f ? 0.0f : sp_min_), slow_vb_, recoveries_, double(sense), sense_n_, tgt_r_, tgt_t_, wall_vb_,
                        closes_r_, closes_t_, player_crashes_, rival_crashes_, rival_damage_, tcrash_max_);
            std::fflush(stdout);
            sp_sum_ = 0; sp_n_ = 0; sp_min_ = 1e9f; slow_vb_ = 0; tgt_r_ = tgt_t_ = 0; wall_vb_ = 0; tcrash_max_ = 0;
        }
        return out;
    }

private:
    struct V { float x = 0, y = 0, z = 0; };
    static float range_of(const ContactDrive& d) { return d.range_; }
    static std::uint32_t u32(b3host::gaddr a) { return b3host::load<std::uint32_t>(a) & 0x01FFFFFFu; }
    static float f32(b3host::gaddr a) { return b3host::load<float>(a); }
    static V pos(b3host::gaddr c) { return {f32(c + 0x30u), f32(c + 0x34u), f32(c + 0x38u)}; }
    void set(std::vector<Key>& out, int sc, bool down) {
        bool& s = sc == kAccel ? k_accel_ : sc == kBrake ? k_brake_ : sc == kBoost ? k_boost_ : sc == kRight ? k_right_ : k_left_;
        if (s == down) return;
        s = down;
        out.push_back({sc, down ? 1 : 0});
    }
    void release_all(std::vector<Key>& out) {
        // accelerate stays as the key script left it (held): only our own keys up
        for (int sc : {kBrake, kBoost, kRight, kLeft}) set(out, sc, false);
        steer_ = 0;
        steer_held_ = 0;
        recover_left_ = 0;
        slow_run_ = 0;
    }

    float range_ = 90.0f;
    int wall_every_ = 600;
    bool active_ = false, have_prev_ = false, have_head_ = false;
    bool k_accel_ = true, k_brake_ = false, k_boost_ = false, k_right_ = false, k_left_ = false;   // Z held by the key script
    V prev_;
    float hx_ = 0, hz_ = 1;
    float sense_acc_ = 0;
    unsigned sense_n_ = 0;
    int steer_ = 0, steer_held_ = 0, last_dir_ = 0, wall_side_ = 1;
    int slow_run_ = 0, recover_left_ = 0, recover_dir_ = 1;
    std::uint64_t race_vb_ = 0;
    // stats
    float sp_sum_ = 0, sp_min_ = 1e9f;
    unsigned sp_n_ = 0, slow_vb_ = 0, recoveries_ = 0, tgt_r_ = 0, tgt_t_ = 0, wall_vb_ = 0, closes_r_ = 0, closes_t_ = 0;
    unsigned player_crashes_ = 0, rival_crashes_ = 0, rival_damage_ = 0, tcrash_max_ = 0;
    bool was_crashing_ = false, was_near_r_ = false, was_near_t_ = false;
    bool rival_cr_[6] = {};
    float rival_h_[6] = {};
};

}  // namespace b3native

#endif
