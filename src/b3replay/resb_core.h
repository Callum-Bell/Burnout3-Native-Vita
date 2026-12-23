// Why a pair of draws can only change the picture by its order: in the opaque phase (opaque and alpha-tested draws,
// depth GEQUAL, depth written, DF32) the later of two fragments at one pixel wins only when their depths are bit-equal
//   - lie on one plane and overlap with positive area (1)
//   - cross properly (an intersection segment of positive length through both: 2);
//   - when either is drawn through its own matrix
#ifndef B3REPLAY_RESB_CORE_H
#define B3REPLAY_RESB_CORE_H

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>

namespace b3replay {
namespace resb {

constexpr std::uint32_t kRuleVersion = 2;   // the conflict rule (the analysis cache's key)

struct Tri {
    float v[9];
    float lo[3], hi[3];
};

inline void tri_box(Tri& t) {
    for (int a = 0; a < 3; ++a) {
        t.lo[a] = std::min(t.v[a], std::min(t.v[3 + a], t.v[6 + a]));
        t.hi[a] = std::max(t.v[a], std::max(t.v[3 + a], t.v[6 + a]));
    }
}

// the tolerance for coordinates around `m` (metres): 1 mm + 2e-6 of the magnitude (float32's spacing there is ~6e-8 of
// it)
inline double tol_at(double m) { return 1e-3 + 2e-6 * m; }

inline bool boxes_touch(const float* alo, const float* ahi, const float* blo, const float* bhi, float e) {
    for (int a = 0; a < 3; ++a)
        if (alo[a] > bhi[a] + e || blo[a] > ahi[a] + e) return false;
    return true;
}

// 0: no conflict; 1: one plane, positive-area overlap; 2: a proper crossing; 3: one plane, an abutment along an edge
// that is not the same edge in both
inline int tri_conflict(const Tri& A, const Tri& B, bool exact_pos = true) {
    double m = 0.0;
    for (int i = 0; i < 9; ++i) m = std::max(m, std::max(std::fabs(double(A.v[i])), std::fabs(double(B.v[i]))));
    const double e = tol_at(m);
    double a[3][3], b[3][3];
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) {
            a[i][k] = A.v[3 * i + k];
            b[i][k] = B.v[3 * i + k];
        }
    auto sub = [](const double* p, const double* q, double* r) { for (int k = 0; k < 3; ++k) r[k] = p[k] - q[k]; };
    auto cross = [](const double* p, const double* q, double* r) {
        r[0] = p[1] * q[2] - p[2] * q[1];
        r[1] = p[2] * q[0] - p[0] * q[2];
        r[2] = p[0] * q[1] - p[1] * q[0];
    };
    auto dot = [](const double* p, const double* q) { return p[0] * q[0] + p[1] * q[1] + p[2] * q[2]; };
    double u[3], w[3], na[3], nb[3];
    sub(a[1], a[0], u);
    sub(a[2], a[0], w);
    cross(u, w, na);
    sub(b[1], b[0], u);
    sub(b[2], b[0], w);
    cross(u, w, nb);
    const double la = std::sqrt(dot(na, na)), lb = std::sqrt(dot(nb, nb));
    if (!(la > 1e-12) || !(lb > 1e-12)) return 0;   // a degenerate triangle covers no pixel centre
    for (int k = 0; k < 3; ++k) { na[k] /= la; nb[k] /= lb; }
    double sb[3], sa[3];
    for (int i = 0; i < 3; ++i) {
        double d[3];
        sub(b[i], a[0], d);
        sb[i] = dot(na, d);
        sub(a[i], b[0], d);
        sa[i] = dot(nb, d);
    }
    const double mb = std::max(std::fabs(sb[0]), std::max(std::fabs(sb[1]), std::fabs(sb[2])));
    const double ma = std::max(std::fabs(sa[0]), std::max(std::fabs(sa[1]), std::fabs(sa[2])));
    if (mb <= e && ma <= e) {
        // one plane: the two triangles in 2D (A's plane, its largest normal axis dropped).
        int drop = 0;
        if (std::fabs(na[1]) > std::fabs(na[drop])) drop = 1;
        if (std::fabs(na[2]) > std::fabs(na[drop])) drop = 2;
        const int x = drop == 0 ? 1 : 0, y = drop == 2 ? 1 : 2;
        double p[2][3][2];
        for (int i = 0; i < 3; ++i) {
            p[0][i][0] = a[i][x]; p[0][i][1] = a[i][y];
            p[1][i][0] = b[i][x]; p[1][i][1] = b[i][y];
        }
        bool touching = false;
        for (int t = 0; t < 2; ++t)
            for (int i = 0; i < 3; ++i) {
                const double* s = p[t][i];
                const double* q = p[t][(i + 1) % 3];
                double ax = -(q[1] - s[1]), ay = q[0] - s[0];
                const double l = std::sqrt(ax * ax + ay * ay);
                if (!(l > 1e-12)) continue;
                ax /= l;
                ay /= l;
                double lo0 = 1e300, hi0 = -1e300, lo1 = 1e300, hi1 = -1e300;
                for (int j = 0; j < 3; ++j) {
                    const double d0 = p[0][j][0] * ax + p[0][j][1] * ay, d1 = p[1][j][0] * ax + p[1][j][1] * ay;
                    lo0 = std::min(lo0, d0); hi0 = std::max(hi0, d0);
                    lo1 = std::min(lo1, d1); hi1 = std::max(hi1, d1);
                }
                const double ov = std::min(hi0, hi1) - std::max(lo0, lo1);
                if (ov < -e) return 0;   // a gap
                if (ov <= e) touching = true;
            }
        if (!touching) return 1;
        if (!exact_pos) return 4;
        // touching, both untransformed: a conflict when an edge of one runs along an edge of the other for more than e
        // and the two edges are not the same two positions (bit for bit, either way round)
        for (int i = 0; i < 3; ++i) {
            const float* pa = &A.v[3 * i];
            const float* qa = &A.v[3 * ((i + 1) % 3)];
            double d[3];
            sub(a[(i + 1) % 3], a[i], d);
            const double len = std::sqrt(dot(d, d));
            if (!(len > e)) continue;
            for (int k = 0; k < 3; ++k) d[k] /= len;
            for (int j = 0; j < 3; ++j) {
                const float* pb = &B.v[3 * j];
                const float* qb = &B.v[3 * ((j + 1) % 3)];
                const bool same = (std::memcmp(pa, pb, 12) == 0 && std::memcmp(qa, qb, 12) == 0) ||
                                  (std::memcmp(pa, qb, 12) == 0 && std::memcmp(qa, pb, 12) == 0);
                if (same) continue;
                double t[2], off = 0.0;
                for (int c = 0; c < 2; ++c) {
                    const double* r = c == 0 ? b[j] : b[(j + 1) % 3];
                    double rv[3], cr[3];
                    sub(r, a[i], rv);
                    t[c] = dot(rv, d);
                    cross(rv, d, cr);
                    off = std::max(off, std::sqrt(dot(cr, cr)));
                }
                if (off > e) continue;   // not on A's edge line
                const double lo = std::max(0.0, std::min(t[0], t[1])), hi = std::min(len, std::max(t[0], t[1]));
                if (hi - lo > e) return 3;
            }
        }
        return 0;
    }
    // not one plane
    auto strict_side = [e](const double* s) {
        return (s[0] > e && s[1] > e && s[2] > e) || (s[0] < -e && s[1] < -e && s[2] < -e);
    };
    if (strict_side(sb) || strict_side(sa)) return 0;
    auto both_sides = [e](const double* s) {
        bool pos = false, neg = false;
        for (int i = 0; i < 3; ++i) { pos = pos || s[i] > e; neg = neg || s[i] < -e; }
        return pos && neg;
    };
    if (exact_pos && (!both_sides(sb) || !both_sides(sa))) return 0;   // a contact off the plane (a line): not kept
    double dir[3];
    cross(na, nb, dir);
    int ax = 0;
    if (std::fabs(dir[1]) > std::fabs(dir[ax])) ax = 1;
    if (std::fabs(dir[2]) > std::fabs(dir[ax])) ax = 2;
    // a triangle's interval on the line: where its edges cross the other's plane (vertices on it count)
    auto interval = [&](const double (*v)[3], const double* s, double& lo, double& hi) {
        lo = 1e300;
        hi = -1e300;
        for (int i = 0; i < 3; ++i) {
            if (std::fabs(s[i]) <= e) { lo = std::min(lo, v[i][ax]); hi = std::max(hi, v[i][ax]); }
            const int j = (i + 1) % 3;
            if ((s[i] > e && s[j] < -e) || (s[i] < -e && s[j] > e)) {
                const double t = s[i] / (s[i] - s[j]);
                const double c = v[i][ax] + (v[j][ax] - v[i][ax]) * t;
                lo = std::min(lo, c);
                hi = std::max(hi, c);
            }
        }
    };
    double alo, ahi, blo, bhi;
    interval(a, sa, alo, ahi);
    interval(b, sb, blo, bhi);
    if (alo > ahi || blo > bhi) return 0;
    const double ov = std::min(ahi, bhi) - std::max(alo, blo);
    if (exact_pos) return ov > e ? 2 : 0;
    return ov >= -e ? 4 : 0;
}

// ---- the conflict analysis ------------------------------------------------------------------------------------------
// kinds: 0 not in the opaque phase (never reordered against), 1 a barrier (nothing moves across it), 2 a static item
// that may move, 3 an instance that may move, 4 an opaque-phase item that stays (others move around it)
enum : std::uint8_t { kOther = 0, kBarrier = 1, kStatic = 2, kInstance = 3, kFixed = 4 };

struct Item {
    std::uint32_t gid = 0;
    std::uint8_t kind = kFixed;
    bool lod = false;     // an item of the LOD scene
    bool inst = false;    // a unit instance (with any unit's statics, high or LOD)
    bool ident = true;    // drawn untransformed (identity matrix): its triangles are the GPU's inputs
    int unit = -1;
    float lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
    bool has_box = false;
};

struct Analysis {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edges;   // conflicting gid pairs
    std::uint64_t item_pairs = 0, tri_tests = 0, exact_tests = 0, by_code[5] = {0, 0, 0, 0, 0};
    std::uint64_t hash = 0;
    double ms = 0.0;
    bool done = false;    // false: over the budget (no result)
    bool cached = false;  // the edges read from the cache
};

inline void fnv(std::uint64_t& h, const void* p, std::size_t n) {
    const unsigned char* c = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < n; ++i) { h ^= c[i]; h *= 1099511628211ull; }
}

