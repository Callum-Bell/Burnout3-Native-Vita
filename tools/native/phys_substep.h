// phys_substep.h -- PHYS-SUBSTEP (reported: player / AI racer contacts inaccurate, cars clip through one
// another). B3NATIVE_PHYS_SUBSTEP, default 0 (no hook).
//   Cause: the PS2 runs CB3PhysicsManager::Update 0x1B8F00 (the broad phase, every
//   colliding pair's hull test and response, then every body's integration) once per 1/60 s. The port's race runs it
//   once per game step: 1/30 s (B3NATIVE_STEP_HZ=30) and 1/15 s on REALTIME's k = 2 frames. Cars move 2-4 x further
//   between two contact tests, so a contact is first seen 2-4 x deeper (D2: answered contacts' overlap p95 1.1 m against
//   0.41 m at 1/60), and past ~0.8 m DoCollideHullToHull's nearest-face normal cancels or flips (no response: the cars
//   drive through each other). The game's own sub-step (the player's CB3RaceCarPhysics::Update: 2 x dt/2; AI_SUBSTEP
//   for AI racers) is inside the car's integration, after the pair tests: it does not help the contacts.
//   Fix: a step of dt > 1/60 s runs Update n = round(dt x 60) times with dt / n (at most B3NATIVE_PHYS_SUBSTEP_MAX,
//   default 2), the world timer's dt 0x52267C set to dt / n while they run (GetDrivingControls, the AI controls'
//   timers, CacheWorldTriangles, UpdateCrashSteering and the deform read it there; the PS2's 1/60 values) and put back
//   after. Inside each sub-step everything is the PS2's 1/60 code path: the player's 2 x 1/120 sub-steps, AI racers'
//   one 1/60 step (AI_SUBSTEP and CRASH_SUBSTEP only act above 1/60), the pair tests, the crash director.
//   1   every race physics step over 1/60 s
//   2   only a step where two live race cars (not wrecks: +0x210 0), or with B3NATIVE_PHYS_SUBSTEP_TRAFFIC=1 a live
//       race car and a traffic vehicle, could meet: centres closer than both bodies' interval half-diagonals plus
//       their relative motion over 2 dt plus B3NATIVE_PHYS_SUBSTEP_MARGIN (m, default 1.0)
//   Crash Mode (CB3Game::IsCrashMode) only with B3NATIVE_PHYS_SUBSTEP_CRASHMODE=1. NON-EXACT against the port's 1/30
//   step (it is the PS2's step for the physics), exact nowhere else. A step whose dt argument is not the world timer's
//   dt (bit for bit) runs once, as before ("dt differs" in the line).
//   Lines: the install's "PHYS-SUBSTEP on ..." and "PHYS-SUBSTEP at VBlank N: ..." every 3600 VBlanks and at the end.
//   DEFORM-ONCE (owner 2026-12-20, option 1; B3NATIVE_DEFORM_ONCE=1, default 0, NON-EXACT, with PHYS_SUBSTEP 1 / 2): while a
//   step's sub-steps run, CB3VehicleDeform::Impact 0x3DB450 (each hit's dent: Impact -> ImpactBody -> CreateDeformedHull;
//   the contact impulse is the response's, not Impact's) is not run but queued: the car (deform object), its vehicle /
//   essentials / params, id, category, body / impact type, size, the no-residual flag, and the hit's position / direction
//   in the car's frame (its essentials' matrix +0x0 at the hit). A later hit on the same car of the same impact type
//   within B3NATIVE_DEFORM_ONCE_MERGE m (car frame, default 1.0) is the same contact again (the next sub-step): merged,
//   the larger size kept. After the last sub-step (the world dt back to the step's, so Impact's per-call cap 20 x dt is
//   the step's) every queued hit is replayed in order through the original call, its position / direction back in
//   world space from the car's matrix then. So: the dent (and the deformed hull the next contacts see) lands at the
//   step's end, up to one 30 Hz step (33 ms) after the hit; a contact repeated in both sub-steps dents once (the
//   larger); separate hits all dent. Line "DEFORM-ONCE ...: queued, merged, replayed, steps with hits, most a step".
//   B3NATIVE_DEFORM_ONCE_LOG=1 (log only; with DEFORM_ONCE on or off): Impact's calls in each split step counted (a
//   pass-through hook when DEFORM_ONCE is off); lines "deform steps: v/calls/replayed ..." (32 steps a line, steps
//   with a call only; v = the VBlank count at the step's end), for the step time against the impacts (phases STEPMS).
#ifndef B3NATIVE_PHYS_SUBSTEP_H
#define B3NATIVE_PHYS_SUBSTEP_H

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

