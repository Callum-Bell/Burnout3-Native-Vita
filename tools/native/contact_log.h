// contact_log.h -- D1 (reported: driving into AI cars, they sometimes pass through a little with no collision).
//   Where: port hooks on CB3PhysicsManager::Update 0x1B8F00
//   with AllowCollision and the 0x100 pair cap, the pair loop, then every body's integration) and on
//   CB3PhysicsManager::CollideAndRespondPair 0x1B7220 (one call a broad-phase pair; on top of SPEC_HULL's / RESPOND's).
//   At Update's entry each race-car body's pose
//   velocity +0xB0) is read; the pair hook records, for each race-car pair
//   DoCollideHullToHull 0x2B8920 found a contact), the normal +0x10, and whether RaceCarRaceCarResponse changed either
//   car's impulse accumulator +0x110 (the restitution impulse: only when lrImpulse > 0) or position correction +0x130.
//   ground plane (axes: both hulls' side faces, |n.y| < 0.7; the vertices projected; the y ranges must meet as well):
//   depth = the smallest overlap; the axis as the fix's below.
//     AllowCollision  not in the pair list, and AllowCollision 0x1B4810
//     broadphase      not in the pair list otherwise: "aabb apart"
//                     hull is outside its box), "pair cap" (+0xE9210 at 0x100), else "sweep (a miss)"
//     height apart    any of the above but the centres 1 m or more apart in height
//   Lines: "contact_log: VBlank N step S dt D ms: car i (type t) x car j (type u)
//   B3NATIVE_CONTACT_LOG_EVENT_MIN (m, default 0.05) or more (at most B3NATIVE_CONTACT_LOG_MAX lines, default 300)
#ifndef B3NATIVE_CONTACT_LOG_H
#define B3NATIVE_CONTACT_LOG_H

#include "b3host/call.h"
#include "hook_table.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace b3native {

class ContactLog {
public:
    static constexpr b3host::gaddr kUpdate = 0x001B8F00u;          // CB3PhysicsManager::Update(float)
    static constexpr b3host::gaddr kCollidePair = 0x001B7220u;     // CB3PhysicsManager::CollideAndRespondPair(CB3CollidingPair*)
    static constexpr b3host::gaddr kRaceCarResponse = 0x001B6380u; // CB3PhysicsManager::RaceCarRaceCarResponse(CB3CollidingPair*)
    static constexpr b3host::gaddr kCollideBodyHulls = 0x002B9520u;   // CB3ConvexHullCollide::CollideBodyHulls(params, a, b, bool)
    static constexpr b3host::gaddr kDt = 0x0052267Cu;              // the world timer's dt (k x the tick)
    // CB3PhysicsManager
    static constexpr std::uint32_t kBodies = 0x70u, kBodySize = 0x30u, kBodyCount = 0x1CB70u, kPairCount = 0xE9210u;
    static constexpr unsigned kMaxBodies = 1224;

    static int log_mode() {
        const char* e = std::getenv("B3NATIVE_CONTACT_LOG");
        return e && *e == '1' && !e[1] ? 1 : 0;
    }
    static int fix_mode() {
        const char* e = std::getenv("B3NATIVE_CARCOL_FIX");
        return e && *e == '1' && !e[1] ? 1 : 0;
    }
    static bool requested() { return log_mode() || fix_mode(); }

