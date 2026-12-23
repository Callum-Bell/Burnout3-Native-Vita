// crash_lite.h -- CRASH-LITE: two NON-EXACT crash-window cuts of the game thread's work, each default 0 (off: no hook
// installed). For the planned performance eboot; never default.
//   B3NATIVE_CRASHCAM_HALF=1: the crash camera's shot search and collision rays on every second call while the player's
//     car is crashed (CB3RaceCar+0x18EA of the player, 0x64EC9A; outside that every call passes through):
//     - CB3CrashCameraDirector::FindInterpRig 0x355BD0 : a skipped call returns 0 ("no better rig")
//     - CB3CameraUtils::CollisionResolveCameraWorld 0x2F6F60
//   B3NATIVE_CRASHFX_LITE=1: the effects' PS2 packet work that the Vita renderer never reads
//     - CB3DebrisRenderer::RenderDebrisArray 0x2F4320 returns at once
//     - CB3PopcornRenderer::EndRender 0x365890 returns at once
//     - CB3ScrapeSystem::Render 0x375AA0 replaced: the scrape texture's lookup done here
//       D_00518688's texture list, case-insensitive ASCII as the guest's strcasecmp 0x126DF0: CB3ScrapeParams +0x2C set
//       to the same value) and the emitters' buffer flips
//       the original; CB3ScrapeRenderer BeginRender / Render / EndRender
//       already) not called.
//     Game state: unchanged by construction (none of these writes is read by the simulation); not bit-exact in RAM
//     (the packet areas, the texture cache, virtual time: the skipped functions' row costs are not charged, as
//     render-lite's).
//   B3NATIVE_CRASHLITE_SHOTS=<game VBlank>[,...] (measuring only; the Vita)
#ifndef B3NATIVE_CRASH_LITE_H
#define B3NATIVE_CRASH_LITE_H

#include "b3host/call.h"
#include "hook_table.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" __attribute__((weak)) void b3vita_shot_request(unsigned frames);   // vita/src/b3gfx_gxm.cpp (the Vita only)

namespace b3native {

class CrashLite {
public:
    static constexpr b3host::gaddr kFindInterpRig = 0x00355BD0u;   // CB3CrashCameraDirector::FindInterpRig (func_00355BD0)
    static constexpr b3host::gaddr kCamResolve = 0x002F6F60u;      // CB3CameraUtils::CollisionResolveCameraWorld(vp, cam, f, i)
    static constexpr b3host::gaddr kDebrisArray = 0x002F4320u;     // CB3DebrisRenderer::RenderDebrisArray
    static constexpr b3host::gaddr kPopcornEnd = 0x00365890u;      // CB3PopcornRenderer::EndRender
    static constexpr b3host::gaddr kScrapeRender = 0x00375AA0u;    // CB3ScrapeSystem::Render
    static constexpr b3host::gaddr kPlayerCrashing = 0x0064EC9Au;  // CB3RaceCar+0x18EA of the player's car
    static constexpr b3host::gaddr kTexList = 0x00518688u;         // D_00518688: the texture list (count +0x8, entries +0xC)
    static constexpr b3host::gaddr kScrapeParams = 0x01EA4910u;    // CB3ScrapeSystem::mgaDefaultParams (name +0x20, tex +0x2C)

    static int cam_requested() { return env_int("B3NATIVE_CRASHCAM_HALF", 0, 0, 1); }
    static int fx_requested() { return env_int("B3NATIVE_CRASHFX_LITE", 0, 0, 1); }
    static bool shots_requested() { const char* e = std::getenv("B3NATIVE_CRASHLITE_SHOTS"); return e && *e && *e != '0'; }
    static bool requested() { return cam_requested() > 0 || fx_requested() > 0 || shots_requested(); }

