// car_jerk.h -- RACER-TWITCH. LOG ONLY: B3NATIVE_CAR_JERK=1 (default 0: no hook) -- after each game step, every car's
// position the game already holds, and per class the size of its second difference over the step's dt
//   a_i = |(p[i+1] - p[i]) / dt[i+1] - (p[i] - p[i-1]) / dt[i]| / ((dt[i] + dt[i+1]) / 2) (m/s^2)
//   Classes: the player (race car 0 / CB3RaceCar field_1914 0), AI racers (the other race cars), traffic (the world's
//   CB3TrafficVehicle array, active ones). Positions as race_probe.h reads them: race car +0x30 (the matrix row 3), a
//   traffic vehicle +0xA0 (bit 0 of +0x174 active).
//   Where: a port hook on CB3OnePlayerStage::Update 0x135180 (the race's step: once a step, as race_probe.h), after the
//   step; dt is the world timer's per-tick dt 0x52267C (k x the tick). Paused steps, a step with dt <= 0 and the
//   front end are left out. A car's history restarts when it leaves the list / goes inactive
//   50 m in a step (a reset to the track or a new traffic vehicle in the slot): no sample spans it.
//   Cost: at most 6 + 254 reads of a flag and 3 floats a step, a float pushed per active car (bounded per window), a
//   sort of each window's samples once per 300 VBlanks: cheap enough to leave on in plan items.
//   guest, charges nothing and calls nothing: the run is the run without it.
//   - in physics: CB3AICarPhysics +0x1550
//     object is the world's list +0x3C98C + 0x30 i (race_probe.h), checked against its car (+0x13F4 = the car); +0x1551
//   - ResetOnTrack
#ifndef B3NATIVE_CAR_JERK_H
#define B3NATIVE_CAR_JERK_H

#include "b3host/call.h"
#include "hook_table.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace b3native {

class CarJerk {
public:
    static constexpr b3host::gaddr kUpdate = 0x00135180u;   // CB3OnePlayerStage::Update (race_probe.h)
    static constexpr b3host::gaddr kResetOnTrack = 0x001BFE80u;   // CB3RaceCarPhysics::ResetOnTrack(bool, CB3RaceCarPhysics*)
    static constexpr b3host::gaddr kWorld = 0x00522660u;
    static constexpr b3host::gaddr kDt = kWorld + 0x1Cu;     // 0x52267C, the world timer's per-tick dt
    static constexpr b3host::gaddr kCarCount = kWorld + 0x12AD1Cu, kCarList = kWorld + 0x12AD28u;
    static constexpr b3host::gaddr kCar0 = kWorld + 0x12AD50u;
    static constexpr b3host::gaddr kPhysList = kWorld + 0x3C98Cu;   // car i's CB3RaceCarPhysics* at + 0x30 i (race_probe.h)
    static constexpr std::uint32_t kCarSize = 0x27D0u;
    static constexpr std::uint32_t kPhysBytes = 0x1570u;   // through +0x1568 (CB3AICarPhysics' last field read here)
    static constexpr b3host::gaddr kTraffic = kWorld + 0x4DE0u + 0x127D0u;
    static constexpr unsigned kTrafficN = 254;
    static constexpr std::uint32_t kTrafficSize = 0x180u;
    static constexpr unsigned kCars = 6;
    static constexpr std::size_t kMaxSamples = 200000;   // per class and window
    enum Class { kAi = 0, kPlayer = 1, kTrafficClass = 2, kClasses = 3 };
    // mode 2's classes
    enum Class2 { kNear = 0, kPhys = 1, kKin = 2, kSwitch = 3, kPlayer2 = 4, kClasses2 = 5 };

    static int mode() {
        const char* e = std::getenv("B3NATIVE_CAR_JERK");
        return e && (*e == '1' || *e == '2') && !e[1] ? *e - '0' : 0;
    }
    static bool requested() { return mode() > 0; }