// `tris(i, out)`: item i's world triangles appended to `out` (boxes made here). `load(hash, edges)` / `save(hash,
// edges)`: the cache by the hash of every item's kind, flags and triangles (may be empty functions).
template <class TriFn>
void analyse(std::vector<Item>& items, TriFn&& tris, double budget_ms, Analysis& r,
             const std::function<bool(std::uint64_t, std::vector<std::pair<std::uint32_t, std::uint32_t>>&)>& load = {},
             const std::function<void(std::uint64_t, const std::vector<std::pair<std::uint32_t, std::uint32_t>>&)>& save = {}) {
    const auto t0 = std::chrono::steady_clock::now();
    auto ms_now = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); };
    std::vector<Tri> ta, tb, fa;
    std::uint64_t h = 1469598103934665603ull;
    fnv(h, &kRuleVersion, sizeof kRuleVersion);
    for (Item& it : items) {   // boxes and the hash
        ta.clear();
        tris(std::size_t(&it - items.data()), ta);
        it.has_box = !ta.empty();
        for (int a = 0; a < 3; ++a) { it.lo[a] = 1e30f; it.hi[a] = -1e30f; }
        const std::uint32_t flags = std::uint32_t(it.kind) | (it.lod ? 0x100u : 0u) | (it.inst ? 0x200u : 0u) | (it.ident ? 0x400u : 0u);
        fnv(h, &it.gid, 4);
        fnv(h, &flags, 4);
        fnv(h, &it.unit, 4);
        for (Tri& t : ta) {
            fnv(h, t.v, sizeof t.v);
            tri_box(t);
            for (int a = 0; a < 3; ++a) { it.lo[a] = std::min(it.lo[a], t.lo[a]); it.hi[a] = std::max(it.hi[a], t.hi[a]); }
        }
    }
    r.hash = h;
    if (load && load(h, r.edges)) {
        r.cached = true;
        r.done = true;
        r.ms = ms_now();
        return;
    }
    r.edges.clear();
    std::vector<std::uint32_t> ord;
    for (std::uint32_t i = 0; i < items.size(); ++i)
        if (items[i].has_box && items[i].kind != kOther && items[i].kind != kBarrier) ord.push_back(i);
    std::sort(ord.begin(), ord.end(), [&](std::uint32_t x, std::uint32_t y) { return items[x].lo[0] < items[y].lo[0]; });
    auto box_tol = [](const Item& x) {
        float m = 0.0f;
        for (int a = 0; a < 3; ++a) m = std::max(m, std::max(std::fabs(x.lo[a]), std::fabs(x.hi[a])));
        return float(tol_at(m)) + 1e-3f;
    };
    // the sweep's active items keep their triangles (each item's made once while it can still meet a later one), up to
    // kCacheTris triangles in all (beyond: made again for each pair)
    constexpr std::size_t kCacheTris = 60000;   // ~3.6 MB
    std::vector<std::vector<Tri>> cache(items.size());
    std::vector<std::uint32_t> cached;
    std::size_t cache_tris = 0;
    auto get = [&](std::uint32_t i, std::vector<Tri>& tmp) -> const std::vector<Tri>& {
        if (!cache[i].empty()) return cache[i];
        tmp.clear();
        tris(i, tmp);
        for (Tri& t : tmp) tri_box(t);
        if (cache_tris + tmp.size() <= kCacheTris) {
            cache[i] = tmp;
            cache_tris += tmp.size();
            cached.push_back(i);
            return cache[i];
        }
        return tmp;
    };
    // two triangle sets' pairs with touching boxes (both sorted by lo x): a sweep
    std::vector<std::uint32_t> act_a, act_b;
    auto pairs = [&](const std::vector<Tri>& A, const std::vector<Tri>& B, float e, bool exact_pos) -> int {
        act_a.clear();
        act_b.clear();
        std::size_t i = 0, j = 0;
        while (i < A.size() || j < B.size()) {
            const bool take_a = j >= B.size() || (i < A.size() && A[i].lo[0] <= B[j].lo[0]);
            if (take_a) {
                const Tri& t = A[i];
                std::size_t w = 0;
                for (const std::uint32_t k : act_b) {
                    const Tri& q = B[k];
                    if (q.hi[0] + e < t.lo[0]) continue;   // behind the sweep: dropped
                    act_b[w++] = k;
                    ++r.tri_tests;
                    if (!boxes_touch(t.lo, t.hi, q.lo, q.hi, e)) continue;
                    ++r.exact_tests;
                    if (const int c = tri_conflict(t, q, exact_pos)) return c;
                }
                act_b.resize(w);
                act_a.push_back(std::uint32_t(i++));
            } else {
                const Tri& t = B[j];
                std::size_t w = 0;
                for (const std::uint32_t k : act_a) {
                    const Tri& q = A[k];
                    if (q.hi[0] + e < t.lo[0]) continue;
                    act_a[w++] = k;
                    ++r.tri_tests;
                    if (!boxes_touch(t.lo, t.hi, q.lo, q.hi, e)) continue;
                    ++r.exact_tests;
                    if (const int c = tri_conflict(q, t, exact_pos)) return c;
                }
                act_a.resize(w);
                act_b.push_back(std::uint32_t(j++));
            }
        }
        return 0;
    };
    auto by_lo = [](const Tri& x, const Tri& y) { return x.lo[0] < y.lo[0]; };
    std::vector<Tri> tmp_a, tmp_b;
    for (std::size_t p = 0; p < ord.size(); ++p) {
        const Item& A = items[ord[p]];
        const float ea = box_tol(A);
        {   // the cache: items wholly behind the sweep can meet no later item
            std::size_t w = 0;
            for (const std::uint32_t c : cached) {
                if (items[c].hi[0] + 2.0f * ea < A.lo[0]) {
                    cache_tris -= cache[c].size();
                    std::vector<Tri>().swap(cache[c]);
                } else {
                    cached[w++] = c;
                }
            }
            cached.resize(w);
        }
        bool have_a = false;
        const std::vector<Tri>* TA = nullptr;
        for (std::size_t q = p + 1; q < ord.size(); ++q) {
            const Item& B = items[ord[q]];
            const float e = std::max(ea, box_tol(B));
            if (B.lo[0] > A.hi[0] + e) break;
            if (!boxes_touch(A.lo, A.hi, B.lo, B.hi, e)) continue;
            if (A.kind == kFixed && B.kind == kFixed) continue;                           // neither moves: their order stays
            if (!A.inst && !B.inst && A.unit == B.unit && A.lod != B.lod) continue;      // high and LOD statics of one unit: never together
            ++r.item_pairs;
            if ((r.item_pairs & 255) == 0 && budget_ms > 0 && ms_now() > budget_ms) { r.ms = ms_now(); return; }
            float ilo[3], ihi[3];   // the boxes' common part (with the tolerance)
            for (int a = 0; a < 3; ++a) { ilo[a] = std::max(A.lo[a], B.lo[a]) - e; ihi[a] = std::min(A.hi[a], B.hi[a]) + e; }
            if (!have_a) {
                TA = &get(ord[p], tmp_a);
                have_a = true;
            }
            fa.clear();
            for (const Tri& t : *TA) if (boxes_touch(t.lo, t.hi, ilo, ihi, 0.0f)) fa.push_back(t);
            if (fa.empty()) continue;
            const std::vector<Tri>& TB = get(ord[q], tmp_b);
            tb.clear();
            for (const Tri& t : TB) if (boxes_touch(t.lo, t.hi, ilo, ihi, 0.0f)) tb.push_back(t);
            if (tb.empty()) continue;
            std::sort(fa.begin(), fa.end(), by_lo);
            std::sort(tb.begin(), tb.end(), by_lo);
            const int found = pairs(fa, tb, e, A.ident && B.ident);
            if (found) {
                r.edges.emplace_back(A.gid, B.gid);
                ++r.by_code[found];
            }
        }
    }
    r.ms = ms_now();
    r.done = true;
    if (save) save(h, r.edges);
}