#include "b3host/call.h"
#include "platform.h"   // platform::vblank_count (DEFORM-ONCE LOG)

namespace b3native {

class PhysSubstep {
public:
    static constexpr b3host::gaddr kUpdate = 0x001B8F00u;      // CB3PhysicsManager::Update(float): a0 this, f12 dt
    static constexpr b3host::gaddr kWorldDt = 0x0052267Cu;     // the world timer's dt (CGtTimer +0x1C; REALTIME's k x the tick)
    static constexpr b3host::gaddr kIsCrashMode = 0x00131E40u, kGame = 0x004EE040u;   // CB3Game::IsCrashMode(&D_004EE040)
    // CB3PhysicsManager: CB3ActiveBody[1224] at +0x70, 0x30 each (type s8 +0, owner +0xC, interval min +0x10 / max +0x20)
    static constexpr std::uint32_t kBodies = 0x70u, kBodySize = 0x30u, kBodyCount = 0x1CB70u;
    static constexpr unsigned kMaxBodies = 1224;

    static int mode() {
        static const int m = [] {
            const char* e = std::getenv("B3NATIVE_PHYS_SUBSTEP");
            return e && (*e == '1' || *e == '2') && !e[1] ? *e - '0' : 0;
        }();
        return m;
    }
    static bool log_requested() {
        static const bool on = [] { const char* e = std::getenv("B3NATIVE_PHYS_SUBSTEP_LOG"); return e && *e == '1'; }();
        return on;
    }
    static bool requested() { return mode() != 0 || log_requested(); }
    static bool once_log() {
        static const bool on = [] { const char* e = std::getenv("B3NATIVE_DEFORM_ONCE_LOG"); return e && (*e == '1' || *e == '2'); }();
        return on;
    }
    // WHEEL-RESPAWN: B3NATIVE_DEFORM_ONCE_LOG=2 also prints every CB3VehicleDeform::Reset 0x3DAEE0 and Impact call ("deform
    // event: reset|impact v=<VBlank> sub=<the sub-step index, -1 outside the split Update> self=<deform> ...")
    static bool event_log() {
        static const bool on = [] { const char* e = std::getenv("B3NATIVE_DEFORM_ONCE_LOG"); return e && *e == '2'; }();
        return on;
    }
    static constexpr b3host::gaddr kDeformReset = 0x003DAEE0u;   // CB3VehicleDeform::Reset(ess, params)
    // WHEEL-RESPAWN fix (B3NATIVE_PHYS_SUBSTEP_PARTSKIP=1, default 0 until proven). A respawn (CB3RaceCarPhysics::StopCrashing,
    // from the crash director inside Update) calls StopRaceCarBodyPartsCrashing 0x1B2A40: each of the car's flying body parts
    // gets CB3BodyPartPhysics::StopCrashing (+0x4D0 = 1), then the car's deform Reset puts its wheel matrices back to rest.
    // A wheel part's pose IS the car's wheel matrix (Prepare: +0x204 = vehicle +0xCC8[i]); Update 0x334010 skips one call
    // while +0x4D0 is set (and clears it), so the part does not integrate into the reset wheel in that Update -- on the PS2
    // the frame's only one. With sub-steps, the next sub-step is a second Update in the same frame: the flag is spent and
    // the part integrates once more into the car's reset wheel (a reattached wheel 2-19 cm off, held in Road Rage where
    // ImpactRoadRage's +0x47 stops UpdateFlyingBits rebuilding the wheels). Fix: when 0x1B2A40 runs in a sub-step before
    // the last, the active parts (manager +0xE9218 mask, 64 x 0x4E0 at +0xD2900) with +0x4D0 set get it set again before
    // each later sub-step of that step: they skip the whole frame, as on the PS2.
    static constexpr b3host::gaddr kStopParts = 0x001B2A40u;   // CB3PhysicsManager::StopRaceCarBodyPartsCrashing(int)
    static bool partskip_requested() {
        static const bool on = [] { const char* e = std::getenv("B3NATIVE_PHYS_SUBSTEP_PARTSKIP"); return e && *e == '1'; }();
        return on;
    }
    static bool once_requested() {
        static const bool on = [] { const char* e = std::getenv("B3NATIVE_DEFORM_ONCE"); return e && *e == '1'; }();
        return on;
    }
    static constexpr b3host::gaddr kImpact = 0x003DB450u;   // CB3VehicleDeform::Impact(phys, ess, params, id, cat, body, type, pos, dir, size, noRes)
    static constexpr b3host::gaddr kCacheTris = 0x001C5080u;     // CB3RaceCarPhysics::CacheWorldTriangles(int)
    static constexpr b3host::gaddr kResetOnTrack = 0x001BFE80u;  // CB3RaceCarPhysics::ResetOnTrack(bool, CB3RaceCarPhysics*)
    static constexpr b3host::gaddr kCacheFull = 0x004E2704u;     // u8 D_004E2704: the query stopped (cache full)