    bool install(HookTable& hooks) {
        if (!hooks.has_row(kUpdate)) {
            std::fprintf(stderr, "CAR-JERK: 0x%08X has no native row: off\n", unsigned(kUpdate));
            return false;
        }
        std::vector<Hook> set = {{kUpdate, HookLayer::kPort, &on_update, &next_}};
        std::string error;
        if (!hooks.install("port:car_jerk", set, &error)) {
            std::fprintf(stderr, "CAR-JERK: %s: off\n", error.c_str());
            return false;
        }
        instance() = this;
        mode2_ = mode() == 2;
        std::printf("CAR-JERK (B3NATIVE_CAR_JERK=%d, log only): per game step the cars' second difference over dt, p50 / p99 / max per "
                    "class (AI racers / the player / traffic) every 300 VBlanks\n", mode2_ ? 2 : 1);
        if (mode2_) {
            const char* hz = std::getenv("B3NATIVE_STEP_HZ");
            base_hz_ = hz && std::strcmp(hz, "30") == 0 ? 30 : 60;
            bool reset_hook = false;
            if (hooks.has_row(kResetOnTrack)) {
                std::vector<Hook> rs = {{kResetOnTrack, HookLayer::kPort, &on_reset, &next_reset_}};
                std::string err2;
                reset_hook = hooks.install("port:car_jerk_reset", rs, &err2);
                if (!reset_hook) std::fprintf(stderr, "CAR-JERK2: ResetOnTrack hook: %s: resets not counted\n", err2.c_str());
            } else {
                std::fprintf(stderr, "CAR-JERK2: 0x%08X has no native row: resets not counted\n", unsigned(kResetOnTrack));
            }
            std::printf("CAR-JERK2 (B3NATIVE_CAR_JERK=2, log only): per race car slot, AI racers split near (< 60 m, in physics) / "
                        "phys / kin (CB3AICarPhysics +0x1550) / switch; acc, kink cm, jerk, lateral flips, yaw2, fishtail, k (base 1/%d s), "
                        "ResetOnTrack %s; kink events over 0.5 m%s\n",
                        base_hz_, reset_hook ? "counted" : "not counted", base_hz_ == 60 ? "; @1/2 lines (every second step)" : "");
        }
        std::fflush(stdout);
        return true;
    }
    ~CarJerk() {
        if (instance() == this) instance() = nullptr;
    }

    // native_play's VBlank loop: the line every 300 game VBlanks
    void vblank_line(std::uint64_t v) {
        if (instance() != this) return;
        vb_ = v;
        if (v % 300 != 0) return;
        static const char* const kName[kClasses] = {"AI racers", "player", "traffic"};
        std::string line;
        for (int c = 0; c < kClasses; ++c) {
            std::vector<float>& s = samples_[c];
            char b[160];
            if (s.empty()) {
                std::snprintf(b, sizeof b, "%s n 0 -", kName[c]);
            } else {
                std::sort(s.begin(), s.end());
                const auto q = [&](double p) { return double(s[std::min(s.size() - 1, std::size_t(double(s.size()) * p))]); };
                std::snprintf(b, sizeof b, "%s n %zu p50 %.1f p99 %.1f max %.1f", kName[c], s.size(), q(0.5), q(0.99), double(s.back()));
            }
            line += (c ? " | " : "");
            line += b;
            s.clear();
        }
        std::printf("native_play: VBlank %llu: CAR-JERK (m/s^2, game steps this window %llu, dt ms avg %.2f): %s\n",
                    static_cast<unsigned long long>(v), static_cast<unsigned long long>(steps_),
                    steps_ ? dt_sum_ / double(steps_) * 1e3 : 0.0, line.c_str());
        if (mode2_) window2(v);
        std::fflush(stdout);
        steps_ = 0;
        dt_sum_ = 0;
    }

private:
    struct Track {
        float p[2][3] = {};   // the two positions before this one (p[1] the newest)
        float dt1 = 0;        // the dt of the step that made p[1]
        int n = 0;            // positions held (0..2)
    };
    // mode 2: one step's state of a race car
    struct State {
        float p[3] = {};
        float up[3] = {0, 1, 0};
        float yaw = 0;          // radians, from the matrix row +0x20
        float dt = 0;           // the dt of the step that made it (the sum of the steps between two samples @1/2)
        float dist = 0;         // to car 0 (m)
        std::uint64_t step = 0;
        int k = 1;
        bool phys = true;       // AI: +0x1550 (in physics); the player: always
        bool fish = false;      // +0x199B
    };
    struct Track2 {
        State h[2];             // the two states before the newest (h[1] the newest held)
        int n = 0;
        float a_prev[3] = {};   // the last sample's acceleration vector
        bool have_a = false;
        int lat_sign = 0;       // the last |a_lat| >= 1 sample's sign
        float dt_acc = 0;       // @1/2: the dt summed since the last fed state
    };
    // a set of metric samples (a class or a slot)
    struct Metrics {
        std::vector<float> acc, kink, jerk, yaw2;
        std::uint64_t n = 0, lat_n = 0, flips = 0, fish = 0;
        void clear() {
            acc.clear(); kink.clear(); jerk.clear(); yaw2.clear();
            n = lat_n = flips = fish = 0;
        }
    };
    struct Slot {
        std::uint64_t steps = 0, cls[kClasses2] = {}, resets = 0;
        double dist_sum = 0;
        float dist_min = 1e30f, dist_max = 0;
        Metrics in_phys;
        void clear() {
            steps = resets = 0;
            for (auto& c : cls) c = 0;
            dist_sum = 0;
            dist_min = 1e30f;
            dist_max = 0;
            in_phys.clear();
        }
    };

