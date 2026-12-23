// present_cars.h -- TWITCH-X. LOG ONLY: the cars as DRAWN, so the drawn twitch can be told from the game state's
// (tools/native/car_jerk.h, sees only the steps).
//   - per drawn frame, every race car (and traffic vehicle) within 60 m of the player's car
//   - per car, the second difference of its screen position over three consecutive drawn frames
//   - every 600 drawn race frames (stdout, the run log): "[b3live] PRESENT-CARS frames F: AI n N scr px p50. p99. max.
#ifndef B3REPLAY_PRESENT_CARS_H
#define B3REPLAY_PRESENT_CARS_H

#include "capture.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace b3replay {

class PresentCars {
public:
    PresentCars() {
        const char* e = std::getenv("B3NATIVE_PRESENT_CARS");
        if (!e || !*e || std::strcmp(e, "0") == 0) return;
        on_ = true;
        if (std::strcmp(e, "1") != 0) {
            file_ = std::fopen(e, "w");
            if (file_) std::setvbuf(file_, nullptr, _IOFBF, 64 * 1024);
        }
        std::printf("[b3live] PRESENT-CARS (B3NATIVE_PRESENT_CARS, log only): drawn race cars within 60 m, screen / camera-space second "
                    "difference per class every 600 race frames%s%s\n", file_ ? "; frames to " : "", file_ ? e : "");
    }
    ~PresentCars() {
        if (on_ && frames_ != last_line_) line();
        if (file_) std::fclose(file_);
    }
    PresentCars(const PresentCars&) = delete;
    PresentCars& operator=(const PresentCars&) = delete;
    bool on() const { return on_; }