    bool install(HookTable& hooks) {
        S& s = st();
        s.max_n = std::clamp(env_i("B3NATIVE_PHYS_SUBSTEP_MAX", 2), 2, 8);   // 2: a REALTIME k = 2 step (1/15) as 2 x 1/30 (4 x 1/60 measured +14 ms there)
        s.crash_mode = env_i("B3NATIVE_PHYS_SUBSTEP_CRASHMODE", 0) == 1;
        s.traffic = env_i("B3NATIVE_PHYS_SUBSTEP_TRAFFIC", 0) == 1;
        if (const char* e = std::getenv("B3NATIVE_PHYS_SUBSTEP_MARGIN"); e && *e) s.margin = std::clamp(float(std::atof(e)), 0.0f, 20.0f);
        std::vector<Hook> set;
        if (mode()) set.push_back({kUpdate, HookLayer::kPort, &on_update, &s.next});
        s.once = mode() && once_requested();
        s.ilog = mode() && once_log();
        if (s.once || s.ilog) {
            set.push_back({kImpact, HookLayer::kPort, &on_impact, &s.next_impact});
            if (const char* e = std::getenv("B3NATIVE_DEFORM_ONCE_MERGE"); e && *e) s.merge = std::clamp(float(std::atof(e)), 0.0f, 5.0f);
        }
        if (mode() && event_log()) set.push_back({kDeformReset, HookLayer::kPort, &on_deform_reset, &s.next_dreset});
        s.partskip = mode() && partskip_requested();
        if (s.partskip && !hooks.has_row(kStopParts)) {
            std::fprintf(stderr, "PHYS-SUBSTEP PARTSKIP: 0x%08X has no native row: PARTSKIP off\n", unsigned(kStopParts));
            s.partskip = false;
        }
        if (s.partskip) set.push_back({kStopParts, HookLayer::kPort, &on_stop_parts, &s.next_stop});
        if (log_requested()) {
            set.push_back({kCacheTris, HookLayer::kPort, &on_cache, &s.next_cache});
            set.push_back({kResetOnTrack, HookLayer::kPort, &on_reset, &s.next_reset});
        }
        for (const Hook& h : set)
            if (!hooks.has_row(h.address)) {
                std::fprintf(stderr, "PHYS-SUBSTEP: 0x%08X has no native row: off\n", unsigned(h.address));
                return false;
            }
        std::string error;
        if (!hooks.install("port:phys_substep", set, &error)) {
            std::fprintf(stderr, "PHYS-SUBSTEP: %s: off\n", error.c_str());
            return false;
        }
        s.installed = true;
        if (log_requested())
            std::printf("PHYS-SUBSTEP LOG (B3NATIVE_PHYS_SUBSTEP_LOG 1, log only): the race cars' world-triangle cache 0x1C5080 (full at "
                        "0x60 triangles) and ResetOnTrack 0x1BFE80 counted\n");
        if (!mode()) {
            std::fflush(stdout);
            return true;
        }
        std::printf("PHYS-SUBSTEP on (B3NATIVE_PHYS_SUBSTEP %d, NON-EXACT vs the 1/30 step; the PS2's 1/60 physics): "
                    "CB3PhysicsManager::Update 0x1B8F00 with dt > 1/60 runs n = round(dt x 60) times (max %d) with dt / n, the world "
                    "timer's dt 0x52267C at dt / n meanwhile; %s; Crash Mode %s\n",
                    mode(), s.max_n,
                    mode() == 1 ? "every race step"
                                : (s.traffic ? "only when two live race cars or a race car and traffic could meet"
                                             : "only when two live race cars could meet"),
                    s.crash_mode ? "too (B3NATIVE_PHYS_SUBSTEP_CRASHMODE 1)" : "not");
        if (mode() == 2) std::printf("PHYS-SUBSTEP gate margin %.2f m, traffic %d\n", double(s.margin), s.traffic ? 1 : 0);
        if (s.partskip)
            std::printf("PHYS-SUBSTEP PARTSKIP on (B3NATIVE_PHYS_SUBSTEP_PARTSKIP 1, WHEEL-RESPAWN): body parts stopped by "
                        "StopRaceCarBodyPartsCrashing 0x1B2A40 in a sub-step before the last skip the step's later sub-steps (the "
                        "PS2's one skipped Update a frame)\n");
        if (s.once)
            std::printf("DEFORM-ONCE on (B3NATIVE_DEFORM_ONCE 1, NON-EXACT, owner option 1): CB3VehicleDeform::Impact 0x3DB450 calls in "
                        "the sub-steps queued (car frame), the same contact again within %.2f m merged (larger size), replayed once "
                        "after the last sub-step at the step's dt\n",
                        double(s.merge));
        std::fflush(stdout);
        return true;
    }