    static CarJerk*& instance() { static CarJerk* p = nullptr; return p; }
    static float f32(b3host::gaddr a) { return b3host::load<float>(a); }

    static void on_update(const b3host::CallArgs& a, b3host::CallResult& r) {
        next_(a, r);
        if (CarJerk* p = instance()) p->sample();
    }
    // ResetOnTrack(this = a car's physics, ...): counted against the step under way (steps_total_ + 1)
    static void on_reset(const b3host::CallArgs& a, b3host::CallResult& r) {
        if (CarJerk* p = instance()) p->reset_called(a.gpr[4].w[0]);
        next_reset_(a, r);
    }
    // the slot is the car list's: the physics object's car (+0x13F4) found there (read_state's mapping), else the
    // physics list's index; a physics object of neither is counted in the window's total only
    void reset_called(std::uint32_t phys) {
        if (!phys) return;
        ++resets_window_;
        unsigned slot = kCars;
        if (b3host::host_pointer(phys, kPhysBytes)) {
            const std::uint32_t car = b3host::load<std::uint32_t>(phys + 0x13F4u);
            const std::uint32_t n = std::min<std::uint32_t>(b3host::load<std::uint32_t>(kCarCount), kCars);
            for (unsigned j = 0; j < n && slot == kCars; ++j)
                if (car && b3host::load<std::uint32_t>(kCarList + 4u * j) == car) slot = j;
        }
        for (unsigned i = 0; i < kCars && slot == kCars; ++i)
            if (b3host::load<std::uint32_t>(kPhysList + 0x30u * i) == phys) slot = i;
        if (slot < kCars) {
            reset_step_[slot] = steps_total_ + 1;
            ++slots_[slot].resets;
        }
    }

    void add(Track& t, int cls, float x, float y, float z, float dt) {
        if (t.n >= 1) {
            const float dx = x - t.p[1][0], dy = y - t.p[1][1], dz = z - t.p[1][2];
            if (dx * dx + dy * dy + dz * dz > 50.0f * 50.0f || !std::isfinite(dx + dy + dz)) t.n = 0;   // a reset: start again
        }
        if (t.n >= 2 && t.dt1 > 0) {
            float acc = 0;
            for (int k = 0; k < 3; ++k) {
                const float c = k == 0 ? x : k == 1 ? y : z;
                const float v1 = (t.p[1][k] - t.p[0][k]) / t.dt1, v2 = (c - t.p[1][k]) / dt;
                const float d = (v2 - v1) / (0.5f * (t.dt1 + dt));
                acc += d * d;
            }
            if (samples_[cls].size() < kMaxSamples) samples_[cls].push_back(std::sqrt(acc));
        }
        std::memcpy(t.p[0], t.p[1], sizeof t.p[0]);
        t.p[1][0] = x;
        t.p[1][1] = y;
        t.p[1][2] = z;
        t.dt1 = dt;
        t.n = std::min(t.n + 1, 2);
    }