// the edges as a symmetric CSR over gids [0, n)
inline void csr(std::size_t n, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& edges, std::vector<std::uint32_t>& off,
                std::vector<std::uint32_t>& part) {
    off.assign(n + 1, 0);
    for (const auto& e : edges) {
        if (e.first < n && e.second < n) {
            ++off[e.first + 1];
            ++off[e.second + 1];
        }
    }
    for (std::size_t i = 0; i < n; ++i) off[i + 1] += off[i];
    part.assign(off[n], 0);
    std::vector<std::uint32_t> at(off.begin(), off.end() - 1);
    for (const auto& e : edges) {
        if (e.first < n && e.second < n) {
            part[at[e.first]++] = e.second;
            part[at[e.second]++] = e.first;
        }
    }
}

// ---- the scheduler ----------------------------------------------------------------------------------------------------
// One list position: its item (gid; ~0u: not a unit item = a barrier), kind, key (static: its layout group, instance:
// its class), fi (static: its first index in the group's layout)
struct Ent {
    std::uint32_t gid = ~0u;
    std::uint8_t kind = kBarrier;
    std::int32_t key = -1;
    std::uint32_t fi = 0;
};

// what this frame knows of a list position, for the per-frame rule.
struct Geo {
    float box[6] = {0, 0, 0, 0, 0, 0};
    float x0 = -1e30f, x1 = 1e30f, y0 = -1e30f, y1 = 1e30f, w0 = -1e30f, w1 = 1e30f;
    bool has_box = false, proj = false;
};