    // native_play's VBlank loop
    void vblank(std::uint64_t v) {
        S& s = st();
        if (!s.installed) return;
        if (s.next_line == 0) s.next_line = v + 3600;
        if (v >= s.next_line) {
            s.next_line = v + 3600;
            line(v, "");
        }
        s.vblank = v;
    }
    void report() const {
        if (st().installed) line(st().vblank, " (end)");
    }

private:
    struct S {
        bool installed = false, crash_mode = false, traffic = false;
        int max_n = 2;
        float margin = 1.0f;
        HookEntry next = nullptr, next_cache = nullptr, next_reset = nullptr, next_impact = nullptr, next_dreset = nullptr;
        int sub = -1;   // the running sub-step's index (-1 outside the split Update)
        int n_cur = 0;  // the running split's sub-step count
        // PARTSKIP
        bool partskip = false;
        HookEntry next_stop = nullptr;
        b3host::gaddr skip[64] = {};
        unsigned nskip = 0;
        std::uint64_t stops = 0, stops_mid = 0, parts_held = 0;
        // DEFORM-ONCE
        bool once = false;
        float merge = 1.0f;
        struct Q {
            b3host::gaddr self, phys, ess, params;
            std::uint64_t id;
            int cat, body, type;
            float lp[3], ld[3];   // the hit's position / direction in the car's frame
            float size;
            bool nores;
        };
        Q q[64];
        unsigned nq = 0;
        std::uint64_t q_calls = 0, q_merged = 0, q_replayed = 0, q_direct = 0, q_steps = 0;
        unsigned q_most = 0;
        bool ilog = false;
        unsigned step_calls = 0, step_replayed = 0, nrec = 0;
        std::string recs;
        // LOG: [0] the player, [1] AI racers
        std::uint64_t cache_calls[2] = {}, cache_full[2] = {}, cache_tris[2] = {}, resets[2] = {};
        unsigned cache_max[2] = {};
        std::uint64_t vblank = 0, next_line = 0;
        std::uint64_t calls = 0, split = 0, sub_calls = 0, single_long = 0, gated_off = 0, crash_skip = 0, dt_differs = 0;
        std::uint64_t by_n[9] = {};
        bool in = false;
    };
    static S& st() {
        static S s;
        return s;
    }
    static int env_i(const char* k, int d) {
        const char* e = std::getenv(k);
        return e && *e ? std::atoi(e) : d;
    }
    static b3host::gaddr ptr(b3host::gaddr a) { return b3host::load<std::uint32_t>(a) & 0x01FFFFFFu; }
    struct P {
        float x, y, z;
    };
    static P v3(b3host::gaddr a) { return {b3host::load<float>(a), b3host::load<float>(a + 4u), b3host::load<float>(a + 8u)}; }