    static float wrap_pi(float a) {
        while (a > 3.14159265f) a -= 6.28318531f;
        while (a < -3.14159265f) a += 6.28318531f;
        return a;
    }
    static void push(std::vector<float>& v, float x) {
        if (v.size() < kMaxSamples && std::isfinite(x)) v.push_back(x);
    }
    bool reset_near(unsigned slot, std::uint64_t s0, std::uint64_t s1) const {
        return reset_step_[slot] && reset_step_[slot] >= s0 && reset_step_[slot] <= s1;
    }

    // mode 2: a new state C of slot `slot` after A = t.h[0], B = t.h[1]; `full`: the every-step track (events, slots)
    void add2(Track2& t, unsigned slot, bool player, const State& c, bool full) {
        if (t.n == 0) {   // (a restart from any path: no jerk / flip against a state from before the gap)
            t.have_a = false;
            t.lat_sign = 0;
        }
        if (t.n >= 1) {
            const State& b = t.h[1];
            const float dx = c.p[0] - b.p[0], dy = c.p[1] - b.p[1], dz = c.p[2] - b.p[2];
            const float m2 = dx * dx + dy * dy + dz * dz;
            if (m2 > 50.0f * 50.0f || !std::isfinite(m2)) {
                if (full && restarts_logged_ < 24) {
                    ++restarts_logged_;
                    std::printf("native_play: VBlank %llu: CAR-JERK2 restart: step %llu car %u moved %.1f m dist %.1f m phys %d/%d reset %d\n",
                                static_cast<unsigned long long>(vb_), static_cast<unsigned long long>(c.step), slot,
                                double(std::sqrt(std::isfinite(m2) ? m2 : 0.0f)), double(c.dist), int(b.phys), int(c.phys),
                                int(reset_near(slot, b.step, c.step)));
                }
                t.n = 0;
                t.have_a = false;
                t.lat_sign = 0;
            }
        }
        if (t.n >= 2 && t.h[1].dt > 0 && c.dt > 0) {
            const State& a = t.h[0];
            const State& b = t.h[1];
            const float dt1 = b.dt, dt2 = c.dt, mid = 0.5f * (dt1 + dt2);
            float av[3], v2[3], kv[3];
            for (int k = 0; k < 3; ++k) {
                const float v1 = (b.p[k] - a.p[k]) / dt1;
                v2[k] = (c.p[k] - b.p[k]) / dt2;
                av[k] = (v2[k] - v1) / mid;
                kv[k] = b.p[k] - (a.p[k] + (c.p[k] - a.p[k]) * (dt1 / (dt1 + dt2)));   // B off the chord A -> C at B's time
            }
            const float acc = std::sqrt(av[0] * av[0] + av[1] * av[1] + av[2] * av[2]);
            const float kink = std::sqrt(kv[0] * kv[0] + kv[1] * kv[1] + kv[2] * kv[2]);
            float jerk = -1;
            if (t.have_a) {
                const float j0 = av[0] - t.a_prev[0], j1 = av[1] - t.a_prev[1], j2 = av[2] - t.a_prev[2];
                jerk = std::sqrt(j0 * j0 + j1 * j1 + j2 * j2) / dt1;
            }
            // lateral: a. (up x v), normalised (the horizontal normal of the velocity at B)
            float lat = 0;
            bool lat_ok = false;
            {
                const float vx = 0.5f * (v2[0] + (b.p[0] - a.p[0]) / dt1), vy = 0.5f * (v2[1] + (b.p[1] - a.p[1]) / dt1),
                            vz = 0.5f * (v2[2] + (b.p[2] - a.p[2]) / dt1);
                const float* u = b.up;
                const float nx = u[1] * vz - u[2] * vy, ny = u[2] * vx - u[0] * vz, nz = u[0] * vy - u[1] * vx;
                const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (nl > 1.0f) {   // (moving faster than ~1 m/s)
                    lat = (av[0] * nx + av[1] * ny + av[2] * nz) / nl;
                    lat_ok = true;
                }
            }
            const float yaw2 = std::fabs(wrap_pi(wrap_pi(c.yaw - b.yaw) - wrap_pi(b.yaw - a.yaw))) * 57.2957795f;
            int cls;
            if (player) cls = kPlayer2;
            else if (a.phys && b.phys && c.phys) cls = b.dist < 60.0f ? kNear : kPhys;
            else if (!a.phys && !b.phys && !c.phys) cls = kKin;
            else cls = kSwitch;
            bool flip = false;
            if (lat_ok && std::fabs(lat) >= 1.0f) {
                const int s = lat > 0 ? 1 : -1;
                flip = t.lat_sign != 0 && s != t.lat_sign;
                t.lat_sign = s;
            }
            const auto put = [&](Metrics& m) {
                ++m.n;
                push(m.acc, acc);
                push(m.kink, kink * 100.0f);
                if (jerk >= 0) push(m.jerk, jerk);
                push(m.yaw2, yaw2);
                if (lat_ok) ++m.lat_n;
                if (flip) ++m.flips;
                if (b.fish) ++m.fish;
            };
            put(full ? cls2_[cls] : half_[cls]);
            if (full) {
                Slot& sl = slots_[slot];
                ++sl.cls[cls];
                if (cls == kNear || cls == kPhys || cls == kPlayer2) put(sl.in_phys);
                if (kink > 0.5f) {
                    if (events_logged_ < 24) {
                        ++events_logged_;
                        static const char* const kN[kClasses2] = {"near", "phys", "kin", "switch", "player"};
                        std::printf("native_play: VBlank %llu: CAR-JERK2 event: step %llu car %u %s dist %.1f m kink %.2f m acc %.0f k %d/%d "
                                    "phys %d/%d/%d reset %d fish %d\n",
                                    static_cast<unsigned long long>(vb_), static_cast<unsigned long long>(b.step), slot, kN[cls],
                                    double(b.dist), double(kink), double(acc), b.k, c.k, int(a.phys), int(b.phys), int(c.phys),
                                    int(reset_near(slot, a.step, c.step)), int(b.fish));
                    } else {
                        ++events_dropped_;
                    }
                }
            }
            std::memcpy(t.a_prev, av, sizeof av);
            t.have_a = true;
        }
        t.h[0] = t.h[1];
        t.h[1] = c;
        t.n = std::min(t.n + 1, 2);
    }