// two positions can never put fragments on one pixel at one depth: their world boxes lie apart by more than `gap` (any
// camera: a pixel's fragments at one depth are one point of its ray)
inline bool geo_apart(const Geo& a, const Geo& b, float gap) {
    if (a.has_box && b.has_box)
        for (int k = 0; k < 3; ++k)
            if (a.box[k] > b.box[k + 3] + gap || b.box[k] > a.box[k + 3] + gap) return true;
    if (a.proj && b.proj) {
        if (a.x0 > b.x1 || b.x0 > a.x1 || a.y0 > b.y1 || b.y0 > a.y1) return true;
        if (a.w0 > b.w1 || b.w0 > a.w1) return true;
    }
    return false;
}

// A pass moves one kind (statics or instances) one way (earlier or later): an item joins the open slot of its key
// nearest on that side
struct Scheduler {
    const std::uint32_t* off = nullptr;
    const std::uint32_t* part = nullptr;
    const Geo* geo = nullptr;   // per position of the list being passed (rule 1 / 3)
    int rule = 1;
    float gap = 0.05f;
    std::size_t max_pass = 192;   // items one move may pass at most (the cost; more: refused)
    bool check = true;
    std::vector<std::uint32_t> stamp, pmark;
    std::vector<std::int32_t> pos;
    std::vector<std::int32_t> open;
    std::vector<std::uint32_t> open_frame;
    std::uint32_t frame = 0, tok = 0;
    std::vector<std::int32_t> slot, created;
    std::vector<std::uint32_t> proc;
    std::vector<std::uint64_t> keyv;
    std::uint64_t moved = 0, refused = 0, tests = 0;