    // mode 2: could two live race cars (or a race car and traffic) meet within this step?
    static bool near_pair(b3host::gaddr mgr, float dt) {
        const S& s = st();
        struct B {
            P pos, vel;
            float r;
            bool car;
        };
        B cars[16];
        B others[96];
        unsigned nc = 0, no = 0;
        const unsigned n = std::min<unsigned>(unsigned(std::max(0, b3host::load<std::int32_t>(mgr + kBodyCount))), kMaxBodies);
        for (unsigned i = 0; i < n; ++i) {
            const b3host::gaddr body = mgr + kBodies + kBodySize * i;
            const int type = b3host::load<std::int8_t>(body);
            const bool car = type >= 0 && type < 3;
            if (!car && !(s.traffic && type == 3)) continue;
            const b3host::gaddr owner = ptr(body + 0xCu);
            if (!owner) continue;
            B b;
            const P lo = v3(body + 0x10u), hi = v3(body + 0x20u);
            const float ex = hi.x - lo.x, ey = hi.y - lo.y, ez = hi.z - lo.z;
            if (!(ex >= 0 && ey >= 0 && ez >= 0) || ex > 60.0f || ez > 60.0f) continue;   // not set yet / nonsense
            b.r = 0.5f * std::sqrt(ex * ex + ey * ey + ez * ez);
            b.pos = {0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), 0.5f * (lo.z + hi.z)};
            b.car = car;
            if (car) {
                if (b3host::load<std::int8_t>(owner + 0x210u) != 0) continue;   // a wreck (BodyBodyResponse's, not racing contact)
                b.vel = v3(owner + 0xB0u);
                if (nc < 16) cars[nc++] = b;
            } else {
                b.vel = {0, 0, 0};   // traffic: its interval is the step's; its speed is covered by the margin and 2 dt below
                if (no < 96) others[no++] = b;
            }
        }
        auto meet = [&](const B& a, const B& b) {
            const float dx = a.pos.x - b.pos.x, dy = a.pos.y - b.pos.y, dz = a.pos.z - b.pos.z;
            const float rvx = a.vel.x - b.vel.x, rvy = a.vel.y - b.vel.y, rvz = a.vel.z - b.vel.z;
            // the intervals are last step's: 2 dt of relative motion (the step since, and this one)
            const float reach = a.r + b.r + std::sqrt(rvx * rvx + rvy * rvy + rvz * rvz) * 2.0f * dt + s.margin + (b.car ? 0.0f : 30.0f * 2.0f * dt);
            return dx * dx + dy * dy + dz * dz < reach * reach;
        };
        for (unsigned i = 0; i < nc; ++i) {
            for (unsigned j = i + 1; j < nc; ++j)
                if (meet(cars[i], cars[j])) return true;
            for (unsigned j = 0; j < no; ++j)
                if (meet(cars[i], others[j])) return true;
        }
        return false;
    }

    static void on_update(const b3host::CallArgs& a, b3host::CallResult& r) {
        S& s = st();
        ++s.calls;
        float dt;
        std::memcpy(&dt, &a.fpr[0], sizeof dt);
        if (s.in || !(dt > (1.0f / 60.0f) * 1.05f) || !(dt < 1.0f)) {   // nested (never) / a 1/60 (or shorter) step: as it is
            s.next(a, r);
            return;
        }
        ++s.single_long;
        const std::uint32_t world_dt = b3host::load<std::uint32_t>(kWorldDt);
        if (world_dt != a.fpr[0]) {
            ++s.dt_differs;
            s.next(a, r);
            return;
        }
        if (!s.crash_mode && (b3host::call_guest<int>(kIsCrashMode, kGame) & 0xFF) != 0) {
            ++s.crash_skip;
            s.next(a, r);
            return;
        }
        const b3host::gaddr mgr = a.gpr[0].w[0] & 0x01FFFFFFu;
        if (mode() == 2 && !near_pair(mgr, dt)) {
            ++s.gated_off;
            s.next(a, r);
            return;
        }
        const int n = std::clamp(int(std::lround(dt * 60.0f)), 2, s.max_n);
        const float sub = dt / float(n);
        std::uint32_t sub_bits;
        std::memcpy(&sub_bits, &sub, sizeof sub_bits);
        b3host::CallArgs a2 = a;
        a2.fpr[0] = sub_bits;
        s.in = true;
        s.n_cur = n;
        for (int i = 0; i < n; ++i) {
            b3host::store<std::uint32_t>(kWorldDt, sub_bits);   // (set again: a sub-step's callee could write it)
            s.sub = i;
            for (unsigned k = 0; k < s.nskip; ++k) {   // PARTSKIP: parts stopped in an earlier sub-step skip this one too
                b3host::store<std::uint8_t>(s.skip[k] + 0x4D0u, 1);
                ++s.parts_held;
            }
            s.next(a2, r);
        }
        s.nskip = 0;
        s.sub = -1;
        s.in = false;
        b3host::store<std::uint32_t>(kWorldDt, world_dt);
        if (s.once && s.nq) flush();
        if (s.ilog && s.step_calls) {
            char b[48];
            std::snprintf(b, sizeof b, " %llu/%u/%u", (unsigned long long)b3native::platform::vblank_count(), s.step_calls, s.step_replayed);
            s.recs += b;
            if (++s.nrec >= 32) {
                std::printf("deform steps:%s\n", s.recs.c_str());
                s.recs.clear();
                s.nrec = 0;
            }
        }
        s.step_calls = s.step_replayed = 0;
        ++s.split;
        s.sub_calls += std::uint64_t(n);
        ++s.by_n[n];
    }