    static std::string q3(std::vector<float>& v, const char* fmt_name, bool with_max) {
        char b[96];
        if (v.empty()) {
            std::snprintf(b, sizeof b, "%s -", fmt_name);
            return b;
        }
        std::sort(v.begin(), v.end());
        const auto q = [&](double p) { return double(v[std::min(v.size() - 1, std::size_t(double(v.size()) * p))]); };
        if (with_max) std::snprintf(b, sizeof b, "%s p50 %.1f p99 %.1f max %.1f", fmt_name, q(0.5), q(0.99), double(v.back()));
        else std::snprintf(b, sizeof b, "%s p50 %.1f p99 %.1f", fmt_name, q(0.5), q(0.99));
        return b;
    }
    static std::string metrics_text(Metrics& m) {
        char b[96];
        std::snprintf(b, sizeof b, " | flips/100 %.1f | ", m.lat_n ? 100.0 * double(m.flips) / double(m.lat_n) : 0.0);
        std::string s = q3(m.acc, "acc", true) + " | " + q3(m.kink, "kink cm", true) + " | " + q3(m.jerk, "jerk", false) + b +
                        q3(m.yaw2, "yaw2 deg", false);
        std::snprintf(b, sizeof b, " | fish %llu", static_cast<unsigned long long>(m.fish));
        return s + b;
    }