    bool install(HookTable& hooks) {
        S& s = st();
        s.log = log_mode() != 0;
        s.fix = fix_mode() != 0;
        s.min = env_f("B3NATIVE_CONTACT_LOG_MIN", 0.02f);
        s.event_min = env_f("B3NATIVE_CONTACT_LOG_EVENT_MIN", 0.05f);
        s.max_lines = unsigned(env_f("B3NATIVE_CONTACT_LOG_MAX", 300.0f));
        s.fix_min = env_f("B3NATIVE_CARCOL_FIX_MIN", 0.25f);
        std::vector<Hook> set;
        if (s.log) {
            set.push_back({kUpdate, HookLayer::kPort, &on_update, &s.next_update});
            set.push_back({kCollidePair, HookLayer::kPort, &on_pair, &s.next_pair});
        }
        if (s.fix) {
            set.push_back({kRaceCarResponse, HookLayer::kPort, &on_rcrc, &s.next_rcrc});
            set.push_back({kCollideBodyHulls, HookLayer::kPort, &on_hulls, &s.next_hulls});
        }
        for (const Hook& h : set)
            if (!hooks.has_row(h.address)) {
                std::fprintf(stderr, "contact_log: 0x%08X has no native row: off\n", unsigned(h.address));
                return false;
            }
        std::string error;
        if (!hooks.install("port:contact_log", set, &error)) {
            std::fprintf(stderr, "contact_log: %s: off\n", error.c_str());
            s.log = s.fix = false;
            return false;
        }
        s.installed = true;
        if (s.log)
            std::printf("contact_log: on (B3NATIVE_CONTACT_LOG 1, log only: CB3PhysicsManager::Update 0x1B8F00 and CollideAndRespondPair "
                        "0x1B7220 wrapped, reads only): race-car pairs overlapping by %.3f m or more without a response, events from %.3f m "
                        "(at most %u lines)\n",
                        double(s.min), double(s.event_min), s.max_lines);
        if (s.fix)
            std::printf("contact_log: CARCOL FIX on (B3NATIVE_CARCOL_FIX 1, NON-EXACT): in RaceCarRaceCarResponse 0x1B6380, a race-car "
                        "hull overlap of %.3f m or more that CollideBodyHulls 0x2B9520 loses or flips takes the separating-axis "
                        "contact\n",
                        double(s.fix_min));
        std::fflush(stdout);
        return true;
    }