    // DEFORM-ONCE: the car's frame from its essentials' matrix (rows r, u, a, p at +0x0 / 0x10 / 0x20 / 0x30)
    struct M { float r[3], u[3], a[3], p[3]; };
    static M mat(b3host::gaddr m) {
        M o;
        for (int k = 0; k < 3; ++k) {
            o.r[k] = b3host::load<float>(m + 4u * k);
            o.u[k] = b3host::load<float>(m + 0x10u + 4u * k);
            o.a[k] = b3host::load<float>(m + 0x20u + 4u * k);
            o.p[k] = b3host::load<float>(m + 0x30u + 4u * k);
        }
        return o;
    }
    static float dot3(const float* x, const float* y) { return x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; }
    using ImpactPlan = b3host::detail::Plan<false, b3host::detail::ret_size<void>(), b3host::gp<void>, b3host::gp<void>, b3host::gp<void>,
                                            b3host::gp<void>, b3host::ps2_ulong, int, int, int, b3host::gp<void>, b3host::gp<void>, float, bool>;
    template <class T, std::size_t I>
    static T arg(const b3host::CallArgs& a) { return b3host::detail::get<T>(a, ImpactPlan::layout.slots[I]); }
    static void on_stop_parts(const b3host::CallArgs& a, b3host::CallResult& r) {
        S& s = st();
        s.next_stop(a, r);
        ++s.stops;
        if (!s.in || s.sub < 0 || s.sub >= s.n_cur - 1) return;   // outside a split / in its last sub-step: as on the PS2
        ++s.stops_mid;
        const b3host::gaddr mgr = a.gpr[0].w[0] & 0x01FFFFFFu;
        const std::uint64_t mask = b3host::load<std::uint64_t>(mgr + 0xE9218u);
        for (unsigned i = 0; i < 64; ++i) {
            if (!(mask & (std::uint64_t(1) << i))) continue;
            const b3host::gaddr part = mgr + 0xD2900u + 0x4E0u * i;
            if (b3host::load<std::uint8_t>(part + 0x4D0u) == 0) continue;
            bool have = false;
            for (unsigned k = 0; k < s.nskip; ++k) have = have || s.skip[k] == part;
            if (!have && s.nskip < 64) s.skip[s.nskip++] = part;
        }
    }
    static void on_deform_reset(const b3host::CallArgs& a, b3host::CallResult& r) {
        S& s = st();
        std::printf("deform event: reset v=%llu sub=%d self=%08x ess=%08x\n", (unsigned long long)b3native::platform::vblank_count(), s.sub,
                    unsigned(a.gpr[0].w[0] & 0x01FFFFFFu), unsigned(a.gpr[1].w[0] & 0x01FFFFFFu));
        s.next_dreset(a, r);
    }
    static void on_impact(const b3host::CallArgs& a, b3host::CallResult& r) {
        S& s = st();
        if (event_log())
            std::printf("deform event: impact v=%llu sub=%d self=%08x phys=%08x type=%d size=%.1f\n",
                        (unsigned long long)b3native::platform::vblank_count(), s.sub, unsigned(arg<b3host::gp<void>, 0>(a).raw & 0x01FFFFFFu),
                        unsigned(arg<b3host::gp<void>, 1>(a).raw & 0x01FFFFFFu), arg<int, 7>(a), double(arg<float, 10>(a)));
        if (!s.in) {
            s.next_impact(a, r);
            return;
        }
        ++s.step_calls;
        if (!s.once) {   // LOG only
            s.next_impact(a, r);
            return;
        }
        ++s.q_calls;
        S::Q e;
        e.self = arg<b3host::gp<void>, 0>(a).raw & 0x01FFFFFFu;
        e.phys = arg<b3host::gp<void>, 1>(a).raw;
        e.ess = arg<b3host::gp<void>, 2>(a).raw;
        e.params = arg<b3host::gp<void>, 3>(a).raw;
        e.id = std::uint64_t(arg<b3host::ps2_ulong, 4>(a));
        e.cat = arg<int, 5>(a);
        e.body = arg<int, 6>(a);
        e.type = arg<int, 7>(a);
        const b3host::gaddr pp = arg<b3host::gp<void>, 8>(a).raw & 0x01FFFFFFu, dp = arg<b3host::gp<void>, 9>(a).raw & 0x01FFFFFFu;
        e.size = arg<float, 10>(a);
        e.nores = arg<bool, 11>(a);
        const b3host::gaddr essm = e.ess & 0x01FFFFFFu;
        if (!essm || !pp || !dp || s.nq >= 64) {   // nothing to place it by / full: run it now
            ++s.q_direct;
            s.next_impact(a, r);
            return;
        }
        const M m = mat(essm);
        const float w[3] = {b3host::load<float>(pp) - m.p[0], b3host::load<float>(pp + 4u) - m.p[1], b3host::load<float>(pp + 8u) - m.p[2]};
        const float d[3] = {b3host::load<float>(dp), b3host::load<float>(dp + 4u), b3host::load<float>(dp + 8u)};
        e.lp[0] = dot3(w, m.r); e.lp[1] = dot3(w, m.u); e.lp[2] = dot3(w, m.a);
        e.ld[0] = dot3(d, m.r); e.ld[1] = dot3(d, m.u); e.ld[2] = dot3(d, m.a);
        for (unsigned i = 0; i < s.nq; ++i) {
            S::Q& o = s.q[i];
            if (o.self != e.self || o.type != e.type) continue;
            const float dx = o.lp[0] - e.lp[0], dy = o.lp[1] - e.lp[1], dz = o.lp[2] - e.lp[2];
            if (dx * dx + dy * dy + dz * dz <= s.merge * s.merge) {   // the same contact again (the next sub-step)
                ++s.q_merged;
                if (e.size > o.size) o = e;
                return;
            }
        }
        s.q[s.nq++] = e;
    }
    static void flush() {
        S& s = st();
        const unsigned n = s.nq;
        s.nq = 0;
        ++s.q_steps;
        s.q_most = std::max(s.q_most, n);
        for (unsigned i = 0; i < n; ++i) {
            const S::Q& e = s.q[i];
            const M m = mat(e.ess & 0x01FFFFFFu);
            struct alignas(16) V4 { float x, y, z, w; };
            b3host::GuestLocal<V4> pos, dir;
            for (int k = 0; k < 3; ++k) {
                (&(*pos).x)[k] = m.p[k] + e.lp[0] * m.r[k] + e.lp[1] * m.u[k] + e.lp[2] * m.a[k];
                (&(*dir).x)[k] = e.ld[0] * m.r[k] + e.ld[1] * m.u[k] + e.ld[2] * m.a[k];
            }
            (*pos).w = 1.0f;
            (*dir).w = 0.0f;
            ++s.q_replayed;
            ++s.step_replayed;
            b3host::call_guest<void>(kImpact, b3host::gp<void>::from_raw(e.self), b3host::gp<void>::from_raw(e.phys),
                                     b3host::gp<void>::from_raw(e.ess), b3host::gp<void>::from_raw(e.params), b3host::ps2_ulong(e.id), e.cat,
                                     e.body, e.type, b3host::gp<void>::from_raw(pos.addr()), b3host::gp<void>::from_raw(dir.addr()), e.size,
                                     e.nores);
        }
    }