    void window2(std::uint64_t v) {
        const auto vv = static_cast<unsigned long long>(v);
        std::printf("native_play: VBlank %llu: CAR-JERK2 steps %llu k 1:%llu 2:%llu 3:%llu 4+:%llu resets %llu (base 1/%d s)%s\n", vv,
                    static_cast<unsigned long long>(steps_), static_cast<unsigned long long>(kmix_[1]), static_cast<unsigned long long>(kmix_[2]),
                    static_cast<unsigned long long>(kmix_[3]), static_cast<unsigned long long>(kmix_[4]),
                    static_cast<unsigned long long>(resets_window_), base_hz_,
                    events_dropped_ ? (" events dropped " + std::to_string(events_dropped_)).c_str() : "");
        static const char* const kN[kClasses2] = {"AI near", "AI phys", "AI kin", "AI switch", "player"};
        for (int c = 0; c < kClasses2; ++c) {
            Metrics& m = cls2_[c];
            std::printf("native_play: VBlank %llu: CAR-JERK2 %s: n %llu | %s\n", vv, kN[c], static_cast<unsigned long long>(m.n),
                        m.n ? metrics_text(m).c_str() : "-");
            m.clear();
        }
        for (unsigned i = 0; i < kCars; ++i) {
            Slot& s = slots_[i];
            if (s.steps) {
                std::printf("native_play: VBlank %llu: CAR-JERK2 car %u: steps %llu near %llu phys %llu kin %llu switch %llu | dist avg %.1f min %.1f "
                            "max %.1f | in physics: %s | resets %llu\n",
                            vv, i, static_cast<unsigned long long>(s.steps), static_cast<unsigned long long>(s.cls[kNear]),
                            static_cast<unsigned long long>(s.cls[kPhys]), static_cast<unsigned long long>(s.cls[kKin]),
                            static_cast<unsigned long long>(s.cls[kSwitch]), s.dist_sum / double(s.steps), double(s.dist_min),
                            double(s.dist_max), s.in_phys.n ? metrics_text(s.in_phys).c_str() : "-",
                            static_cast<unsigned long long>(s.resets));
            }
            s.clear();
        }
        if (base_hz_ == 60) {
            for (int c = 0; c < kClasses2; ++c) {
                Metrics& m = half_[c];
                std::printf("native_play: VBlank %llu: CAR-JERK2@1/2 %s: n %llu | %s\n", vv, kN[c], static_cast<unsigned long long>(m.n),
                            m.n ? metrics_text(m).c_str() : "-");
                m.clear();
            }
        }
        for (auto& k : kmix_) k = 0;
        resets_window_ = 0;
        events_logged_ = 0;
        events_dropped_ = 0;
        restarts_logged_ = 0;
    }

    // mode 2: car i's state after this step (false: no car / no physics object for it)
    bool read_state(std::uint32_t i, b3host::gaddr c, State& s, bool player, float dt, const float* p0) {
        s.p[0] = f32(c + 0x30);
        s.p[1] = f32(c + 0x34);
        s.p[2] = f32(c + 0x38);
        s.up[0] = f32(c + 0x10);
        s.up[1] = f32(c + 0x14);
        s.up[2] = f32(c + 0x18);
        s.yaw = std::atan2(f32(c + 0x20), f32(c + 0x28));
        s.dt = dt;
        s.step = steps_total_;
        s.k = std::max(1, int(std::lround(double(dt) * double(base_hz_))));
        s.fish = b3host::load<std::uint8_t>(c + 0x199Bu) != 0;
        const float dx = s.p[0] - p0[0], dy = s.p[1] - p0[1], dz = s.p[2] - p0[2];
        s.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        s.phys = true;
        if (!player) {
            b3host::gaddr ph = b3host::load<std::uint32_t>(kPhysList + 0x30u * i);
            if (!ph || !b3host::host_pointer(ph, kPhysBytes) || b3host::load<std::uint32_t>(ph + 0x13F4u) != c) {
                ph = 0;   // the list's order differs from the car list's: find the car's own
                for (unsigned j = 0; j < kCars && !ph; ++j) {
                    const b3host::gaddr q = b3host::load<std::uint32_t>(kPhysList + 0x30u * j);
                    if (q && b3host::host_pointer(q, kPhysBytes) && b3host::load<std::uint32_t>(q + 0x13F4u) == c) ph = q;
                }
            }
            if (!ph) return false;
            s.phys = b3host::load<std::uint8_t>(ph + 0x1550u) != 0;
        }
        return true;
    }