    bool install(HookTable& hooks) {
        State& t = s();
        t.cam = cam_requested();
        t.fx = fx_requested();
        if (const char* e = std::getenv("B3NATIVE_CRASHLITE_SHOTS"); e && *e && *e != '0')
            for (const char* q = e; *q;) {
                char* end = nullptr;
                const unsigned long long v = std::strtoull(q, &end, 10);
                if (end == q) break;
                shots_.push_back(v);
                q = *end == ',' ? end + 1 : end;
            }
        std::sort(shots_.begin(), shots_.end());
        std::vector<Hook> set;
        auto add = [&](b3host::gaddr a, HookEntry fn, HookEntry* next) {
            if (!hooks.has_row(a)) {
                std::fprintf(stderr, "CRASH-LITE: %08X has no native row: the cuts are off\n", unsigned(a));
                return false;
            }
            set.push_back({a, HookLayer::kPort, fn, next});
            return true;
        };
        bool ok = true;
        if (t.cam > 0) {
            ok = ok && add(kFindInterpRig, &on_find_rig, &t.next_rig);
            ok = ok && add(kCamResolve, &on_cam_resolve, &t.next_resolve);
        }
        if (t.fx > 0) {
            ok = ok && add(kDebrisArray, &on_debris, &t.next_debris);
            ok = ok && add(kPopcornEnd, &on_popcorn_end, &t.next_popcorn);
            ok = ok && add(kScrapeRender, &on_scrape, &t.next_scrape);
        }
        if (!ok) return false;
        if (!set.empty()) {
            std::string error;
            if (!hooks.install("port:crash_lite", set, &error)) {
                std::fprintf(stderr, "CRASH-LITE: the hooks were refused: %s (the cuts are off)\n", error.c_str());
                return false;
            }
        }
        installed_ = true;
        std::printf("CRASH-LITE (non-exact): CRASHCAM_HALF %d (shot search / camera rays every second call while the player is crashed), "
                    "CRASHFX_LITE %d (debris / popcorn / scrape packet work skipped; the port draws from the capture), shots %zu\n",
                    t.cam, t.fx, shots_.size());
        std::fflush(stdout);
        return true;
    }

    // native_play's VBlank loop (every game VBlank): the shots, and the counters every 300 game VBlanks
    void vblank(std::uint64_t v) {
        if (!installed_) return;
        while (!shots_.empty() && v >= shots_.front()) {
            shots_.erase(shots_.begin());
            if (b3vita_shot_request) {
                b3vita_shot_request(1);
                std::printf("native_play: VBlank %llu: CRASH-LITE shot requested (player crashed %d)\n", ull(v),
                            int(b3host::load<std::uint8_t>(kPlayerCrashing)));
                std::fflush(stdout);
            }
        }
        if (v % 300 != 0) return;
        const State& t = s();
        if (t.cam == 0 && t.fx == 0) return;
        std::printf("native_play: VBlank %llu: CRASH-LITE cam %d: searches skipped %llu of %llu, rays held %llu of %llu (pushed %llu) | fx %d: "
                    "debris skipped %llu, popcorn ends skipped %llu, scrape renders %llu (texture found %llu)\n",
                    ull(v), t.cam, ull(t.rig_skipped), ull(t.rig_calls), ull(t.ray_held), ull(t.ray_calls), ull(t.ray_pushed), t.fx,
                    ull(t.debris), ull(t.popcorn), ull(t.scrape), ull(t.scrape_found));
        std::fflush(stdout);
    }

private:
    struct CamSlot {
        b3host::gaddr cam = 0;
        bool have = false, held_last = false;
        std::uint32_t ret = 0;      // the last real call's v0 (bool)
        float push[3] = {0, 0, 0};  // its position change
        std::uint64_t used = 0;     // LRU stamp
    };
    struct State {
        int cam = 0, fx = 0;
        HookEntry next_rig = nullptr, next_resolve = nullptr, next_debris = nullptr, next_popcorn = nullptr, next_scrape = nullptr;
        bool rig_skipped_last = false;
        CamSlot slots[4];
        std::uint64_t stamp = 0;
        std::uint64_t rig_calls = 0, rig_skipped = 0, ray_calls = 0, ray_held = 0, ray_pushed = 0;
        std::uint64_t debris = 0, popcorn = 0, scrape = 0, scrape_found = 0;
    };
    static State& s() { static State st; return st; }
    std::vector<unsigned long long> shots_;
    bool installed_ = false;

    static unsigned long long ull(std::uint64_t x) { return static_cast<unsigned long long>(x); }
    static int env_int(const char* name, int deflt, int lo, int hi) {
        const char* e = std::getenv(name);
        if (!e || !*e) return deflt;
        const int v = std::atoi(e);
        return v < lo ? lo : v > hi ? hi : v;
    }
    static bool crashed() { return b3host::load<std::uint8_t>(kPlayerCrashing) != 0; }