    // one drawn race frame: the render loop's pass number (`pass`: a skipped pass -- photo mode, split screen, nothing
    // drawn -- breaks every car's history), its vehicles (blended), camera, view-projection (b3gfx column-major)
    void frame(std::uint64_t pass, std::uint64_t now_ns, double x, std::size_t tick, int kind, const std::vector<Vehicle>& vehicles, const Mat34& cam,
               const float vp[16], int w, int h) {
        if (!on_) return;
        seq_ = pass;
        const Vehicle* me = nullptr;
        for (const Vehicle& v : vehicles)
            if (v.kind == VehicleKind::kRaceCar && (v.player == 0 || v.id == kPlayerRaceCar)) { me = &v; break; }
        if (!me) return;
        ++frames_;
        const float* p0 = me->main.r[3];
        for (const Vehicle& v : vehicles) {
            if (v.kind == VehicleKind::kCrashed) continue;
            const float* p = v.main.r[3];
            const float dx = p[0] - p0[0], dy = p[1] - p0[1], dz = p[2] - p0[2];
            const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (!(dist < 60.0f)) continue;
            const int cls = &v == me ? kPlayer : v.kind == VehicleKind::kRaceCar ? kAi : kTraffic;
            // camera space: (p - eye) on the camera's rows right / up / at
            const float rx = p[0] - cam.r[3][0], ry = p[1] - cam.r[3][1], rz = p[2] - cam.r[3][2];
            float cs[3];
            for (int a = 0; a < 3; ++a) cs[a] = rx * cam.r[a][0] + ry * cam.r[a][1] + rz * cam.r[a][2];
            float c[4];
            for (int i = 0; i < 4; ++i) c[i] = vp[i] * p[0] + vp[4 + i] * p[1] + vp[8 + i] * p[2] + vp[12 + i];
            const bool on_screen = c[3] > 1e-3f && std::fabs(c[0]) <= c[3] && std::fabs(c[1]) <= c[3];
            float sx = 0, sy = 0;
            if (on_screen) {
                sx = (c[0] / c[3] + 1.0f) * 0.5f * float(w);
                sy = (1.0f - c[1] / c[3]) * 0.5f * float(h);
            }
            if (file_) {
                if (on_screen)
                    std::fprintf(file_, "%llu %.4f %zu %d %c %08x %.2f %.3f %.3f %.3f %.1f %.1f\n", (unsigned long long)now_ns, x, tick, kind,
                                 "apt"[cls], unsigned(v.id), double(dist), double(cs[0]), double(cs[1]), double(cs[2]), double(sx), double(sy));
                else
                    std::fprintf(file_, "%llu %.4f %zu %d %c %08x %.2f %.3f %.3f %.3f - -\n", (unsigned long long)now_ns, x, tick, kind,
                                 "apt"[cls], unsigned(v.id), double(dist), double(cs[0]), double(cs[1]), double(cs[2]));
            }
            // the second differences: the car's last two frames, consecutive drawn frames only
            Hist& hi = hist_[v.id];
            if (hi.seq + 1 != seq_ || hi.cls != cls) hi.n = 0;
            if (hi.n >= 2 && on_screen && hi.on[0] && hi.on[1]) {
                const float ax = sx - 2.0f * hi.s[1][0] + hi.s[0][0], ay = sy - 2.0f * hi.s[1][1] + hi.s[0][1];
                float cc = 0;
                for (int a = 0; a < 3; ++a) {
                    const float d = cs[a] - 2.0f * hi.c[1][a] + hi.c[0][a];
                    cc += d * d;
                }
                Stats& st = stats_[cls];
                push(st.scr, std::sqrt(ax * ax + ay * ay));
                push(st.cam, std::sqrt(cc) * 100.0f);
                if (cls == kAi) {
                    Stats& sk = ai_kind_[kind == 1 ? 1 : 0];
                    push(sk.scr, std::sqrt(ax * ax + ay * ay));
                    push(sk.cam, std::sqrt(cc) * 100.0f);
                }
            }
            hi.s[0][0] = hi.s[1][0]; hi.s[0][1] = hi.s[1][1];
            std::memcpy(hi.c[0], hi.c[1], sizeof hi.c[0]);
            hi.on[0] = hi.on[1];
            hi.s[1][0] = sx; hi.s[1][1] = sy;
            std::memcpy(hi.c[1], cs, sizeof cs);
            hi.on[1] = on_screen;
            hi.seq = seq_;
            hi.cls = cls;
            hi.n = std::min(hi.n + 1, 2);
        }
        if (hist_.size() > 512) {   // (vehicles long gone: a bounded map)
            for (auto it = hist_.begin(); it != hist_.end();) it = it->second.seq + 4 < seq_ ? hist_.erase(it) : std::next(it);
        }
        if (frames_ % 600 == 0) line();
    }

private:
    enum { kAi = 0, kPlayer = 1, kTraffic = 2, kClasses = 3 };
    static constexpr std::size_t kMax = 100000;
    struct Hist {
        float s[2][2] = {}, c[2][3] = {};
        bool on[2] = {};
        std::uint64_t seq = 0;
        int cls = -1, n = 0;
    };
    struct Stats {
        std::vector<float> scr, cam;
    };
    static void push(std::vector<float>& v, float x) {
        if (v.size() < kMax && std::isfinite(x)) v.push_back(x);
    }
    static std::string text(const char* name, Stats& s) {
        char b[192];
        if (s.scr.empty()) {
            std::snprintf(b, sizeof b, "%s n 0 -", name);
        } else {
            std::sort(s.scr.begin(), s.scr.end());
            std::sort(s.cam.begin(), s.cam.end());
            const auto q = [](const std::vector<float>& v, double p) { return double(v[std::min(v.size() - 1, std::size_t(double(v.size()) * p))]); };
            std::snprintf(b, sizeof b, "%s n %zu scr px p50 %.2f p99 %.2f max %.1f cam cm p50 %.2f p99 %.2f", name, s.scr.size(), q(s.scr, 0.5),
                          q(s.scr, 0.99), double(s.scr.back()), q(s.cam, 0.5), q(s.cam, 0.99));
        }
        s.scr.clear();
        s.cam.clear();
        return b;
    }
    void line() {
        std::printf("[b3live] PRESENT-CARS frames %llu: %s | %s | %s | %s | %s\n", (unsigned long long)frames_, text("AI", stats_[kAi]).c_str(),
                    text("AI in-between", ai_kind_[1]).c_str(), text("AI tick", ai_kind_[0]).c_str(), text("player", stats_[kPlayer]).c_str(),
                    text("traffic", stats_[kTraffic]).c_str());
        last_line_ = frames_;
        std::fflush(stdout);
        if (file_) std::fflush(file_);
    }

    bool on_ = false;
    std::FILE* file_ = nullptr;
    std::uint64_t seq_ = 0, frames_ = 0, last_line_ = 0;
    std::unordered_map<std::uint32_t, Hist> hist_;
    Stats stats_[kClasses], ai_kind_[2];
};

}  // namespace b3replay

#endif