    void size(std::size_t n_gid, std::size_t n_keys) {
        stamp.assign(n_gid, 0);
        pmark.assign(n_gid, 0);
        pos.assign(n_gid, 0);
        open.assign(n_keys, -1);
        open_frame.assign(n_keys, 0);
        frame = tok = 0;
    }
    void mark(const std::vector<Ent>& e) {
        if (++frame == 0) {   // (wrapped: every stamp old)
            std::fill(stamp.begin(), stamp.end(), 0u);
            std::fill(open_frame.begin(), open_frame.end(), 0u);
            frame = 1;
        }
        for (std::size_t i = 0; i < e.size(); ++i)
            if (e[i].gid < stamp.size()) {
                stamp[e[i].gid] = frame;
                pos[e[i].gid] = std::int32_t(i);
            }
    }
    bool key_ok(std::int32_t k) const { return k >= 0 && std::size_t(k) < open.size(); }
    // `order` gets the new order (indices into e); `g` (rule 1 / 3): e's geometry, per position
    void pass(const std::vector<Ent>& e, std::uint8_t mover, bool earlier, std::vector<std::uint32_t>& order, const Geo* g = nullptr) {
        geo = g;
        const std::size_t n = e.size();
        mark(e);
        slot.assign(n, 0);
        created.clear();
        proc.clear();
        keyv.resize(n);
        std::int32_t ns = 0, floor = -1;
        auto open_slot = [&](std::size_t i) {
            slot[i] = ns++;
            created.push_back(std::int32_t(proc.size()));
        };
        for (std::size_t c = 0; c < n; ++c) {
            const std::size_t i = earlier ? c : n - 1 - c;
            const Ent& x = e[i];
            if (x.kind == kBarrier || x.gid >= stamp.size()) {
                open_slot(i);
                floor = slot[i];
                proc.push_back(std::uint32_t(i));
                continue;
            }
            if (x.kind == mover && key_ok(x.key)) {
                const std::int32_t k = x.key;
                if (open_frame[std::size_t(k)] == frame && open[std::size_t(k)] > floor) {
                    const std::int32_t s = open[std::size_t(k)];
                    if (!check || ok(e, i, s, earlier, mover)) {
                        slot[i] = s;
                        ++moved;
                        proc.push_back(std::uint32_t(i));
                        continue;
                    }
                    ++refused;
                }
                open_slot(i);
                open[std::size_t(k)] = slot[i];
                open_frame[std::size_t(k)] = frame;
                proc.push_back(std::uint32_t(i));
                continue;
            }
            open_slot(i);
            proc.push_back(std::uint32_t(i));
        }
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint64_t s = earlier ? std::uint64_t(slot[i]) : std::uint64_t(ns - 1 - slot[i]);
            const std::uint64_t sub = e[i].kind == kStatic && mover == kStatic ? e[i].fi : std::uint64_t(i);
            keyv[i] = (s << 32) | sub;
        }
        order.resize(n);
        for (std::size_t i = 0; i < n; ++i) order[i] = std::uint32_t(i);
        std::sort(order.begin(), order.end(), [&](std::uint32_t x, std::uint32_t y) { return keyv[x] < keyv[y]; });
    }
    // x (at i) into slot s: every item it would pass is safe to pass.
    bool ok(const std::vector<Ent>& e, std::size_t i, std::int32_t s, bool earlier, std::uint8_t mover) {
        const std::uint32_t x = e[i].gid;
        const bool tri = (rule & 2) && off != nullptr && x < stamp.size();
        const bool fr = (rule & 1) && geo != nullptr;
        if (!tri && !fr) return false;
        if (tri) {
            if (++tok == 0) {
                std::fill(pmark.begin(), pmark.end(), 0u);
                tok = 1;
            }
            for (std::uint32_t k = off[x]; k < off[x + 1]; ++k)
                if (part[k] < pmark.size()) pmark[part[k]] = tok;
        }
        if (s < 0 || std::size_t(s) >= created.size()) return false;   // (never: a slot is opened before it is joined)
        std::size_t passed = 0;
        for (std::size_t q = std::size_t(created[std::size_t(s)]); q < proc.size(); ++q) {   // (from its opener: a member too)
            const std::size_t pz = proc[q];
            if (slot[pz] < s) continue;
            if (slot[pz] == s && !(mover == kStatic && (earlier ? e[pz].fi > e[i].fi : e[pz].fi < e[i].fi))) continue;
            const Ent& z = e[pz];
            if (z.kind == kOther) continue;   // outside the opaque phase: its order against x is never drawn
            if (z.kind == kBarrier || z.gid >= stamp.size()) return false;
            if (++passed > max_pass) return false;
            ++tests;
            const bool safe_f = fr && geo_apart(geo[i], geo[pz], gap);
            const bool safe_t = tri && pmark[z.gid] != tok;
            if (!safe_f && !safe_t) return false;
        }
        return true;
    }
};

}  // namespace resb
}  // namespace b3replay

#endif