    // ---- CRASHCAM_HALF ----
    static void on_find_rig(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        if (!crashed()) { t.rig_skipped_last = false; t.next_rig(a, r); return; }
        ++t.rig_calls;
        if (!t.rig_skipped_last) {
            t.rig_skipped_last = true;
            ++t.rig_skipped;
            r.v0.w[0] = 0;
            r.v0.w[1] = 0;
            return;
        }
        t.rig_skipped_last = false;
        t.next_rig(a, r);
    }
    static void on_cam_resolve(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        if (!crashed()) {
            for (CamSlot& c : t.slots) c = CamSlot{};
            t.next_resolve(a, r);
            return;
        }
        ++t.ray_calls;
        const b3host::gaddr cam = a.gpr[1].w[0];
        CamSlot* slot = nullptr;
        for (CamSlot& c : t.slots)
            if (c.cam == cam) { slot = &c; break; }
        if (!slot) {   // a new camera: the least recently used slot
            slot = &t.slots[0];
            for (CamSlot& c : t.slots)
                if (c.used < slot->used) slot = &c;
            *slot = CamSlot{};
            slot->cam = cam;
        }
        slot->used = ++t.stamp;
        const b3host::gaddr pos = cam + 0x20u;
        if (slot->have && !slot->held_last) {
            slot->held_last = true;
            ++t.ray_held;
            if (slot->ret & 0xFFu)
                for (unsigned k = 0; k < 3; ++k) b3host::store<float>(pos + 4u * k, b3host::load<float>(pos + 4u * k) + slot->push[k]);
            r.v0.w[0] = slot->ret;
            r.v0.w[1] = 0;
            return;
        }
        float before[3];
        for (unsigned k = 0; k < 3; ++k) before[k] = b3host::load<float>(pos + 4u * k);
        t.next_resolve(a, r);
        slot->ret = r.v0.w[0] & 0xFFu;
        for (unsigned k = 0; k < 3; ++k) slot->push[k] = slot->ret ? b3host::load<float>(pos + 4u * k) - before[k] : 0.0f;
        if (slot->ret) ++t.ray_pushed;
        slot->have = true;
        slot->held_last = false;
    }

    // ---- CRASHFX_LITE ----
    static void on_debris(const b3host::CallArgs&, b3host::CallResult&) { ++s().debris; }
    static void on_popcorn_end(const b3host::CallArgs&, b3host::CallResult&) { ++s().popcorn; }
    // the guest strcasecmp's "equal" (newlib: tolower each byte until a difference or both end), on guest strings
    static bool same_name(b3host::gaddr x, b3host::gaddr y) {
        for (unsigned i = 0; i < 4096u; ++i) {
            unsigned c1 = b3host::load<std::uint8_t>(x + i), c2 = b3host::load<std::uint8_t>(y + i);
            if (c1 >= 'A' && c1 <= 'Z') c1 += 'a' - 'A';
            if (c2 >= 'A' && c2 <= 'Z') c2 += 'a' - 'A';
            if (c1 != c2) return false;
            if (c1 == 0) return true;
        }
        return false;
    }
    static void on_scrape(const b3host::CallArgs& a, b3host::CallResult&) {
        State& t = s();
        ++t.scrape;
        // the texture lookup (B3ScrapeSystem_00375AA0.cpp): the first entry whose block +0x90's name (+0x18) matches
        const b3host::gaddr list = b3host::load<std::uint32_t>(kTexList);
        const std::int32_t n = b3host::load<std::int32_t>(list + 0x8u);
        const b3host::gaddr ents = b3host::load<std::uint32_t>(list + 0xCu);
        std::int32_t found = 0;
        for (std::int32_t i = 0; i < n; ++i) {
            const std::int32_t t2 = b3host::load<std::int32_t>(ents + 0x10u * std::uint32_t(i) + 0x8u);
            if (same_name(std::uint32_t(t2) + 0x90u + 0x18u, kScrapeParams + 0x20u)) { found = t2; break; }
        }
        if (found) ++t.scrape_found;
        b3host::store<std::int32_t>(kScrapeParams + 0x2Cu, found);
        // the emitters' buffer flips (the renderer calls skipped)
        const b3host::gaddr self = a.gpr[0].w[0];
        const std::int32_t m = b3host::load<std::int32_t>(self + 0x8B0Cu);
        for (std::int32_t j = 0; j < m; ++j) {
            const b3host::gaddr e = b3host::load<std::uint32_t>(self + 0x8A8Cu + 4u * std::uint32_t(j));
            const std::int16_t f = std::int16_t(1 - int(b3host::load<std::int16_t>(e + 0x12u)));
            b3host::store<std::int16_t>(e + 0x12u, f);
            b3host::store<std::uint32_t>(e + 0x440u, e + 0x20u + 0x210u * std::uint32_t(std::int32_t(f)));
            b3host::store<std::uint32_t>(e + 0x444u, e + 0x20u + 0x210u * std::uint32_t(1 - std::int32_t(f)));
        }
    }
};

}  // namespace b3native

#endif