    // native_play's VBlank loop
    void vblank(std::uint64_t v) {
        S& s = st();
        s.vblank = v;
        if (s.installed && s.steps_window > 0 && v >= s.next_summary) {
            s.next_summary = v + 1800;
            summary("summary (1800 VBlanks)");
            s.steps_window = 0;
        } else if (s.next_summary == 0) {
            s.next_summary = v + 1800;
        }
    }
    void report() const {
        if (st().installed) summary("summary at the end");
    }

private:
    struct V3 {
        float x = 0, y = 0, z = 0;
    };
    static V3 add(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
    static V3 sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
    static V3 mul(V3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
    static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    static float len(V3 a) { return std::sqrt(dot(a, a)); }
    struct Mat {
        V3 r, u, a, p;
    };
    static b3host::gaddr ptr(b3host::gaddr a) { return b3host::load<std::uint32_t>(a) & 0x01FFFFFFu; }
    static V3 v3(b3host::gaddr a) { return {b3host::load<float>(a), b3host::load<float>(a + 4u), b3host::load<float>(a + 8u)}; }
    static void put_v3(b3host::gaddr a, V3 v) {
        b3host::store<float>(a, v.x);
        b3host::store<float>(a + 4u, v.y);
        b3host::store<float>(a + 8u, v.z);
    }
    static Mat mat(b3host::gaddr m) { return {v3(m), v3(m + 0x10u), v3(m + 0x20u), v3(m + 0x30u)}; }
    static V3 xvec(const Mat& m, V3 v) { return add(add(mul(m.r, v.x), mul(m.u, v.y)), mul(m.a, v.z)); }
    static float env_f(const char* k, float d) {
        const char* e = std::getenv(k);
        return e && *e ? float(std::atof(e)) : d;
    }

    // a race car's step-start state (the CB3RaceCarPhysics)
    struct Car {
        b3host::gaddr body = 0, veh = 0;
        int index = -1, type = 0, slot = -1;
        bool player = false;            // CB3RaceCar +0x1914 == 0 (car_jerk.h)
        int f20e = 0, f216 = 0, f1353 = 0;   // AllowCollision's flags (CB3RaceCarPhysics +0x20E, +0x216, +0x1353) at the step's start
        Mat m;
        V3 vel;
        b3host::gaddr hull = 0;
        V3 lo, hi;   // the body's interval (read after the sweep)
    };
    static bool read_car(b3host::gaddr veh, Car& c) {
        if (!veh) return false;
        const b3host::gaddr m = ptr(veh + 0x204u), h = ptr(veh + 0x208u);
        if (!m || !h) return false;
        c.veh = veh;
        c.m = mat(m);
        c.vel = v3(veh + 0xB0u);
        c.hull = h;
        if (const b3host::gaddr car = ptr(veh + 0x13F4u)) {
            c.slot = b3host::load<std::uint8_t>(car + 0x19ACu);
            c.player = b3host::load<std::int32_t>(car + 0x1914u) == 0;
        }
        c.f20e = b3host::load<std::uint8_t>(veh + 0x20Eu);
        c.f216 = b3host::load<std::int8_t>(veh + 0x216u);
        c.f1353 = b3host::load<std::uint8_t>(veh + 0x1353u);
        return true;
    }

    // the separating-axis test of the two hulls on the ground plane (the step-start poses); depth 0: apart. axis: from
    // A to B as they stood one step earlier (pos - v dt)
    struct Sat {
        float depth = 0;
        V3 axis;
        float lo_a = 0, hi_a = 0, lo_b = 0, hi_b = 0;   // the projections on the axis (unoriented)
        float dy = 0;   // |A's centre y - B's|: >= kHeightApart, one car is above the other (a wreck tumbling /
                        // landing, an airborne car)
    };
    static void world_hull(const Car& c, std::vector<V3>& verts, std::vector<V3>& axes) {
        verts.clear();
        const unsigned nv = std::min<unsigned>(b3host::load<std::uint8_t>(c.hull + 0x18u), 32u);
        const unsigned np = std::min<unsigned>(b3host::load<std::uint8_t>(c.hull + 0x19u), 64u);
        const b3host::gaddr pv = ptr(c.hull + 0x8u), pp = ptr(c.hull + 0x4u);
        if (!pv || !pp) return;
        for (unsigned i = 0; i < nv; ++i) verts.push_back(add(xvec(c.m, v3(pv + 16u * i)), c.m.p));
        for (unsigned i = 0; i < np; ++i) {
            const V3 n = xvec(c.m, v3(pp + 16u * i));
            if (std::fabs(n.y) >= 0.7f) continue;   // roof / floor faces
            V3 f{n.x, 0, n.z};
            const float l = len(f);
            if (l < 1e-4f) continue;
            axes.push_back(mul(f, 1.0f / l));
        }
    }
    static Sat sat(const Car& a, const Car& b, float dt) {
        Sat r;
        std::vector<V3> va, vb, axes;
        world_hull(a, va, axes);
        world_hull(b, vb, axes);
        if (va.empty() || vb.empty() || axes.empty()) return r;
        auto range = [](const std::vector<V3>& vs, V3 n, float& lo, float& hi) {
            lo = hi = dot(vs[0], n);
            for (const V3& v : vs) {
                const float d = dot(v, n);
                lo = std::min(lo, d);
                hi = std::max(hi, d);
            }
        };
        float ya0, ya1, yb0, yb1;
        range(va, {0, 1, 0}, ya0, ya1);
        range(vb, {0, 1, 0}, yb0, yb1);
        if (ya1 <= yb0 || yb1 <= ya0) return r;
        // depth: the least overlap now. The axis: the one the pair was apart on one step back (the largest gap with
        // each car moved back by its velocity x dt: where the contact came through), else the least overlap's
        const V3 da = mul(a.vel, dt), db = mul(b.vel, dt);
        float best = 1e30f, gap = 0;
        int gap_side = 0;
        bool have_gap = false;
        V3 best_axis, gap_axis;
        float bl[4] = {}, gl[4] = {};
        for (const V3& n : axes) {
            float a0, a1, b0, b1;
            range(va, n, a0, a1);
            range(vb, n, b0, b1);
            const float o = std::min(a1 - b0, b1 - a0);
            if (o <= 0) return r;   // separated
            if (o < best) {
                best = o;
                best_axis = n;
                bl[0] = a0, bl[1] = a1, bl[2] = b0, bl[3] = b1;
            }
            const float sa = dot(da, n), sb = dot(db, n);
            const float g1 = (b0 - sb) - (a1 - sa), g2 = (a0 - sa) - (b1 - sb);   // one step back: B ahead of A / A ahead of B
            if (std::max(g1, g2) > gap) {
                gap = std::max(g1, g2);
                have_gap = true;
                gap_axis = n;
                gap_side = g1 >= g2 ? 1 : -1;
                gl[0] = a0, gl[1] = a1, gl[2] = b0, gl[3] = b1;
            }
        }
        r.depth = best;
        r.dy = std::fabs(a.m.p.y - b.m.p.y);
        const float* l = have_gap ? gl : bl;
        r.axis = have_gap ? gap_axis : best_axis;
        r.lo_a = l[0], r.hi_a = l[1], r.lo_b = l[2], r.hi_b = l[3];
        float side = have_gap ? float(gap_side) : dot(sub(sub(b.m.p, db), sub(a.m.p, da)), r.axis);
        if (side == 0) side = dot(sub(b.m.p, a.m.p), r.axis);
        if (side < 0) {
            r.axis = mul(r.axis, -1.0f);
            std::swap(r.lo_a, r.hi_a);
            r.lo_a = -r.lo_a, r.hi_a = -r.hi_a;
            std::swap(r.lo_b, r.hi_b);
            r.lo_b = -r.lo_b, r.hi_b = -r.hi_b;
        }
        return r;
    }

    struct PairRec {
        b3host::gaddr a = 0, b = 0;   // bodies as the pair held them at the call
        bool contact = false, impulse = false, push = false;
        V3 normal;
    };
    static constexpr std::size_t kDepthCap = 50000;   // depth samples kept a kind
    static constexpr float kHeightApart = 1.0f;
    enum Stage { kOk = 0, kNoImpulse, kFlipped, kHullNone, kSweep, kAabb, kCap, kAllowKin, kAllowGhost, kAllow216, kHeight, kStages };
    static const char* stage_name(int s) {
        static const char* const n[kStages] = {"ok", "contact, no impulse", "contact, normal flipped: no impulse", "hull test: no contact",
                                               "broadphase: sweep (a miss)", "broadphase: aabb apart", "broadphase: pair cap",
                                               "AllowCollision: both +0x20E 1", "AllowCollision: +0x1353 bit 2", "AllowCollision: +0x216 -1",
                                               "height apart (>= 1 m: a wreck / airborne car)"};
        return n[s];
    }
    struct S {
        bool installed = false, log = false, fix = false;
        float min = 0.02f, event_min = 0.05f, fix_min = 0.25f;
        unsigned max_lines = 300, lines = 0;
        HookEntry next_update = nullptr, next_pair = nullptr, next_rcrc = nullptr, next_hulls = nullptr;
        std::uint64_t vblank = 0, next_summary = 0, steps = 0, steps_window = 0;
        std::uint64_t dt_n[4] = {};   // 1/60, 1/30, 1/15, other
        std::uint64_t stage_n[kStages] = {}, near_n[kStages] = {};   // near: the player's car, or within 60 m of it
        V3 player_pos;
        bool have_player = false;
        std::vector<float> ok_depth, bad_depth;
        std::map<std::pair<int, int>, unsigned> run;   // consecutive bad steps a pair
        std::uint64_t runs2 = 0;
        unsigned run_max = 0;
        std::vector<Car> cars;
        std::vector<PairRec> pairs;
        bool in_update = false;
        // the fix
        bool in_rcrc = false;
        std::uint64_t fix_seen = 0, fix_lost = 0, fix_flip = 0;
    };
    static S& st() {
        static S s;
        return s;
    }

    static void on_update(const b3host::CallArgs& a, b3host::CallResult& r) {
        S& s = st();
        const b3host::gaddr mgr = a.gpr[0].w[0] & 0x01FFFFFFu;
        const float dt = b3host::load<float>(kDt);
        s.cars.clear();
        s.pairs.clear();
        const unsigned n = std::min<unsigned>(unsigned(std::max(0, b3host::load<std::int32_t>(mgr + kBodyCount))), kMaxBodies);
        for (unsigned i = 0; i < n; ++i) {
            const b3host::gaddr body = mgr + kBodies + kBodySize * i;
            const int type = b3host::load<std::int8_t>(body);
            if (type < 0 || type >= 3) continue;
            Car c;
            if (!read_car(ptr(body + 0xCu), c)) continue;
            c.body = body;
            c.index = int(i);
            c.type = type;
            s.cars.push_back(c);
        }
        s.in_update = true;
        s.next_update(a, r);
        s.in_update = false;
        ++s.steps;
        ++s.steps_window;
        const float k = dt * 60.0f;
        s.dt_n[k > 0.9f && k < 1.1f ? 0 : k > 1.9f && k < 2.1f ? 1 : k > 3.9f && k < 4.1f ? 2 : 3]++;
        const int npairs = b3host::load<std::int32_t>(mgr + kPairCount);
        s.have_player = false;
        for (const Car& c : s.cars)
            if (c.player) s.player_pos = c.m.p, s.have_player = true;
        for (Car& c : s.cars) {
            c.lo = v3(c.body + 0x10u);
            c.hi = v3(c.body + 0x20u);
        }
        for (std::size_t i = 0; i < s.cars.size(); ++i)
            for (std::size_t j = i + 1; j < s.cars.size(); ++j) judge(s, s.cars[i], s.cars[j], dt, npairs);
    }
    static void judge(S& s, const Car& A, const Car& B, float dt, int npairs) {
        const std::pair<int, int> key{A.index, B.index};
        const Sat q = sat(A, B, dt);
        if (q.depth < s.min) {
            s.run.erase(key);
            return;
        }
        const PairRec* p = nullptr;
        for (const PairRec& x : s.pairs)
            if ((x.a == A.body && x.b == B.body) || (x.a == B.body && x.b == A.body)) p = &x;
        const V3 rel = sub(A.vel, B.vel);
        const float closing = dot(rel, q.axis);   // > 0: A closing on B along the axis (m/s)
        int stage;
        if (p) {
            if (!p->contact) stage = kHullNone;
            else if (p->impulse || closing < 0.5f) stage = kOk;   // no impulse is right for a pair already parting
            else {
                // the pair's normal points from its body a to b: turn it to A -> B
                const V3 n = p->a == A.body ? p->normal : mul(p->normal, -1.0f);
                stage = dot(n, q.axis) < 0 ? kFlipped : kNoImpulse;
            }
        } else {
            const bool meet = A.lo.x < B.hi.x && B.lo.x < A.hi.x && A.lo.z < B.hi.z && B.lo.z < A.hi.z && A.lo.y < B.hi.y && B.lo.y < A.hi.y;
            // AllowCollision 0x1B4810 for two race cars (its generated statements): both +0x20E == 1, either +0x1353 &
            // 4, either +0x216 == -1 -> no pair (the game's own rule)
            stage = !meet                                ? kAabb
                    : A.f20e == 1 && B.f20e == 1         ? kAllowKin
                    : (A.f1353 & 4) || (B.f1353 & 4)   ? kAllowGhost
                    : A.f216 == -1 || B.f216 == -1       ? kAllow216
                    : npairs >= 0x100                   ? kCap
                                                        : kSweep;
        }
        if (stage != kOk && stage < kAllowKin && q.dy >= kHeightApart) stage = kHeight;
        const bool near = A.player || B.player || (s.have_player && std::min(len(sub(A.m.p, s.player_pos)), len(sub(B.m.p, s.player_pos))) < 60.0f);
        s.stage_n[stage]++;
        if (near) s.near_n[stage]++;
        if (stage == kOk) {
            if (s.ok_depth.size() < kDepthCap) s.ok_depth.push_back(q.depth);
            s.run.erase(key);
            return;
        }
        if (stage >= kAllowKin) {   // the game's own refusal (retail) or apart in height
            s.run.erase(key);
            return;
        }
        if (s.bad_depth.size() < kDepthCap) s.bad_depth.push_back(q.depth);
        const unsigned run = ++s.run[key];
        if (run == 2) ++s.runs2;
        s.run_max = std::max(s.run_max, run);
        if (q.depth < s.event_min || s.lines >= s.max_lines || !near) return;   // event lines: pairs at the player only
        ++s.lines;
        std::printf("contact_log: VBlank %llu step %llu dt %.2f ms: car %d (type %d, slot %d) x car %d (type %d, slot %d): depth %.3f m axis "
                    "(%.2f, %.2f) | A pos (%.2f, %.2f, %.2f) speed %.0f km/h | B pos (%.2f, %.2f, %.2f) speed %.0f km/h | closing %.0f km/h "
                    "(%.3f m a step) | %s | run %u\n",
                    static_cast<unsigned long long>(s.vblank), static_cast<unsigned long long>(s.steps), double(dt) * 1000.0, A.index, A.type,
                    A.slot, B.index, B.type, B.slot, double(q.depth), double(q.axis.x), double(q.axis.z), double(A.m.p.x), double(A.m.p.y),
                    double(A.m.p.z), double(len(A.vel)) * 3.6, double(B.m.p.x), double(B.m.p.y), double(B.m.p.z), double(len(B.vel)) * 3.6,
                    double(closing) * 3.6, double(closing * dt), stage_name(stage), run);
        std::fflush(stdout);
    }
    static void on_pair(const b3host::CallArgs& a, b3host::CallResult& r) {
        S& s = st();
        const b3host::gaddr pair = a.gpr[1].w[0] & 0x01FFFFFFu;
        const b3host::gaddr ba = ptr(pair + 0x24u), bb = ptr(pair + 0x28u);
        const bool race = s.in_update && ba && bb && unsigned(b3host::load<std::int8_t>(ba)) < 3u && unsigned(b3host::load<std::int8_t>(bb)) < 3u;
        if (!race) {
            s.next_pair(a, r);
            return;
        }
        const b3host::gaddr va = ptr(ba + 0xCu), vb = ptr(bb + 0xCu);
        auto words = [](b3host::gaddr v, std::uint32_t off, std::uint32_t (&w)[3]) {
            for (int i = 0; i < 3; ++i) w[i] = v ? b3host::load<std::uint32_t>(v + off + 4u * i) : 0u;
        };
        std::uint32_t ia0[3], ib0[3], ca0[3], cb0[3], ia1[3], ib1[3], ca1[3], cb1[3];
        words(va, 0x110u, ia0), words(vb, 0x110u, ib0), words(va, 0x130u, ca0), words(vb, 0x130u, cb0);
        s.next_pair(a, r);
        words(va, 0x110u, ia1), words(vb, 0x110u, ib1), words(va, 0x130u, ca1), words(vb, 0x130u, cb1);
        PairRec p;
        p.a = ptr(pair + 0x24u);   // after the call (an arm may swap a / b; the normal is a -> b then)
        p.b = ptr(pair + 0x28u);
        p.contact = b3host::load<std::uint8_t>(pair + 0x2Cu) != 0;
        p.normal = v3(pair + 0x10u);
        p.impulse = std::memcmp(ia0, ia1, sizeof ia0) != 0 || std::memcmp(ib0, ib1, sizeof ib0) != 0;
        p.push = std::memcmp(ca0, ca1, sizeof ca0) != 0 || std::memcmp(cb0, cb1, sizeof cb0) != 0;
        s.pairs.push_back(p);
    }

    // ---- the fix (B3NATIVE_CARCOL_FIX=1) ----
    static void on_rcrc(const b3host::CallArgs& a, b3host::CallResult& r) {
        S& s = st();
        const bool was = s.in_rcrc;
        s.in_rcrc = true;
        s.next_rcrc(a, r);
        s.in_rcrc = was;
    }
    static void on_hulls(const b3host::CallArgs& a, b3host::CallResult& r) {
        S& s = st();
        s.next_hulls(a, r);
        if (!s.in_rcrc) return;
        // the params are RaceCarRaceCarResponse's local lHullColParams: under native mode's MEM stage (the Vita eboot)
        // a GuestLocal in the host-local arena past main RAM (b3host/host.h kArenaBase, guest 0x02010000..)
        const b3host::gaddr prm = a.gpr[0].w[0] & 0x1FFFFFFFu, va = a.gpr[1].w[0] & 0x01FFFFFFu, vb = a.gpr[2].w[0] & 0x01FFFFFFu;
        Car A, B;
        if (!prm || prm + 0x210u > b3host::arena_limit() || !read_car(va, A) || !read_car(vb, B)) return;
        const float dt = b3host::load<float>(kDt);
        const Sat q = sat(A, B, dt);
        if (q.depth < s.fix_min || q.dy >= kHeightApart) return;
        ++s.fix_seen;
        const bool hit = (r.v0.w[0] & 0xFFu) != 0;
        if (hit) {
            V3 n = v3(prm + 0x1F0u);
            n.y = 0;
            const float l = len(n);
            if (l > 1e-4f && dot(mul(n, 1.0f / l), q.axis) >= 0.34f) return;   // the game's contact stands
            ++s.fix_flip;
        } else {
            ++s.fix_lost;
        }
        // the separating-axis contact: normal A -> B, the point on the centre line in the middle of the overlap
        const V3 pa = A.m.p, pb = B.m.p;
        const V3 mid = mul(add(pa, pb), 0.5f);
        const float centre = (q.hi_a + q.lo_b) * 0.5f;
        const V3 point = add(mid, mul(q.axis, centre - dot(mid, q.axis)));
        const float push = std::min(std::max(q.hi_a - q.lo_b, q.depth), 3.0f) * 0.5f;
        put_v3(prm + 0x1F0u, q.axis);
        put_v3(prm + 0x200u, point);
        put_v3(prm + 0x60u, sub(pa, mul(q.axis, push)));
        put_v3(prm + 0x150u, add(pb, mul(q.axis, push)));
        b3host::store<std::int32_t>(prm + 0x1E4u, 1);
        r.v0 = u_long128{};
        r.v0.w[0] = 1u;
    }

    static float pct(std::vector<float> v, double p) {
        if (v.empty()) return 0;
        const std::size_t i = std::min(v.size() - 1, std::size_t(p * double(v.size() - 1) + 0.5));
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(i), v.end());
        return v[i];
    }
    static void summary(const char* what) {
        const S& s = st();
        std::uint64_t bad = 0;
        for (int i = 1; i < kAllowKin; ++i) bad += s.stage_n[i];   // AllowCollision's refusals (retail) apart
        std::printf("contact_log: VBlank %llu: %s: %llu physics steps (dt 1/60 %llu, 1/30 %llu, 1/15 %llu, other %llu); race-car pair-steps "
                    "overlapping >= %.3f m: ok %llu (depth p50 %.3f p95 %.3f max %.3f m), without a response %llu (depth p50 %.3f max %.3f m: "
                    "no impulse %llu, normal flipped %llu, hull none %llu, sweep %llu, aabb apart %llu, pair cap %llu); AllowCollision refusals "
                    "(retail) %llu; height apart (wrecks / airborne, not a miss) %llu; runs of 2+ steps %llu (longest %u); event lines %u; CARCOL FIX %s (engaged %llu: lost %llu, flipped %llu)\n",
                    static_cast<unsigned long long>(s.vblank), what, static_cast<unsigned long long>(s.steps),
                    static_cast<unsigned long long>(s.dt_n[0]), static_cast<unsigned long long>(s.dt_n[1]), static_cast<unsigned long long>(s.dt_n[2]),
                    static_cast<unsigned long long>(s.dt_n[3]), double(s.min), static_cast<unsigned long long>(s.stage_n[kOk]),
                    double(pct(s.ok_depth, 0.5)), double(pct(s.ok_depth, 0.95)), double(pct(s.ok_depth, 1.0)), static_cast<unsigned long long>(bad),
                    double(pct(s.bad_depth, 0.5)), double(pct(s.bad_depth, 1.0)), static_cast<unsigned long long>(s.stage_n[kNoImpulse]),
                    static_cast<unsigned long long>(s.stage_n[kFlipped]), static_cast<unsigned long long>(s.stage_n[kHullNone]),
                    static_cast<unsigned long long>(s.stage_n[kSweep]), static_cast<unsigned long long>(s.stage_n[kAabb]),
                    static_cast<unsigned long long>(s.stage_n[kCap]),
                    static_cast<unsigned long long>(s.stage_n[kAllowKin] + s.stage_n[kAllowGhost] + s.stage_n[kAllow216]),
                    static_cast<unsigned long long>(s.stage_n[kHeight]),
                    static_cast<unsigned long long>(s.runs2), s.run_max, s.lines,
                    s.fix ? "on" : "off", static_cast<unsigned long long>(s.fix_lost + s.fix_flip), static_cast<unsigned long long>(s.fix_lost),
                    static_cast<unsigned long long>(s.fix_flip));
        std::string by;   // every stage, all / near the player
        for (int i = 0; i < kStages; ++i) {
            char b[128];
            std::snprintf(b, sizeof b, "%s%s %llu / %llu", i ? "; " : "", stage_name(i), static_cast<unsigned long long>(s.stage_n[i]),
                          static_cast<unsigned long long>(s.near_n[i]));
            by += b;
        }
        std::printf("contact_log: VBlank %llu: %s by stage (all / near: the player's car or within 60 m of it): %s\n",
                    static_cast<unsigned long long>(s.vblank), what, by.c_str());
        std::fflush(stdout);
    }
};

}  // namespace b3native

#endif