    static int who(b3host::gaddr veh) {   // 0 the player, 1 an AI racer, -1 other (CB3RaceCar +0x1914)
        if (!veh) return -1;
        const b3host::gaddr car = ptr(veh + 0x13F4u);
        if (!car) return -1;
        const int m = b3host::load<std::int32_t>(car + 0x1914u);
        return m == 0 ? 0 : m == 1 ? 1 : -1;
    }
    static void on_cache(const b3host::CallArgs& a, b3host::CallResult& r) {
        S& s = st();
        const b3host::gaddr veh = a.gpr[0].w[0] & 0x01FFFFFFu;
        s.next_cache(a, r);
        const int w = who(veh);
        if (w < 0) return;
        ++s.cache_calls[w];
        if (b3host::load<std::uint8_t>(kCacheFull)) ++s.cache_full[w];
        if (const b3host::gaddr c = ptr(veh + 0x200u)) {
            const unsigned n = unsigned(b3host::load<std::int32_t>(c));
            s.cache_tris[w] += n;
            s.cache_max[w] = std::max(s.cache_max[w], n);
        }
    }
    static void on_reset(const b3host::CallArgs& a, b3host::CallResult& r) {
        S& s = st();
        const int w = who(a.gpr[0].w[0] & 0x01FFFFFFu);
        if (w >= 0) ++s.resets[w];
        s.next_reset(a, r);
    }
    static void line(std::uint64_t v, const char* tag) {
        const S& s = st();
        if (log_requested())
            std::printf("PHYS-SUBSTEP cache at VBlank %llu%s: player calls %llu, full %llu, tris avg %.1f max %u, ResetOnTrack %llu | AI "
                        "racers calls %llu, full %llu, tris avg %.1f max %u, ResetOnTrack %llu\n",
                        (unsigned long long)v, tag, (unsigned long long)s.cache_calls[0], (unsigned long long)s.cache_full[0],
                        s.cache_calls[0] ? double(s.cache_tris[0]) / double(s.cache_calls[0]) : 0.0, s.cache_max[0],
                        (unsigned long long)s.resets[0], (unsigned long long)s.cache_calls[1], (unsigned long long)s.cache_full[1],
                        s.cache_calls[1] ? double(s.cache_tris[1]) / double(s.cache_calls[1]) : 0.0, s.cache_max[1],
                        (unsigned long long)s.resets[1]);
        if (!mode()) {
            std::fflush(stdout);
            return;
        }
        std::printf("PHYS-SUBSTEP at VBlank %llu%s: Update calls %llu, over 1/60 %llu: split %llu (n=2 %llu, 3 %llu, 4 %llu, 5+ %llu; "
                    "sub-steps %llu), gate off %llu, Crash Mode %llu, dt differs %llu\n",
                    (unsigned long long)v, tag, (unsigned long long)s.calls, (unsigned long long)s.single_long,
                    (unsigned long long)s.split, (unsigned long long)s.by_n[2], (unsigned long long)s.by_n[3],
                    (unsigned long long)s.by_n[4], (unsigned long long)(s.by_n[5] + s.by_n[6] + s.by_n[7] + s.by_n[8]),
                    (unsigned long long)s.sub_calls, (unsigned long long)s.gated_off, (unsigned long long)s.crash_skip,
                    (unsigned long long)s.dt_differs);
        if (s.partskip)
            std::printf("PARTSKIP at VBlank %llu%s: StopRaceCarBodyPartsCrashing calls %llu, in a sub-step before the last %llu, part "
                        "skips added %llu\n",
                        (unsigned long long)v, tag, (unsigned long long)s.stops, (unsigned long long)s.stops_mid,
                        (unsigned long long)s.parts_held);
        if (s.once)
            std::printf("DEFORM-ONCE at VBlank %llu%s: Impact calls in sub-steps %llu: merged %llu, replayed %llu (run at once %llu), steps "
                        "with hits %llu, most a step %u\n",
                        (unsigned long long)v, tag, (unsigned long long)s.q_calls, (unsigned long long)s.q_merged,
                        (unsigned long long)s.q_replayed, (unsigned long long)s.q_direct, (unsigned long long)s.q_steps, s.q_most);
        std::fflush(stdout);
    }
};

}  // namespace b3native

#endif