    void sample() {
        const std::uint32_t ncars = b3host::load<std::uint32_t>(kCarCount);
        const bool race = ncars >= 1 && ncars <= kCars && b3host::load<std::uint32_t>(kCarList) == kCar0;
        const bool paused = race && (b3host::load<std::uint8_t>(kWorld + 0x1437F0u) != 0 || b3host::load<std::uint8_t>(kWorld + 0x1437F1u) != 0);
        const float dt = f32(kDt);
        if (!race || paused || !(dt > 0.0f) || dt > 0.5f) {
            if (!race) {
                for (Track& t : cars_) t.n = 0;
                for (Track& t : traffic_) t.n = 0;
                for (Track2& t : cars2_) t.n = 0;
                for (Track2& t : half2_) { t.n = 0; t.dt_acc = 0; }
            }
            return;
        }
        ++steps_;
        ++steps_total_;
        dt_sum_ += double(dt);
        float p0[3] = {0, 0, 0};
        if (mode2_) {
            ++kmix_[std::clamp(int(std::lround(double(dt) * double(base_hz_))), 1, 4)];
            const b3host::gaddr c0 = b3host::load<std::uint32_t>(kCarList);
            if (c0 && b3host::host_pointer(c0, kCarSize)) {
                p0[0] = f32(c0 + 0x30);
                p0[1] = f32(c0 + 0x34);
                p0[2] = f32(c0 + 0x38);
            }
        }
        const bool half_feed = mode2_ && base_hz_ == 60 && (steps_total_ & 1u) == 0;
        for (std::uint32_t i = 0; i < kCars; ++i) {
            Track& t = cars_[i];
            const b3host::gaddr c = i < ncars ? b3host::load<std::uint32_t>(kCarList + 4u * i) : 0u;
            if (!c || !b3host::host_pointer(c, kCarSize)) {
                t.n = 0;
                cars2_[i].n = 0;
                half2_[i].n = 0;
                half2_[i].dt_acc = 0;
                continue;
            }
            const bool player = i == 0 || b3host::load<std::int32_t>(c + 0x1914u) == 0;
            const int cls = player ? kPlayer : kAi;
            add(t, cls, f32(c + 0x30), f32(c + 0x34), f32(c + 0x38), dt);
            if (!mode2_) continue;
            State s;
            if (!read_state(i, c, s, player, dt, p0)) {
                cars2_[i].n = 0;
                half2_[i].n = 0;
                half2_[i].dt_acc = 0;
                continue;
            }
            Slot& sl = slots_[i];
            ++sl.steps;
            sl.dist_sum += double(s.dist);
            sl.dist_min = std::min(sl.dist_min, s.dist);
            sl.dist_max = std::max(sl.dist_max, s.dist);
            add2(cars2_[i], i, player, s, true);
            if (base_hz_ == 60) {
                Track2& h = half2_[i];
                h.dt_acc += dt;
                if (half_feed) {
                    State s2 = s;
                    s2.dt = h.dt_acc;
                    h.dt_acc = 0;
                    add2(h, i, player, s2, false);
                }
            }
        }
        for (unsigned k = 0; k < kTrafficN; ++k) {
            const b3host::gaddr t = kTraffic + kTrafficSize * k;
            Track& tr = traffic_[k];
            if (!(b3host::load<std::uint8_t>(t + 0x174) & 1)) { tr.n = 0; continue; }
            add(tr, kTrafficClass, f32(t + 0xA0), f32(t + 0xA4), f32(t + 0xA8), dt);
        }
    }

    static inline HookEntry next_ = nullptr;
    static inline HookEntry next_reset_ = nullptr;
    Track cars_[kCars];
    Track traffic_[kTrafficN];
    std::vector<float> samples_[kClasses];
    std::uint64_t steps_ = 0;
    double dt_sum_ = 0;
    // mode 2
    bool mode2_ = false;
    int base_hz_ = 60;
    std::uint64_t vb_ = 0, steps_total_ = 0;
    std::uint64_t kmix_[5] = {};
    std::uint64_t resets_window_ = 0, events_logged_ = 0, events_dropped_ = 0, restarts_logged_ = 0;
    std::uint64_t reset_step_[kCars] = {};
    Track2 cars2_[kCars], half2_[kCars];
    Metrics cls2_[kClasses2], half_[kClasses2];
    Slot slots_[kCars];
};

}  // namespace b3native

#endif
