#include "sparks.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "b3asset/popcornshade.h"
#include "b3asset/raster.h"   // the alpha masks
#include "b3asset/sparkshade.h"
#include "b3host/ps2float.h"   // the half build's t0 + h (ref's add)
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>   // B3_SPARK_CPU (runClocks)
#endif

namespace b3replay {

namespace {

std::uint32_t rd32(const std::uint8_t* p) { std::uint32_t v; std::memcpy(&v, p, 4); return v; }
float bitsf(std::uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }
std::uint32_t fbits(float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return u; }

// Frame 0's affine map world -> the program's view space: A = (clip.x row4.x, clip.y row4.y, clip.w), clip = p.x R0 +
// p.y R1 + p.z R2 + R3 [C program 0x0072.., sparkshade.h]; inverted in double.
struct ViewMap {
    double inv[3][3] = {}, b[3] = {};
    bool ok = false;
    void set(const b3asset::SparkFrame& f) {
        double m[3][3];
        const double sx = bitsf(f.row[4][0]), sy = bitsf(f.row[4][1]);
        const int lane[3] = {0, 1, 3};
        const double sc[3] = {sx, sy, 1.0};
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) m[r][c] = sc[r] * bitsf(f.row[c][lane[r]]);
            b[r] = sc[r] * bitsf(f.row[3][lane[r]]);
        }
        const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                           m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        ok = std::fabs(det) > 1e-30;
        if (!ok) return;
        inv[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det;
        inv[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
        inv[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
        inv[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det;
        inv[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
        inv[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
        inv[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det;
        inv[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
        inv[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
    }
    void world(const std::uint32_t a[3], float out[3]) const {
        const double v[3] = {bitsf(a[0]) - b[0], bitsf(a[1]) - b[1], bitsf(a[2]) - b[2]};
        for (int r = 0; r < 3; ++r) out[r] = float(inv[r][0] * v[0] + inv[r][1] * v[1] + inv[r][2] * v[2]);
    }
};

}  // namespace

const char* spark_texture_name() { return "fxspark"; }

std::uint32_t particle_id(std::uint32_t array, std::uint32_t bank, std::uint32_t slot) {
    std::uint32_t h = (array * 2u + bank) * 0x9E3779B1u + slot * 0x85EBCA6Bu + 0x27D4EB2Fu;   // a 32-bit finaliser (murmur3's)
    h ^= h >> 16; h *= 0x85EBCA6Bu; h ^= h >> 13; h *= 0xC2B2AE35u; h ^= h >> 16;
    return h;
}

float spark_width_scale(int level) { return level >= 3 ? 1.0f : level == 2 ? 1.25f : level == 1 ? 1.6f : 1.0f; }
float debris_size_scale(int level) { return level >= 3 ? 1.0f : level == 2 ? 1.12f : level == 1 ? 1.3f : 1.0f; }

bool particle_kept(int level, std::uint32_t id) {
    if (level >= 3) return true;
    if (level <= 0) return false;
    return ((id >> 7) & 3u) < std::uint32_t(level);   // Low: one residue of four, Medium: two (nested)
}

int particle_layer_level(int setting, bool full) {
    if (setting <= 0) return 0;
    if (full) return setting >= 3 ? 3 : setting;
    return setting >= 3 ? 2 : 1;
}

// B3_SPARK_HW (default on in a native build, off in the exact one; 1 / 0 sets it): the spark program's model on the
// float unit (b3asset::spark_interval: ref's bits).
namespace {
std::atomic<std::uint64_t> g_spark_checked{0}, g_spark_quads_checked{0}, g_spark_bad{0};
void spark_totals() {
    std::fprintf(stderr, "[b3live] spark check (S84): %llu intervals checked (%llu quads), %llu differ\n",
                 static_cast<unsigned long long>(g_spark_checked.load()), static_cast<unsigned long long>(g_spark_quads_checked.load()),
                 static_cast<unsigned long long>(g_spark_bad.load()));
}
struct SparkTotalsAtExit { ~SparkTotalsAtExit() { if (g_spark_checked.load()) spark_totals(); } } g_spark_totals_at_exit;
bool gs_same(const b3asset::SparkQuad& a, const b3asset::SparkQuad& b) {
    for (int v = 0; v < 4; ++v)
        if (std::memcmp(a.v[v].xyz, b.v[v].xyz, sizeof a.v[v].xyz) != 0 || a.v[v].s != b.v[v].s || a.v[v].t != b.v[v].t || a.v[v].q != b.v[v].q ||
            a.v[v].adc != b.v[v].adc)
            return false;
    return true;
}
}  // namespace

// sparks.h: the switches, the PS2's `s < 1.0` (ref::lt on the clamped operand: an exponent-0 s is a signed zero, an
// exponent-255 one the signed Fmax; otherwise the host compare of two normal floats) and the check's tallies
namespace {
bool cut_switch() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_SPARKS_CUT"); return e && *e == '1'; }();
    return on;
}
bool cut_check_switch() {
    static const bool on = [] { const char* e = std::getenv("B3_SPARK_CUT_CHECK"); return e && *e == '1'; }();
    return on;
}
// B3_SPARK_THREADS (only with the cut or its check): the heavy-tick pool's thread cap; default 1 on the Vita
unsigned cut_thread_cap() {
    static const unsigned cap = [] {
        const char* e = std::getenv("B3_SPARK_THREADS");
        if (e && *e) { const int n = std::atoi(e); return n < 1 ? 1u : n > 8 ? 8u : unsigned(n); }
#if defined(__vita__)
        return 1u;
#else
        return 8u;
#endif
    }();
    return cap;
}
bool below_one(std::uint32_t s) {
    const std::uint32_t e = s & 0x7F800000u;
    if (e == 0x7F800000u) return (s & 0x80000000u) != 0;   // -Fmax < 1, +Fmax not
    if (e == 0) return true;
    return bitsf(s) < 1.0f;
}
std::atomic<std::uint64_t> g_cut_builds{0}, g_cut_quads{0}, g_cut_bad{0};
void cut_totals(bool at_exit) {
    std::printf("[b3live] SPARKS-2 cut check%s: %llu builds, %llu quads cut, %llu differ\n", at_exit ? " (at exit)" : "",
                 static_cast<unsigned long long>(g_cut_builds.load()), static_cast<unsigned long long>(g_cut_quads.load()),
                 static_cast<unsigned long long>(g_cut_bad.load()));
}
struct CutTotalsAtExit { ~CutTotalsAtExit() { if (g_cut_builds.load()) cut_totals(true); } } g_cut_totals_at_exit;

// sparks.h: B3NATIVE_SPARKS_FAST (only with the cut), its check B3_SPARK_FAST_CHECK and the build CPU time B3_SPARK_CPU
// (the Vita: the calling thread's runClocks around each build_sparks call)
bool fast_switch() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_SPARKS_FAST"); return e && *e == '1'; }();
    return on;
}
bool fast_check_switch() {
    static const bool on = [] { const char* e = std::getenv("B3_SPARK_FAST_CHECK"); return e && *e == '1'; }();
    return on;
}
bool cpu_switch() {
    static const bool on = [] { const char* e = std::getenv("B3_SPARK_CPU"); return e && *e == '1'; }();
    return on;
}
std::uint64_t thread_cpu_us() {
#if defined(__vita__)
    SceKernelThreadInfo info{};
    info.size = sizeof info;
    return sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) >= 0 ? std::uint64_t(info.runClocks) : 0;
#else
    return 0;
#endif
}
std::atomic<std::uint64_t> g_fast_builds{0}, g_fast_units{0}, g_fast_fell{0}, g_fast_slots{0}, g_fast_cands{0}, g_fast_quads{0};
std::atomic<std::uint64_t> g_fcheck_builds{0}, g_fcheck_bad{0};
std::atomic<std::uint64_t> g_cpu_builds{0}, g_cpu_us{0}, g_cpu_max{0};
void fast_totals(bool at_exit) {
    std::printf("[b3live] SPARKS-2 fast (B3NATIVE_SPARKS_FAST 1)%s: %llu builds, %llu batches (%llu built the CUT way), %llu slots, "
                 "%llu candidates, %llu quads\n", at_exit ? " (at exit)" : "", static_cast<unsigned long long>(g_fast_builds.load()),
                 static_cast<unsigned long long>(g_fast_units.load()), static_cast<unsigned long long>(g_fast_fell.load()),
                 static_cast<unsigned long long>(g_fast_slots.load()), static_cast<unsigned long long>(g_fast_cands.load()),
                 static_cast<unsigned long long>(g_fast_quads.load()));
}
void fcheck_totals(bool at_exit) {
    std::printf("[b3live] SPARKS-2 fast check%s: %llu builds, %llu differ\n", at_exit ? " (at exit)" : "",
                 static_cast<unsigned long long>(g_fcheck_builds.load()), static_cast<unsigned long long>(g_fcheck_bad.load()));
}
void cpu_totals(bool at_exit) {
    const std::uint64_t n = g_cpu_builds.load();
    std::printf("[b3live] SPARKS-2 build CPU (B3_SPARK_CPU 1; CUT %d FAST %d)%s: %llu builds, avg %.3f ms, max %.3f ms\n",
                 cut_switch() ? 1 : 0, cut_switch() && fast_switch() ? 1 : 0, at_exit ? " (at exit)" : "", static_cast<unsigned long long>(n),
                 n ? double(g_cpu_us.load()) / double(n) / 1000.0 : 0.0, double(g_cpu_max.load()) / 1000.0);
}
struct FastTotalsAtExit {
    ~FastTotalsAtExit() {
        if (g_fast_builds.load()) fast_totals(true);
        if (g_fcheck_builds.load()) fcheck_totals(true);
        if (g_cpu_builds.load()) cpu_totals(true);
    }
} g_fast_totals_at_exit;
}  // namespace

bool sparks_cut_on() { return cut_switch(); }

int spark_live_arrays(const ContactFx& c, float* now_out) {
    using namespace b3asset;
    if (!c.sparks_valid || !c.history_valid || !c.history) return -1;
    const SparkFrame f0 = spark_frame_from_guest(c.history->data());
    const std::uint32_t now = f0.row[5][0];
    if (now_out) *now_out = bitsf(now);
    const bool is_crash = c.spark_statics[0xC] != 0;
    int n = 0;
    for (int a = 0; a < 6; ++a) {   // build_sparks' test, array by array
        const auto& s = c.sparks[a];
        if (!s) continue;
        const SparkParams p = spark_params_from_guest(s->params);
        bool cb = false;
        if (spark_array_renderable(p, now, rd32(s->head + 0x44), rd32(s->head + 0x90), is_crash, &cb)) ++n;
    }
    return n;
}

float spark_history_time(const SparkHistory& h) { return bitsf(b3asset::spark_frame_from_guest(h.data()).row[5][0]); }

// sparks.h: h from the tick's own data (the capture's D_0051BAC8, else the history's spacing); capped at 1/30 (half the
// 15 Hz step: a larger value is not a render dt, so the spacing's estimate is used instead)
std::uint32_t spark_half_bits(const ContactFx& c) {
    if (!c.sparks_valid || !c.history_valid || !c.history) return 0u;
    float h = 0.0f;
    // a captured dt <= 0 is a held clock (pause, countdown, replay: sparks.h): no half build. Not the history's
    // spacing, which can keep the last running step while the clock is held and would move the sparks on at a pause
    if (c.spark_dt_valid && std::isfinite(c.spark_dt) && !(c.spark_dt > 0.0f)) return 0u;
    if (c.spark_dt_valid && std::isfinite(c.spark_dt) && c.spark_dt <= 1.0f / 15.0f) {
        h = 0.5f * c.spark_dt;
    } else {
        const float t0 = bitsf(b3asset::spark_frame_from_guest(c.history->data()).row[5][0]);
        const float t1 = bitsf(b3asset::spark_frame_from_guest(c.history->data() + 0x60).row[5][0]);
        h = std::min((t0 - t1) / 3.0f, 1.0f / 60.0f);
    }
    if (!std::isfinite(h) || !(h > 0.0f)) return 0u;
    return fbits(h);
}

namespace {
// build_sparks' body (sparks.h): `cut` leaves out the intervals the texture clamp makes invisible; `thread_cap` (0:
// none) caps the heavy-tick pool `half_bits` (sparks.h build_sparks): 0 the tick's build; the same bytes
bool build_sparks_pass(const ContactFx& c, const std::uint32_t cam914[4], std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx,
                       SparkStats* stats, int level, bool cut, unsigned thread_cap, std::uint32_t half_bits, bool fast) {
    using namespace b3asset;
    if (level <= 0) return false;
    static const bool spark_hw = [] {
        const char* e = std::getenv("B3_SPARK_HW");
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        return !(e && *e == '0');
#else
        return e && *e && *e != '0';
#endif
    }() && spark_hw_available();
    static const bool spark_check = [] { const char* e = std::getenv("B3_SPARK_CHECK"); return e && *e == '1'; }();
    const std::uint64_t checked_before = g_spark_checked.load(std::memory_order_relaxed);
    if (!c.sparks_valid || !c.history_valid || !c.history) return false;
    SparkFrame hist[18];
    for (int k = 0; k < 18; ++k) hist[k] = spark_frame_from_guest(c.history->data() + 0x60 * k);
    if (half_bits != 0u) {   // BeginRender's shift at a render h after the tick
        for (int k = 17; k > 0; --k) hist[k] = hist[k - 1];
        hist[0].row[5][0] = b3fp::ref::add(hist[1].row[5][0], half_bits);
    }
    ViewMap vm;
    vm.set(hist[0]);
    if (!vm.ok) return false;
    std::uint32_t tag[4];
    for (int l = 0; l < 4; ++l) tag[l] = rd32(c.spark_d1e31a20 + 4 * l);
    const bool is_crash = c.spark_statics[0xC] != 0;   // mbIsCrash 0x4E2A0C (BeginRender's crash argument)
    const std::uint32_t now = hist[0].row[5][0];      // BeginRender's t (D_00522680 at the render)
    const std::size_t v0 = verts.size();
    // RenderPostFogEffects 0x261E00: the six arrays in order; RenderSparkArray 0x2637F0 picks the renderable ones and
    // EndRender 0x2636B0 sends each one's static block, its normal bank's chain and (with +0xA4) the crash bank's.
    struct Unit {
        const SparkVuStatic* st;
        const SparkArrayState* s;
        int b, intervals;
        SparkBatch bt;
        std::uint32_t array = 0, slot = 0;   // the array and the batch's ring slot, for the share a level keeps
        std::vector<b3gfx::Vertex> v;
        std::vector<std::uint32_t> i;
        int segments = 0, culled = 0, quads = 0;
        std::uint32_t drop = 0;   // bit k = interval k left out (the cut; 0 without it)
    };
    std::vector<std::unique_ptr<SparkVuStatic>> statics;
    std::vector<Unit> units;
    std::vector<SparkBatch> batches;
    std::size_t work = 0;
    for (int a = 0; a < 6; ++a) {
        const auto& s = c.sparks[a];
        if (!s) continue;
        const SparkParams p = spark_params_from_guest(s->params);
        bool cb = false;
        if (!spark_array_renderable(p, now, rd32(s->head + 0x44), rd32(s->head + 0x90), is_crash, &cb)) continue;
        const int intervals = spark_intervals(hist, p.w[0x5C / 4]);
        statics.push_back(std::make_unique<SparkVuStatic>(spark_vu_static(p, rd32(s->head + 0xA0), intervals, cam914, tag, hist)));
        if (level < 3) statics.back()->q[1][2] = fbits(bitsf(statics.back()->q[1][2]) * spark_width_scale(level));
        if (stats) { ++stats->arrays; stats->intervals = intervals; }
        // the intervals whose quads sample only fxspark's alpha-0 last column (both s >= 1: s rises with k, so in
        // practice a suffix; tested one by one, so a falling s never drops a visible quad).
        std::uint32_t drop = 0;
        int vis = intervals;
        if (cut) {
            vis = 0;
            for (int k = 0; k < intervals; ++k) {
                std::uint32_t st[2], tt[2];
                spark_st(*statics.back(), k, st, tt);
                if (!below_one(st[0]) && !below_one(st[1])) drop |= 1u << k;
                else ++vis;
            }
        }
        if (stats) stats->vis_max = std::max(stats->vis_max, vis);
        for (int b = 0; b < 2; ++b) {
            if (b == 1 && !cb) break;
            std::uint32_t base[4];
            for (int r = 0; r < 4; ++r) base[r] = rd32(s->head + 0x4C * b + 0x10 * r);
            batches.clear();
            if (!spark_bank_batches_from_chain(s->dma[b].data(), s->dma[b].size(), base, batches)) batches = spark_bank_batches(p, b == 1);
            if (stats) ++stats->banks;
            for (const SparkBatch& bt : batches) {
                const auto& rec = s->rec[b][bt.ring];
                if (std::size_t(bt.first + bt.blocks) * 0x90 > rec.size()) continue;
                units.push_back(Unit{statics.back().get(), s.get(), b, intervals, bt, std::uint32_t(a), std::uint32_t(bt.ring) * 65536u + std::uint32_t(bt.first) * 4u, {}, {}});
                units.back().drop = drop;
                work += std::size_t(bt.blocks) * std::size_t(vis);   // (vis = intervals without the cut)
                if (stats) { stats->work += (long long)bt.blocks * intervals; stats->kept += (long long)bt.blocks * vis; }
            }
        }
    }
    auto build = [&](Unit& u) {
        std::vector<SparkSegment> segs;
        std::vector<SparkQuad> quads;
        std::vector<int> culled;
        const auto& rec = u.s->rec[u.b][u.bt.ring];
        std::vector<std::uint32_t> words(std::size_t(u.bt.blocks) * 36);
        std::memcpy(words.data(), rec.data() + std::size_t(u.bt.first) * 0x90, words.size() * 4);
        if (level < 3) {   // the sparks this level does not draw die in the copy (the empty-slot time the game uses),
                           // so the program model skips them in every interval
            const std::uint32_t dead = fbits(-9999.0f);
            for (int b = 0; b < u.bt.blocks; ++b)
                for (int j = 0; j < 4; ++j)
                    if (!particle_kept(level, particle_id(u.array, std::uint32_t(u.b), u.slot + std::uint32_t(4 * b + j)))) words[std::size_t(36 * b + j)] = dead;
        }
        const std::uint32_t rgba = std::uint32_t(u.bt.rgbaq);   // R G B A bytes (Q in the high word)
        std::vector<SparkSegment> segs2;
        std::vector<SparkQuad> quads2;
        std::vector<int> culled2;
        for (int k = 0; k < u.intervals; ++k) {
            if ((u.drop >> k) & 1u) continue;   // invisible (the cut)
            spark_interval(*u.st, k, u.bt.itop, words.data(), u.bt.blocks, segs, quads, &culled, spark_hw);
            if (spark_check) {   // the other operations' result, bit for bit
                spark_interval(*u.st, k, u.bt.itop, words.data(), u.bt.blocks, segs2, quads2, &culled2, !spark_hw);
                bool same = segs2.size() == segs.size() && culled2 == culled && (segs.empty() || quads2.size() == quads.size());
                for (std::size_t i = 0; same && i < segs.size(); ++i)
                    same = segs[i].spark == segs2[i].spark && std::memcmp(segs[i].head, segs2[i].head, sizeof segs[i].head) == 0 &&
                           std::memcmp(segs[i].tail, segs2[i].tail, sizeof segs[i].tail) == 0;
                for (std::size_t i = 0; same && !segs.empty() && i < quads.size(); ++i)
                    same = quads[i].spark == quads2[i].spark && std::memcmp(quads[i].clip_head, quads2[i].clip_head, sizeof quads[i].clip_head) == 0 &&
                           std::memcmp(quads[i].clip_tail, quads2[i].clip_tail, sizeof quads[i].clip_tail) == 0 &&
                           std::memcmp(quads[i].corner, quads2[i].corner, sizeof quads[i].corner) == 0 && gs_same(quads[i], quads2[i]);
                g_spark_checked.fetch_add(1, std::memory_order_relaxed);
                g_spark_quads_checked.fetch_add(segs.empty() ? 0 : quads.size(), std::memory_order_relaxed);
                if (!same && g_spark_bad.fetch_add(1, std::memory_order_relaxed) < 20)
                    std::fprintf(stderr, "[b3live] spark check (S84): interval %d of array %u differs (%zu / %zu segments, %zu / %zu quads)\n", k,
                                 u.array, segs.size(), segs2.size(), quads.size(), quads2.size());
            }
            if (segs.empty()) continue;
            u.segments += int(segs.size());
            u.culled += int(culled.size());
            u.quads += int(quads.size());
            for (const SparkQuad& q : quads) {
                const std::uint32_t b0 = std::uint32_t(u.v.size());
                for (int v = 0; v < 4; ++v) {
                    b3gfx::Vertex o;
                    std::memset(&o, 0, sizeof o);
                    vm.world(q.corner[v], o.pos);
                    o.normal[1] = 1;
                    o.uv[0] = bitsf(q.v[v].s);
                    o.uv[1] = bitsf(q.v[v].t);
                    o.rgba = rgba;
                    u.v.push_back(o);
                }
                const std::uint32_t tri[6] = {b0, b0 + 1, b0 + 2, b0 + 2, b0 + 1, b0 + 3};
                u.i.insert(u.i.end(), tri, tri + 6);
            }
        }
    };
    if (fast && cut && !spark_check) {   // unit by unit, in order, here
        thread_local std::vector<SparkSegment> fsegs;   // (scratch kept by the thread: no per-build allocation once grown)
        thread_local std::vector<SparkQuad> fquads;
        SparkFastCounts fc;
        std::uint64_t fell = 0;
        for (Unit& u : units) {
            const auto& rec = u.s->rec[u.b][u.bt.ring];
            const std::uint8_t* blk = rec.data() + std::size_t(u.bt.first) * 0x90;   // (in range: checked when the unit was listed)
            std::uint64_t kept = ~std::uint64_t(0);
            if (level < 3 && u.bt.blocks <= 16) {   // the slots this level draws (the -9999 of build's copy)
                kept = 0;
                for (int sl = 0; sl < 4 * u.bt.blocks; ++sl)
                    if (particle_kept(level, particle_id(u.array, std::uint32_t(u.b), u.slot + std::uint32_t(sl)))) kept |= std::uint64_t(1) << sl;
            }
            fquads.clear();
            const long long sg0 = fc.segments, q0 = fc.quads;
            if (!spark_unit_fast(*u.st, u.intervals, u.drop, u.bt.itop, blk, u.bt.blocks, kept, fsegs, fquads, spark_hw, &fc)) {
                ++fell;   // the batch the CUT way (build), appended as the merge below does
                build(u);
                const std::uint32_t base = std::uint32_t(verts.size());
                verts.insert(verts.end(), u.v.begin(), u.v.end());
                for (std::uint32_t i : u.i) idx.push_back(base + i);
                if (stats) { stats->segments += u.segments; stats->culled += u.culled; stats->quads += u.quads; }
                continue;
            }
            const int nseg = int(fc.segments - sg0), nq = int(fc.quads - q0);
            if (stats) { stats->segments += nseg; stats->culled += nseg - nq; stats->quads += nq; }
            const std::uint32_t rgba = std::uint32_t(u.bt.rgbaq);   // build's emission, the same values
            for (const SparkQuad& q : fquads) {
                const std::uint32_t b0 = std::uint32_t(verts.size());
                for (int v = 0; v < 4; ++v) {
                    b3gfx::Vertex o;
                    std::memset(&o, 0, sizeof o);
                    vm.world(q.corner[v], o.pos);
                    o.normal[1] = 1;
                    o.uv[0] = bitsf(q.v[v].s);
                    o.uv[1] = bitsf(q.v[v].t);
                    o.rgba = rgba;
                    verts.push_back(o);
                }
                const std::uint32_t tri[6] = {b0, b0 + 1, b0 + 2, b0 + 2, b0 + 1, b0 + 3};
                idx.insert(idx.end(), tri, tri + 6);
            }
        }
        const std::uint64_t n = g_fast_builds.fetch_add(1, std::memory_order_relaxed) + 1;
        g_fast_units.fetch_add(units.size(), std::memory_order_relaxed);
        g_fast_fell.fetch_add(fell, std::memory_order_relaxed);
        g_fast_slots.fetch_add(std::uint64_t(fc.slots), std::memory_order_relaxed);
        g_fast_cands.fetch_add(std::uint64_t(fc.candidates), std::memory_order_relaxed);
        g_fast_quads.fetch_add(std::uint64_t(fc.quads), std::memory_order_relaxed);
        if (n % 200 == 0) fast_totals(false);   // (200: a race makes a few hundred builds; the static-destructor exit line does not run on the Vita)
        return verts.size() > v0;
    }
    // threads only for heavy ticks (a crash's tens of thousands of sparks): a few thousand block-intervals build in < 1
    // ms
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    unsigned nthreads = work >= 4096 && units.size() > 1 ? std::min<unsigned>({8u, std::max(1u, hw / 2), unsigned(units.size())}) : 1u;
    if (thread_cap > 0 && nthreads > thread_cap) nthreads = thread_cap;   // B3_SPARK_THREADS with the cut
    if (nthreads > 1) {
        std::atomic<std::size_t> next{0};
        auto worker = [&]() { for (std::size_t k; (k = next.fetch_add(1)) < units.size();) build(units[k]); };
        std::vector<std::thread> pool;
        for (unsigned t = 1; t < nthreads; ++t) pool.emplace_back(worker);
        worker();
        for (auto& t : pool) t.join();
    } else {
        for (Unit& u : units) build(u);
    }
    std::size_t nv = 0, ni = 0;
    for (const Unit& u : units) { nv += u.v.size(); ni += u.i.size(); }
    verts.reserve(verts.size() + nv);
    idx.reserve(idx.size() + ni);
    for (const Unit& u : units) {
        const std::uint32_t base = std::uint32_t(verts.size());
        verts.insert(verts.end(), u.v.begin(), u.v.end());
        for (std::uint32_t i : u.i) idx.push_back(base + i);
        if (stats) { stats->segments += u.segments; stats->culled += u.culled; stats->quads += u.quads; }
    }
    if (spark_check && g_spark_checked.load(std::memory_order_relaxed) / 20000 != checked_before / 20000) spark_totals();
    return verts.size() > v0;
}
}  // namespace

namespace {
// build_sparks without B3_SPARK_FAST_CHECK / B3_SPARK_CPU: `fast` the drawn build's way when the cut is on
bool build_sparks_checked(const ContactFx& c, const std::uint32_t cam914[4], std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx,
                          SparkStats* stats, int level, std::uint32_t half_bits, bool fast) {
    const bool cut = cut_switch(), check = cut_check_switch();
    const unsigned cap = cut || check ? cut_thread_cap() : 0u;
    if (!check) return build_sparks_pass(c, cam914, verts, idx, stats, level, cut, cap, half_bits, fast);
    // the switch's way into the caller's vectors (drawn), the other way into scratch; the full build's quads
    const std::size_t v0 = verts.size(), i0 = idx.size();
    const bool r = build_sparks_pass(c, cam914, verts, idx, stats, level, cut, cap, half_bits, fast);
    std::vector<b3gfx::Vertex> ov;
    std::vector<std::uint32_t> oi;
    build_sparks_pass(c, cam914, ov, oi, nullptr, level, !cut, cap, half_bits, false);
    const b3gfx::Vertex* fv = cut ? ov.data() : verts.data() + v0;
    const std::size_t fnv = cut ? ov.size() : verts.size() - v0;
    const std::uint32_t* fi = cut ? oi.data() : idx.data() + i0;
    const std::size_t fni = cut ? oi.size() : idx.size() - i0;
    const std::uint32_t fbase = cut ? 0u : std::uint32_t(v0);
    const b3gfx::Vertex* cv = cut ? verts.data() + v0 : ov.data();
    const std::size_t cnv = cut ? verts.size() - v0 : ov.size();
    const std::uint32_t* ci = cut ? idx.data() + i0 : oi.data();
    const std::size_t cni = cut ? idx.size() - i0 : oi.size();
    const std::uint32_t cbase = cut ? std::uint32_t(v0) : 0u;
    bool same = fnv % 4 == 0 && cnv % 4 == 0 && fni == fnv / 4 * 6 && cni == cnv / 4 * 6;
    std::size_t kept = 0, cutq = 0;
    for (std::size_t q = 0; same && q < fnv / 4; ++q) {
        const std::uint32_t b0 = std::uint32_t(4 * q) + fbase;
        const std::uint32_t* t = fi + 6 * q;
        if (t[0] != b0 || t[1] != b0 + 1 || t[2] != b0 + 2 || t[3] != b0 + 2 || t[4] != b0 + 1 || t[5] != b0 + 3) { same = false; break; }
        if (!below_one(fbits(fv[4 * q].uv[0])) && !below_one(fbits(fv[4 * q + 2].uv[0]))) { ++cutq; continue; }
        if (kept >= cnv / 4 || std::memcmp(fv + 4 * q, cv + 4 * kept, 4 * sizeof(b3gfx::Vertex)) != 0) { same = false; break; }
        const std::uint32_t k0 = std::uint32_t(4 * kept) + cbase;
        const std::uint32_t* u = ci + 6 * kept;
        if (u[0] != k0 || u[1] != k0 + 1 || u[2] != k0 + 2 || u[3] != k0 + 2 || u[4] != k0 + 1 || u[5] != k0 + 3) { same = false; break; }
        ++kept;
    }
    if (same && kept != cnv / 4) same = false;
    const std::uint64_t n = g_cut_builds.fetch_add(1, std::memory_order_relaxed) + 1;
    g_cut_quads.fetch_add(cutq, std::memory_order_relaxed);
    if (!same && g_cut_bad.fetch_add(1, std::memory_order_relaxed) < 20)
        std::printf("[b3live] SPARKS-2 cut check: build %llu differs (full %zu quads, %zu cut, cut build %zu quads, %zu matched)\n",
                     static_cast<unsigned long long>(n), fnv / 4, cutq, cnv / 4, kept);
    if (n % 2000 == 0) cut_totals(false);
    return r;
}

// B3_SPARK_FAST_CHECK=1 with CUT 1 and FAST 1: the fast build into the caller's vectors (drawn), the CUT build into
// scratch; vertex bytes and indices (rebased by the caller's vertex count) must be the same, every build
bool build_sparks_fast_check(const ContactFx& c, const std::uint32_t cam914[4], std::vector<b3gfx::Vertex>& verts,
                             std::vector<std::uint32_t>& idx, SparkStats* stats, int level, std::uint32_t half_bits) {
    const unsigned cap = cut_thread_cap();
    const std::size_t v0 = verts.size(), i0 = idx.size();
    const bool r = build_sparks_pass(c, cam914, verts, idx, stats, level, true, cap, half_bits, true);
    thread_local std::vector<b3gfx::Vertex> ov;   // (check only: kept by the thread)
    thread_local std::vector<std::uint32_t> oi;
    ov.clear();
    oi.clear();
    const bool r2 = build_sparks_pass(c, cam914, ov, oi, nullptr, level, true, cap, half_bits, false);
    const std::size_t nv = verts.size() - v0, ni = idx.size() - i0;
    bool same = r == r2 && nv == ov.size() && ni == oi.size() &&
                (nv == 0 || std::memcmp(verts.data() + v0, ov.data(), nv * sizeof(b3gfx::Vertex)) == 0);
    for (std::size_t i = 0; same && i < ni; ++i) same = idx[i0 + i] == oi[i] + std::uint32_t(v0);
    const std::uint64_t n = g_fcheck_builds.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!same && g_fcheck_bad.fetch_add(1, std::memory_order_relaxed) < 20)
        std::printf("[b3live] SPARKS-2 fast check: build %llu differs (fast %zu vertices / %zu indices, CUT %zu / %zu)\n",
                     static_cast<unsigned long long>(n), nv, ni, ov.size(), oi.size());
    if (n % 200 == 0) fcheck_totals(false);
    return r;
}
}  // namespace

bool build_sparks(const ContactFx& c, const std::uint32_t cam914[4], std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx,
                  SparkStats* stats, int level, std::uint32_t half_bits) {
    const bool fast = cut_switch() && fast_switch();
    const bool cpu = cpu_switch();
    const std::uint64_t c0 = cpu ? thread_cpu_us() : 0;
    const bool r = fast && fast_check_switch() ? build_sparks_fast_check(c, cam914, verts, idx, stats, level, half_bits)
                                               : build_sparks_checked(c, cam914, verts, idx, stats, level, half_bits, fast);
    if (cpu) {
        const std::uint64_t c1 = thread_cpu_us();
        if (c0 != 0 && c1 >= c0) {   // (0: no clock here, the PC)
            const std::uint64_t us = c1 - c0;
            const std::uint64_t n = g_cpu_builds.fetch_add(1, std::memory_order_relaxed) + 1;
            g_cpu_us.fetch_add(us, std::memory_order_relaxed);
            std::uint64_t m = g_cpu_max.load(std::memory_order_relaxed);
            while (us > m && !g_cpu_max.compare_exchange_weak(m, us, std::memory_order_relaxed)) {}
            if (n % 2000 == 0) cpu_totals(false);
        }
    }
    return r;
}

int build_popcorn(const ContactFx& c, const Camera& game, const std::uint32_t trail_cam[10][4], float now, const Camera& view,
                  std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, std::vector<PopcornDraw>& draws, int level, float dt) {
    using namespace b3asset;
    if (!c.popcorn_valid || !game.valid || level <= 0) return 0;
    // the RwCamera inputs from the captured game camera (the interpreter check, b3vucheck_popcorn --capture, is exact
    // with these [C]); vu1DataXYZScale / Shift from the camera record (+0x120 block)
    PopcornCamera pc;
    for (int r = 0; r < 4; ++r)
        for (int l = 0; l < 3; ++l) pc.view[r][l] = fbits(game.screen[r][l]);
    pc.window_x = fbits(game.half_w);
    pc.recip_x = fbits(1.0f / game.half_w);
    pc.recip_y = fbits(1.0f / game.half_h);
    pc.near_ = fbits(game.znear);
    pc.far_ = fbits(game.zfar);
    std::uint32_t scale[4] = {}, shift[4] = {}, offset[4] = {};
    for (int l = 0; l < 3; ++l) { scale[l] = trail_cam[4][l]; shift[l] = trail_cam[5][l]; }
    // texture names by params index [C maStandardParams 0x4A4DB0 dump: docs/effects-survey.md ]
    static const char* const kNames[4] = {"fxpopcornspark", "fxpopcorndebris", "fxpopcorndebris", "fxpopcorndebris"};
    const float* at = view.m.r[2];
    const float* eye = view.m.r[3];
    float sr[3], up[3];   // screen right (the matrix's first row points screen left), up
    for (int k = 0; k < 3; ++k) { sr[k] = -view.m.r[0][k]; up[k] = view.m.r[1][k]; }
    int sprites = 0;
    std::vector<PopcornParticle> parts;
    std::vector<PopcornSprite> spr;
    for (int a = 0; a < 4; ++a) {
        const auto& s = c.popcorn[a];
        if (!s) continue;
        const std::uint32_t prm = rd32(s->head + 0x30) & ~0x30000000u;
        const int id = prm >= 0x4A4DB0 && prm < 0x4A4DB0 + 4 * 0x50 ? int((prm - 0x4A4DB0) / 0x50) : a;
        const PopcornParams p = popcorn_params_from_guest(c.popcorn_params + 0x50 * id);
        const int capy = int(rd32(s->head + 0x24));
        if (capy <= 0 || s->rec.size() < std::size_t(capy / 4) * 0x90) continue;
        const PopcornSetup su = popcorn_setup(popcorn_vu_static(p, pc, rd32(s->head + 0x10), scale, shift, offset, fbits(now), fbits(dt)));
        const float far_ = std::min(game.zfar, p.f(0x44));   // the clip box's far plane [C program, popcornshade.h]
        PopcornDraw d;
        d.array = a;
        d.alpha = rd32(s->head);
        d.texture = kNames[id & 3];
        d.first = std::uint32_t(idx.size());
        PopcornStState st = popcorn_st_start(su);
        for (const PopcornBatch& b : popcorn_batches(capy)) {
            if (std::size_t(b.first + b.blocks) * 0x90 > s->rec.size()) continue;
            std::vector<std::uint32_t> words(std::size_t(b.blocks) * 36);
            std::memcpy(words.data(), s->rec.data() + std::size_t(b.first) * 0x90, words.size() * 4);
            parts.clear();
            popcorn_particles(su, words.data(), b.blocks, nullptr, parts);   // nullptr: each particle at its own position
            if (parts.empty()) continue;
            // the program's ST pattern (alternating corners; the first sprite of each later batch one texel) for the
            // game camera's sprite order; a particle the game camera culled keeps (0,0)-(1,1)
            spr.clear();
            popcorn_project(su, parts, st, spr, nullptr);
            for (const PopcornParticle& q : parts) {
                if (level < 3 && !particle_kept(level, particle_id(std::uint32_t(a), 2u, std::uint32_t(b.first) * 4u + std::uint32_t(q.index)))) continue;
                float pos[3] = {bitsf(q.pos[0]), bitsf(q.pos[1]), bitsf(q.pos[2])};
                float dv[3] = {pos[0] - eye[0], pos[1] - eye[1], pos[2] - eye[2]};
                const float depth = dv[0] * at[0] + dv[1] * at[1] + dv[2] * at[2];
                if (!(depth > game.znear) || depth > far_) continue;   // the program's near / far clip (the GPU clips the sides)
                std::uint32_t fade[4];
                popcorn_fade(su, fbits(depth), fade);
                std::uint32_t rgba = 0;
                for (int ch = 0; ch < 4; ++ch) {
                    const float v = bitsf(q.colour[ch]) * bitsf(fade[ch]);
                    const int iv = v >= 2147483648.0f ? 0x7FFFFFFF : v <= -2147483648.0f ? int(0x80000000u) : int(v);   // FTOI0
                    rgba |= std::uint32_t(iv & 0xFF) << (8 * ch);                                                      // low 8 bits
                }
                float s0 = 0, t0 = 0, s1 = 1, t1 = 1;
                for (const PopcornSprite& g : spr)
                    if (g.index == q.index) { s0 = bitsf(g.st[0][0]); t0 = bitsf(g.st[0][1]); s1 = bitsf(g.st[1][0]); t1 = bitsf(g.st[1][1]); break; }
                const float h = level < 3 ? popcorn_view_half_extent(su, depth) * debris_size_scale(level) : popcorn_view_half_extent(su, depth);
                const float cs[4][2] = {{-1, 1}, {1, 1}, {-1, -1}, {1, -1}};   // TL, TR, BL, BR
                const float uv[4][2] = {{s0, t0}, {s1, t0}, {s0, t1}, {s1, t1}};
                const std::uint32_t b0 = std::uint32_t(verts.size());
                for (int v = 0; v < 4; ++v) {
                    b3gfx::Vertex o;
                    std::memset(&o, 0, sizeof o);
                    for (int k = 0; k < 3; ++k) o.pos[k] = pos[k] + (cs[v][0] * sr[k] + cs[v][1] * up[k]) * h;
                    o.normal[1] = 1;
                    o.uv[0] = uv[v][0];
                    o.uv[1] = uv[v][1];
                    o.rgba = rgba;
                    verts.push_back(o);
                }
                const std::uint32_t tri[6] = {b0, b0 + 1, b0 + 2, b0 + 2, b0 + 1, b0 + 3};
                idx.insert(idx.end(), tri, tri + 6);
                ++sprites;
            }
        }
        d.count = std::uint32_t(idx.size()) - d.first;
        if (d.count > 0) draws.push_back(d);
    }
    return sprites;
}

// build_popcorn's work in passes per array, the same values in the same order (sparks.h)
int build_popcorn_fast(const ContactFx& c, const Camera& game, const std::uint32_t trail_cam[10][4], float now, const Camera& view,
                       std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, std::vector<PopcornDraw>& draws, int level, float dt,
                       PopcornScratch& w, bool hw) {
    if (!c.popcorn_valid || !game.valid || level <= 0) return 0;
    int sprites = 0;
    for (int a = 0; a < 4; ++a) sprites += build_popcorn_fast_array(a, c, game, trail_cam, now, view, verts, idx, draws, level, dt, w, hw);
    return sprites;
}

// build_popcorn_fast's body for one array (its set-up made again per call: the same operations on the same inputs)
int build_popcorn_fast_array(int a, const ContactFx& c, const Camera& game, const std::uint32_t trail_cam[10][4], float now, const Camera& view,
                             std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, std::vector<PopcornDraw>& draws, int level,
                             float dt, PopcornScratch& w, bool hw) {
    using namespace b3asset;
    if (!c.popcorn_valid || !game.valid || level <= 0 || a < 0 || a >= 4) return 0;
    PopcornCamera pc;
    for (int r = 0; r < 4; ++r)
        for (int l = 0; l < 3; ++l) pc.view[r][l] = fbits(game.screen[r][l]);
    pc.window_x = fbits(game.half_w);
    pc.recip_x = fbits(1.0f / game.half_w);
    pc.recip_y = fbits(1.0f / game.half_h);
    pc.near_ = fbits(game.znear);
    pc.far_ = fbits(game.zfar);
    std::uint32_t scale[4] = {}, shift[4] = {}, offset[4] = {};
    for (int l = 0; l < 3; ++l) { scale[l] = trail_cam[4][l]; shift[l] = trail_cam[5][l]; }
    static const char* const kNames[4] = {"fxpopcornspark", "fxpopcorndebris", "fxpopcorndebris", "fxpopcorndebris"};
    const float* at = view.m.r[2];
    const float* eye = view.m.r[3];
    float sr[3], up[3];
    for (int k = 0; k < 3; ++k) { sr[k] = -view.m.r[0][k]; up[k] = view.m.r[1][k]; }
    int sprites = 0;
    {   // (the one array a; the body as it was in the loop over the four)
        const auto& s = c.popcorn[a];
        if (!s) return 0;
        const std::uint32_t prm = rd32(s->head + 0x30) & ~0x30000000u;
        const int id = prm >= 0x4A4DB0 && prm < 0x4A4DB0 + 4 * 0x50 ? int((prm - 0x4A4DB0) / 0x50) : a;
        const PopcornParams p = popcorn_params_from_guest(c.popcorn_params + 0x50 * id);
        const int capy = int(rd32(s->head + 0x24));
        if (capy <= 0 || s->rec.size() < std::size_t(capy / 4) * 0x90) return 0;
        const PopcornSetup su = popcorn_setup(popcorn_vu_static(p, pc, rd32(s->head + 0x10), scale, shift, offset, fbits(now), fbits(dt)));
        const float far_ = std::min(game.zfar, p.f(0x44));
        PopcornDraw d;
        d.array = a;
        d.alpha = rd32(s->head);
        d.texture = kNames[id & 3];
        d.first = std::uint32_t(idx.size());
        // pass 1 (float unit): every live particle's centre, colour and ST, batch by batch
        PopcornStState st = popcorn_st_start(su);
        w.live.clear();
        popcorn_live(su, s->rec.data(), s->rec.size(), capy, st, w.live, hw);
        // pass 2 (host, round to nearest): the effect level and the displayed camera's near / far clip
        w.keep.clear();
        w.depth.clear();
        for (std::size_t i = 0; i < w.live.size(); ++i) {
            const PopcornLive& q = w.live[i];
            if (level < 3 && !particle_kept(level, particle_id(std::uint32_t(a), 2u, q.slot))) continue;
            const float pos[3] = {bitsf(q.pos[0]), bitsf(q.pos[1]), bitsf(q.pos[2])};
            const float dv[3] = {pos[0] - eye[0], pos[1] - eye[1], pos[2] - eye[2]};
            const float depth = dv[0] * at[0] + dv[1] * at[1] + dv[2] * at[2];
            if (!(depth > game.znear) || depth > far_) continue;
            w.keep.push_back(std::uint32_t(i));
            w.depth.push_back(fbits(depth));
        }
        const std::size_t n = w.keep.size();
        // pass 3 (float unit): the depth fades
        if (w.fade.size() < 4 * n) w.fade.resize(4 * n);
        popcorn_fade_n(su, w.depth.data(), n, w.fade.data(), hw);
        // pass 4 (host): the sprites, written in place
        const std::size_t v0 = verts.size(), i0 = idx.size();
        verts.resize(v0 + 4 * n);   // value-initialised: every byte zero (b3gfx::Vertex has no padding), as the memset
        idx.resize(i0 + 6 * n);
        const float cs[4][2] = {{-1, 1}, {1, 1}, {-1, -1}, {1, -1}};
        const float sz = level < 3 ? debris_size_scale(level) : 1.0f;
        for (std::size_t k = 0; k < n; ++k) {
            const PopcornLive& q = w.live[w.keep[k]];
            const float pos[3] = {bitsf(q.pos[0]), bitsf(q.pos[1]), bitsf(q.pos[2])};
            const float depth = bitsf(w.depth[k]);
            std::uint32_t rgba = 0;
            for (int ch = 0; ch < 4; ++ch) {
                const float v = bitsf(q.colour[ch]) * bitsf(w.fade[4 * k + std::size_t(ch)]);
                const int iv = v >= 2147483648.0f ? 0x7FFFFFFF : v <= -2147483648.0f ? int(0x80000000u) : int(v);   // FTOI0
                rgba |= std::uint32_t(iv & 0xFF) << (8 * ch);
            }
            const float s0 = bitsf(q.st[0][0]), t0 = bitsf(q.st[0][1]), s1 = bitsf(q.st[1][0]), t1 = bitsf(q.st[1][1]);
            const float h = level < 3 ? popcorn_view_half_extent(su, depth) * sz : popcorn_view_half_extent(su, depth);
            const float uv[4][2] = {{s0, t0}, {s1, t0}, {s0, t1}, {s1, t1}};
            const std::uint32_t b0 = std::uint32_t(v0 + 4 * k);
            b3gfx::Vertex* o = verts.data() + b0;
            for (int v = 0; v < 4; ++v) {
                for (int e = 0; e < 3; ++e) o[v].pos[e] = pos[e] + (cs[v][0] * sr[e] + cs[v][1] * up[e]) * h;
                o[v].normal[1] = 1;
                o[v].uv[0] = uv[v][0];
                o[v].uv[1] = uv[v][1];
                o[v].rgba = rgba;
            }
            std::uint32_t* t = idx.data() + i0 + 6 * k;
            t[0] = b0; t[1] = b0 + 1; t[2] = b0 + 2; t[3] = b0 + 2; t[4] = b0 + 1; t[5] = b0 + 3;
        }
        sprites += int(n);
        d.count = std::uint32_t(idx.size()) - d.first;
        if (d.count > 0) draws.push_back(d);
    }
    return sprites;
}

// ---- CRASH60 WP-A POPCORN-GPU (sparks.h) ----
namespace {
// the array's params index (build_popcorn_fast_array's), its capacity; false when the array is not drawn
bool popcorn_gpu_array(int a, const ContactFx& c, int& id, int& capy) {
    if (!c.popcorn_valid || a < 0 || a >= 4) return false;
    const auto& s = c.popcorn[a];
    if (!s) return false;
    const std::uint32_t prm = rd32(s->head + 0x30) & ~0x30000000u;
    id = prm >= 0x4A4DB0 && prm < 0x4A4DB0 + 4 * 0x50 ? int((prm - 0x4A4DB0) / 0x50) : a;
    capy = int(rd32(s->head + 0x24));
    return capy > 0 && s->rec.size() >= std::size_t(capy / 4) * 0x90;
}
}  // namespace

bool popcorn_gpu_array_info(int a, const ContactFx& c, PopcornGpuArrayInfo& out) {
    int id = 0, capy = 0;
    if (!popcorn_gpu_array(a, c, id, capy)) return false;
    static const char* const kNames[4] = {"fxpopcornspark", "fxpopcorndebris", "fxpopcorndebris", "fxpopcorndebris"};
    const b3asset::PopcornParams p = b3asset::popcorn_params_from_guest(c.popcorn_params + 0x50 * id);
    out.alpha = rd32(c.popcorn[a]->head);
    out.texture = kNames[id & 3];
    out.lifetime = p.f(0xC);
    return true;
}

namespace {
// SIXTY-OPT Batch 2 #2 (sparks.h pack_popcorn_gpu_array; B3NATIVE_POPCORN_PACK2=1|2)
int popcorn_pack2_env() {
    static const int v = [] {
        const char* e = std::getenv("B3NATIVE_POPCORN_PACK2");
        const int m = e && *e ? std::atoi(e) : 0;
        const int r = m == 1 || m == 2 ? m : 0;
        if (r) {
            std::printf("[b3live] SIXTY-OPT POPCORN_PACK2 (B3NATIVE_POPCORN_PACK2 %d, exact): the crash debris GPU pack sized once and written in "
                        "place (the kept slots listed first, no 4 push_backs a sprite)%s\n",
                        r, r == 2 ? "; =2: every pack also made the old way and compared byte for byte" : "");
            std::fflush(stdout);
        }
        return r;
    }();
    return v;
}
struct Pack2Check { std::atomic<unsigned long long> packs{0}, sprites{0}, bad{0}; };
Pack2Check& pack2_check() {
    static Pack2Check c;
    return c;
}
}  // namespace

// SIXTY-OPT POPCORN_PACK2: the same slots in the same order with the same 4 vertices each as the pack below
static int pack_popcorn_gpu_array2(const std::uint8_t* rec, std::size_t bytes, int a, int capy, float lo, float hi, int level,
                                   std::vector<b3gfx::Vertex>& out, std::vector<std::uint32_t>* slots) {
    thread_local std::vector<std::uint32_t> kept;
    kept.clear();
    for (const b3asset::PopcornBatch& b : b3asset::popcorn_batches(capy)) {   // (the pack's own batch walk and tests)
        if (std::size_t(b.first + b.blocks) * 0x90 > bytes) continue;
        for (int k = 0; k < b.blocks; ++k) {
            const std::uint8_t* B = rec + std::size_t(b.first + k) * 0x90;
            for (int j = 0; j < 4; ++j) {
                const float ts = bitsf(rd32(B + 4 * j));
                if (!(ts >= lo && ts < hi)) continue;
                const std::uint32_t slot = std::uint32_t(4 * (b.first + k) + j);
                if (level < 3 && !particle_kept(level, particle_id(std::uint32_t(a), 2u, slot))) continue;
                kept.push_back(slot);
            }
        }
    }
    const std::size_t base = out.size();
    out.resize(base + 4 * kept.size());
    b3gfx::Vertex* w = out.data() + base;
    for (const std::uint32_t slot : kept) {
        const std::uint8_t* B = rec + std::size_t(slot / 4u) * 0x90;
        const int j = int(slot & 3u);
        const std::uint8_t* P = B + 16 + 32 * j;
        const std::uint8_t* V = B + 32 + 32 * j;
        b3gfx::Vertex& o = w[0];
        std::memcpy(o.pos, P, 12);
        std::memcpy(o.normal, V, 12);
        o.uv[0] = bitsf(rd32(B + 4 * j));
        std::memcpy(&o.uv[1], P + 12, 4);
        std::memcpy(&o.rgba, V + 12, 4);
        o.extra[0] = 0;
        o.extra[1] = std::uint16_t(slot & 1u);
        for (int v = 1; v < 4; ++v) {
            w[v] = o;
            w[v].extra[0] = std::uint16_t(v);
        }
        w += 4;
    }
    if (slots) slots->insert(slots->end(), kept.begin(), kept.end());
    return int(kept.size());
}

int pack_popcorn_gpu_array(int a, const ContactFx& c, float lo, float hi, int level, std::vector<b3gfx::Vertex>& out,
                           std::vector<std::uint32_t>* slots) {
    int id = 0, capy = 0;
    if (level <= 0 || !popcorn_gpu_array(a, c, id, capy)) return 0;
    if (const int p2 = popcorn_pack2_env(); p2 != 0) {   // SIXTY-OPT POPCORN_PACK2
        const std::size_t base = out.size();
        const int n2 = pack_popcorn_gpu_array2(c.popcorn[a]->rec.data(), c.popcorn[a]->rec.size(), a, capy, lo, hi, level, out, slots);
        if (p2 == 2) {   // the check: the old pack of the same array into its own vector, compared byte for byte
            thread_local std::vector<b3gfx::Vertex> ref;
            ref.clear();
            const int n1 = [&] {
                std::vector<b3gfx::Vertex>& o = ref;
                int n = 0;
                const std::uint8_t* rec = c.popcorn[a]->rec.data();
                const std::size_t bytes = c.popcorn[a]->rec.size();
                for (const b3asset::PopcornBatch& b : b3asset::popcorn_batches(capy)) {
                    if (std::size_t(b.first + b.blocks) * 0x90 > bytes) continue;
                    for (int k = 0; k < b.blocks; ++k) {
                        const std::uint8_t* B = rec + std::size_t(b.first + k) * 0x90;
                        for (int j = 0; j < 4; ++j) {
                            const float ts = bitsf(rd32(B + 4 * j));
                            if (!(ts >= lo && ts < hi)) continue;
                            const std::uint32_t slot = std::uint32_t(4 * (b.first + k) + j);
                            if (level < 3 && !particle_kept(level, particle_id(std::uint32_t(a), 2u, slot))) continue;
                            const std::uint8_t* P = B + 16 + 32 * j;
                            const std::uint8_t* V = B + 32 + 32 * j;
                            b3gfx::Vertex v1;
                            std::memset(&v1, 0, sizeof v1);
                            std::memcpy(v1.pos, P, 12);
                            std::memcpy(v1.normal, V, 12);
                            v1.uv[0] = ts;
                            std::memcpy(&v1.uv[1], P + 12, 4);
                            std::memcpy(&v1.rgba, V + 12, 4);
                            v1.extra[1] = std::uint16_t(slot & 1u);
                            for (int v = 0; v < 4; ++v) {
                                v1.extra[0] = std::uint16_t(v);
                                o.push_back(v1);
                            }
                            ++n;
                        }
                    }
                }
                return n;
            }();
            Pack2Check& ck = pack2_check();
            const unsigned long long packs = ++ck.packs;
            ck.sprites += static_cast<unsigned long long>(n2);
            const bool same = n1 == n2 && out.size() - base == ref.size() &&
                              (ref.empty() || std::memcmp(out.data() + base, ref.data(), ref.size() * sizeof ref[0]) == 0);
            if (!same)
                std::printf("[b3live] SIXTY-OPT POPCORN_PACK2 check: array %d differs (%d / %d sprites) (%llu of %llu packs)\n", a, n2, n1,
                            ++ck.bad, packs);
            else if (packs % 2000 == 0)
                std::printf("[b3live] SIXTY-OPT POPCORN_PACK2 check: %llu packs, %llu sprites, %llu differ\n", packs, ck.sprites.load(),
                            ck.bad.load());
        }
        return n2;
    }
    const std::uint8_t* rec = c.popcorn[a]->rec.data();
    const std::size_t bytes = c.popcorn[a]->rec.size();
    int n = 0;
    for (const b3asset::PopcornBatch& b : b3asset::popcorn_batches(capy)) {   // (the batches build_popcorn_fast_array reads)
        if (std::size_t(b.first + b.blocks) * 0x90 > bytes) continue;
        for (int k = 0; k < b.blocks; ++k) {
            const std::uint8_t* B = rec + std::size_t(b.first + k) * 0x90;
            for (int j = 0; j < 4; ++j) {
                const float ts = bitsf(rd32(B + 4 * j));
                if (!(ts >= lo && ts < hi)) continue;
                const std::uint32_t slot = std::uint32_t(4 * (b.first + k) + j);
                if (level < 3 && !particle_kept(level, particle_id(std::uint32_t(a), 2u, slot))) continue;
                const std::uint8_t* P = B + 16 + 32 * j;
                const std::uint8_t* V = B + 32 + 32 * j;
                b3gfx::Vertex o;
                std::memset(&o, 0, sizeof o);
                std::memcpy(o.pos, P, 12);
                std::memcpy(o.normal, V, 12);
                o.uv[0] = ts;
                std::memcpy(&o.uv[1], P + 12, 4);
                std::memcpy(&o.rgba, V + 12, 4);
                o.extra[1] = std::uint16_t(slot & 1u);
                for (int v = 0; v < 4; ++v) {
                    o.extra[0] = std::uint16_t(v);
                    out.push_back(o);
                }
                if (slots) slots->push_back(slot);
                ++n;
            }
        }
    }
    return n;
}

bool popcorn_gpu_uniforms(int a, const ContactFx& c, const Camera& game, const std::uint32_t trail_cam[10][4], float now, const Camera& view,
                          int level, float dt, float u[32]) {
    using namespace b3asset;
    int id = 0, capy = 0;
    if (level <= 0 || !game.valid || !popcorn_gpu_array(a, c, id, capy)) return false;
    // build_popcorn_fast_array's set-up, unchanged
    PopcornCamera pc;
    for (int r = 0; r < 4; ++r)
        for (int l = 0; l < 3; ++l) pc.view[r][l] = fbits(game.screen[r][l]);
    pc.window_x = fbits(game.half_w);
    pc.recip_x = fbits(1.0f / game.half_w);
    pc.recip_y = fbits(1.0f / game.half_h);
    pc.near_ = fbits(game.znear);
    pc.far_ = fbits(game.zfar);
    std::uint32_t scale[4] = {}, shift[4] = {}, offset[4] = {};
    for (int l = 0; l < 3; ++l) { scale[l] = trail_cam[4][l]; shift[l] = trail_cam[5][l]; }
    const PopcornParams p = popcorn_params_from_guest(c.popcorn_params + 0x50 * id);
    const PopcornSetup su = popcorn_setup(popcorn_vu_static(p, pc, rd32(c.popcorn[a]->head + 0x10), scale, shift, offset, fbits(now), fbits(dt)));
    const float far_ = std::min(game.zfar, p.f(0x44));
    const float sz = level < 3 ? debris_size_scale(level) : 1.0f;
    u[0] = bitsf(su.now);
    u[1] = bitsf(su.dead);
    u[2] = bitsf(su.grav[1]);
    u[3] = bitsf(su.size) * sz;
    for (int l = 0; l < 4; ++l) {
        u[4 + l] = bitsf(su.c0[l]);
        u[8 + l] = bitsf(su.dc[l]);
        u[12 + l] = bitsf(su.fade[l]);
    }
    for (int k = 0; k < 3; ++k) {
        u[16 + k] = view.m.r[3][k];
        u[20 + k] = view.m.r[2][k];
        u[24 + k] = -view.m.r[0][k];
        u[28 + k] = view.m.r[1][k];
    }
    u[19] = game.znear;
    u[23] = far_;
    u[27] = 0.0f;
    u[31] = 0.0f;
    return true;
}

void popcorn_gpu_eval(const float u[32], const b3gfx::Vertex& v, PopcornGpuVertex& o) {
    o = PopcornGpuVertex{};
    float vw;
    std::memcpy(&vw, &v.rgba, 4);
    const float ts = v.uv[0];
    const float a = ts - u[0], d = ts - u[1], sq = a * a;
    float p[4] = {v.pos[0] - v.normal[0] * a, v.pos[1] - v.normal[1] * a + u[2] * sq, v.pos[2] - v.normal[2] * a, v.uv[1] - vw * a + u[2] * sq};
    p[1] = std::max(p[1], p[3]);
    const float dv[3] = {p[0] - u[16], p[1] - u[17], p[2] - u[18]};
    const float depth = dv[0] * u[20] + dv[1] * u[21] + dv[2] * u[22];
    o.live = a < 0.0f && d >= 0.0f && depth > u[19] && depth <= u[23];
    if (!o.live) return;
    for (int ch = 0; ch < 4; ++ch) {
        const float col = u[4 + ch] + u[8 + ch] * sq;
        const float f = 1.0f + u[12 + ch] * depth;
        const float x = col * f;
        const int iv = x >= 2147483648.0f ? 0x7FFFFFFF : x <= -2147483648.0f ? int(0x80000000u) : int(x);   // FTOI0
        o.rgba |= std::uint32_t(iv & 0xFF) << (8 * ch);
    }
    const float h = u[3] * std::sqrt(std::fabs(depth));
    const int k = v.extra[0];
    const float cx = (k == 1 || k == 3) ? 1.0f : -1.0f, cy = k < 2 ? 1.0f : -1.0f;
    for (int e = 0; e < 3; ++e) o.pos[e] = p[e] + (u[24 + e] * cx + u[28 + e] * cy) * h;
    const float s0 = v.extra[1] ? 1.0f : 0.0f, s1 = 1.0f - s0;
    o.uv[0] = cx > 0.0f ? s1 : s0;
    o.uv[1] = cy > 0.0f ? s0 : s1;
}

// RACE-60 crash windows (c) (sparks.h B3VITA_FX_FILL / B3VITA_FX_TRIM): a texture's alpha mask.
struct FxAlphaMask {
    int gw = 0, gh = 0;   // the cells
    int w0 = 0, h0 = 0;   // the largest level 0 (texels): the sprite's mip level against it
    static constexpr int kReach = 3;
    static constexpr int kThr = 5;
    static constexpr int thr(int j) { return j <= 0 ? 0 : j == 1 ? 7 : j == 2 ? 31 : j == 3 ? 63 : 127; }
    static int bucket(int cf) {   // cf: the vertex alpha byte (0: nothing shows; the highest bucket, still a superset)
        const int t = cf > 0 ? 254 / cf : 1 << 20;
        int j = 0;
        while (j + 1 < kThr && thr(j + 1) <= t) ++j;
        return j;
    }
    std::vector<std::uint16_t> sat[kReach][kThr];   // (gw + 1) x (gh + 1)
    int count(int k, int j, int x0, int y0, int x1, int y1) const {   // cells x0..x1, y0..y1 (inclusive) above thr(j)
        const std::uint16_t* s = sat[k][j].data();
        const int W = gw + 1;
        return int(s[(y1 + 1) * W + x1 + 1]) - int(s[y0 * W + x1 + 1]) - int(s[(y1 + 1) * W + x0]) + int(s[y0 * W + x0]);
    }
    std::size_t bytes() const { return sizeof *this + std::size_t(kReach) * std::size_t(kThr) * sat[0][0].size() * sizeof(std::uint16_t); }
};

namespace {
std::mutex g_fxm_mu;
std::map<std::string, std::shared_ptr<const FxAlphaMask>> g_fxm;   // a null mask: tried, none

std::shared_ptr<const FxAlphaMask> fx_alpha_mask_build(const b3asset::DecodedRaster& r) {
    std::vector<const std::vector<b3asset::Image>*> chains;
    if (!r.levels.empty()) chains.push_back(&r.levels);
    if (!r.original.empty()) chains.push_back(&r.original);
    if (chains.empty()) return nullptr;
    int W = 0, H = 0;
    for (const auto* c : chains) {
        const b3asset::Image& l0 = (*c)[0];
        if (l0.w <= 0 || l0.h <= 0 || l0.w > 4096 || l0.h > 4096 || l0.rgba.size() < std::size_t(l0.w) * std::size_t(l0.h) * 4u) return nullptr;
        W = std::max(W, l0.w);
        H = std::max(H, l0.h);
    }
    auto m = std::make_shared<FxAlphaMask>();
    m->w0 = W;
    m->h0 = H;
    m->gw = std::min(W, 128);
    m->gh = std::min(H, 128);
    const int gw = m->gw, gh = m->gh;
    std::vector<std::uint8_t> cells(std::size_t(gw) * std::size_t(gh), 0);   // reach k's largest alpha a cell, so far
    // each chain's current level's alpha bytes
    struct Plane { int w = 0, h = 0; std::vector<std::uint8_t> a; };
    std::vector<Plane> cur(chains.size());
    for (int k = 0; k < FxAlphaMask::kReach; ++k) {
        for (std::size_t c = 0; c < chains.size(); ++c) {
            const std::vector<b3asset::Image>& ch = *chains[c];
            Plane& p = cur[c];
            const int lw = std::max(1, ch[0].w >> k), lh = std::max(1, ch[0].h >> k);
            if (k > 0 && p.w == 1 && p.h == 1) continue;   // (the chain's last level: nothing smaller)
            const bool given = std::size_t(k) < ch.size() && ch[std::size_t(k)].w == lw && ch[std::size_t(k)].h == lh;
            if (given && ch[std::size_t(k)].rgba.size() < std::size_t(lw) * std::size_t(lh) * 4u) return nullptr;   // (a compressed level: no alpha here)
            Plane n;
            n.w = lw;
            n.h = lh;
            n.a.assign(std::size_t(lw) * std::size_t(lh), 0);
            if (given) {
                const std::uint8_t* px = ch[std::size_t(k)].rgba.data();
                for (std::size_t i = 0; i < n.a.size(); ++i) n.a[i] = px[4 * i + 3];
            } else {   // (made from the level above: the largest of its 2 x 2, the backend's clamped indices)
                for (int y = 0; y < lh; ++y)
                    for (int x = 0; x < lw; ++x) {
                        const int x0 = std::min(2 * x, p.w - 1), x1 = std::min(2 * x + 1, p.w - 1);
                        const int y0 = std::min(2 * y, p.h - 1), y1 = std::min(2 * y + 1, p.h - 1);
                        n.a[std::size_t(y) * lw + x] = std::max(std::max(p.a[std::size_t(y0) * p.w + x0], p.a[std::size_t(y0) * p.w + x1]),
                                                                std::max(p.a[std::size_t(y1) * p.w + x0], p.a[std::size_t(y1) * p.w + x1]));
                    }
            }
            p = std::move(n);
            for (int y = 0; y < p.h; ++y)
                for (int x = 0; x < p.w; ++x) {
                    const std::uint8_t a = p.a[std::size_t(y) * p.w + x];
                    if (!a) continue;
                    const int cx0 = std::max(0, int(std::floor((double(x) - 1.5) * gw / p.w)));
                    const int cx1 = std::min(gw - 1, int(std::ceil((double(x) + 2.5) * gw / p.w)) - 1);
                    const int cy0 = std::max(0, int(std::floor((double(y) - 1.5) * gh / p.h)));
                    const int cy1 = std::min(gh - 1, int(std::ceil((double(y) + 2.5) * gh / p.h)) - 1);
                    for (int cy = cy0; cy <= cy1; ++cy) {
                        std::uint8_t* row = cells.data() + std::size_t(cy) * std::size_t(gw);
                        for (int cx = cx0; cx <= cx1; ++cx) row[cx] = std::max(row[cx], a);
                    }
                }
        }
        // the prefix counts of the cells above each threshold
        for (int j = 0; j < FxAlphaMask::kThr; ++j) {
            const int t = FxAlphaMask::thr(j);
            std::vector<std::uint16_t>& s = m->sat[k][j];
            s.assign(std::size_t(gw + 1) * std::size_t(gh + 1), 0);
            for (int y = 0; y < gh; ++y) {
                unsigned run = 0;
                for (int x = 0; x < gw; ++x) {
                    run += int(cells[std::size_t(y) * gw + x]) > t ? 1u : 0u;
                    s[std::size_t(y + 1) * std::size_t(gw + 1) + std::size_t(x + 1)] =
                        std::uint16_t(s[std::size_t(y) * std::size_t(gw + 1) + std::size_t(x + 1)] + run);
                }
            }
        }
    }
    return m;
}
}  // namespace

std::shared_ptr<const FxAlphaMask> fx_alpha_mask_find(const std::string& tex) {
    std::lock_guard<std::mutex> lk(g_fxm_mu);
    const auto it = g_fxm.find(tex);
    return it == g_fxm.end() ? nullptr : it->second;
}
bool fx_alpha_mask_known(const std::string& tex) {
    std::lock_guard<std::mutex> lk(g_fxm_mu);
    return g_fxm.count(tex) != 0;
}
void fx_alpha_mask_make(const std::string& tex, const b3asset::DecodedRaster* r) {
    std::shared_ptr<const FxAlphaMask> m = r ? fx_alpha_mask_build(*r) : nullptr;
    std::lock_guard<std::mutex> lk(g_fxm_mu);
    g_fxm[tex] = std::move(m);
}
void fx_alpha_mask_clear() {
    std::lock_guard<std::mutex> lk(g_fxm_mu);
    g_fxm.clear();
}
std::size_t fx_alpha_mask_bytes() {
    std::lock_guard<std::mutex> lk(g_fxm_mu);
    std::size_t n = 0;
    for (const auto& kv : g_fxm) if (kv.second) n += kv.second->bytes();
    return n;
}

namespace {
// a box's share of the game's screen (clip [-1, 1]^2 = 1 screen), clipped to it
float fx_screen_area(float x0, float x1, float y0, float y1) {
    if (!std::isfinite(x0) || !std::isfinite(x1) || !std::isfinite(y0) || !std::isfinite(y1)) return 0.0f;
    const float w = std::min(std::max(x0, x1), 1.0f) - std::max(std::min(x0, x1), -1.0f);
    const float h = std::min(std::max(y0, y1), 1.0f) - std::max(std::min(y0, y1), -1.0f);
    return w > 0.0f && h > 0.0f ? w * h * 0.25f : 0.0f;
}
// The UV box [ua, ub] x [va, vb] against mask m at reach k and threshold bucket j: false when no cell of it can show
bool fx_kept_box(const FxAlphaMask* m, int k, int j, float ua, float ub, float va, float vb, float box[4]) {
    auto cell = [](float u, int g) {
        const float c = std::floor(u * float(g));
        return c < 0.0f ? 0 : c > float(g - 1) ? g - 1 : int(c);
    };
    const int cx0 = cell(ua, m->gw), cx1 = cell(ub, m->gw), cy0 = cell(va, m->gh), cy1 = cell(vb, m->gh);
    if (m->count(k, j, cx0, cy0, cx1, cy1) == 0) return false;
    int lo = cx0, hi = cx1;
    while (lo < hi) { const int mid = (lo + hi) / 2; if (m->count(k, j, cx0, cy0, mid, cy1) > 0) hi = mid; else lo = mid + 1; }
    const int fx0 = lo;
    lo = cx0; hi = cx1;
    while (lo < hi) { const int mid = (lo + hi + 1) / 2; if (m->count(k, j, mid, cy0, cx1, cy1) > 0) lo = mid; else hi = mid - 1; }
    const int fx1 = lo;
    lo = cy0; hi = cy1;
    while (lo < hi) { const int mid = (lo + hi) / 2; if (m->count(k, j, cx0, cy0, cx1, mid) > 0) hi = mid; else lo = mid + 1; }
    const int fy0 = lo;
    lo = cy0; hi = cy1;
    while (lo < hi) { const int mid = (lo + hi + 1) / 2; if (m->count(k, j, cx0, mid, cx1, cy1) > 0) lo = mid; else hi = mid - 1; }
    const int fy1 = lo;
    box[0] = fx0 == 0 ? ua : std::max(ua, float(fx0) / float(m->gw));
    box[1] = fx1 == m->gw - 1 ? ub : std::min(ub, float(fx1 + 1) / float(m->gw));
    box[2] = fy0 == 0 ? va : std::max(va, float(fy0) / float(m->gh));
    box[3] = fy1 == m->gh - 1 ? vb : std::min(vb, float(fy1 + 1) / float(m->gh));
    return true;
}
// One sprite (corners TL TR BL BR at v[0..3], their screen places s[0..7]) against its texture's mask
int fx_trim_sprite(const b3asset::ParticleVertex* v, const float* s, const float* px, const FxAlphaMask* m, float f[4], int* why) {
    *why = 3;
    const b3asset::ParticleVertex &tl = v[0], &tr = v[1], &bl = v[2], &br = v[3];
    if (tl.s != bl.s || tr.s != br.s || tl.t != tr.t || bl.t != br.t || tl.s == tr.s || tl.t == bl.t) return 0;
    if (std::memcmp(tl.rgba, tr.rgba, 4) != 0 || std::memcmp(tl.rgba, bl.rgba, 4) != 0 || std::memcmp(tl.rgba, br.rgba, 4) != 0) return 0;
    if (!std::isfinite(tl.s) || !std::isfinite(tr.s) || !std::isfinite(tl.t) || !std::isfinite(bl.t)) return 0;
    float len = 0.0f;
    for (int e = 0; e < 3; ++e) len += std::fabs(tr.pos[e] - tl.pos[e]) + std::fabs(bl.pos[e] - tl.pos[e]);
    if (!(len > 0.0f) || !std::isfinite(len)) return 0;
    for (int e = 0; e < 3; ++e)   // a parallelogram (the corners' depths the same)
        if (!(std::fabs(tl.pos[e] + br.pos[e] - tr.pos[e] - bl.pos[e]) <= 1e-4f * len)) return 0;
    if (!m) { *why = 2; return 0; }
    // the mip level the sampler can reach: texels a pixel, with the PS2's pixels x 0.75 for the native's (fewer pixels:
    // a higher level, so more cells: the safe side; 960 x 544 has more pixels than 640 x 448 for the same view)
    const float pxw = std::fabs(s[2] - s[0]) * px[0] * 0.75f, pxh = std::fabs(s[5] - s[1]) * px[1] * 0.75f;
    if (!(pxw > 0.0f) || !(pxh > 0.0f) || !std::isfinite(pxw) || !std::isfinite(pxh)) return 0;
    const float rho = std::max(std::fabs(tr.s - tl.s) * float(m->w0) / pxw, std::fabs(bl.t - tl.t) * float(m->h0) / pxh);
    if (!std::isfinite(rho)) return 0;
    const int k = rho <= 1.0f ? 0 : int(std::ceil(std::log2(rho)));
    if (k >= FxAlphaMask::kReach) { *why = 1; return 0; }
    const float ua = std::min(tl.s, tr.s), ub = std::max(tl.s, tr.s), va = std::min(tl.t, bl.t), vb = std::max(tl.t, bl.t);
    *why = 0;
    float box[4];
    if (!fx_kept_box(m, k, FxAlphaMask::bucket(tl.rgba[3]), ua, ub, va, vb, box)) return 2;
    const float ulo = box[0], uhi = box[1], vlo = box[2], vhi = box[3];
    // [lo_, hi_] of the sprite's [a, b] as fractions from the corner's o along d (d < 0: o is b, the fractions run
    // down)
    auto frac = [](float lo_, float hi_, float a, float b, float o, float d, float* f0, float* f1) {
        *f0 = 0.0f;
        *f1 = 1.0f;
        if (d > 0.0f) {
            if (lo_ > a) *f0 = (lo_ - o) / d;
            if (hi_ < b) *f1 = (hi_ - o) / d;
        } else {
            if (hi_ < b) *f0 = (hi_ - o) / d;
            if (lo_ > a) *f1 = (lo_ - o) / d;
        }
        *f0 = std::min(std::max(*f0, 0.0f), 1.0f);
        *f1 = std::min(std::max(*f1, 0.0f), 1.0f);
    };
    frac(ulo, uhi, ua, ub, tl.s, tr.s - tl.s, &f[0], &f[1]);
    frac(vlo, vhi, va, vb, tl.t, bl.t - tl.t, &f[2], &f[3]);
    if (!(f[1] > f[0]) || !(f[3] > f[2])) { *why = 3; return 0; }   // (rounding: kept whole)
    if (f[0] == 0.0f && f[1] == 1.0f && f[2] == 0.0f && f[3] == 1.0f) return 0;
    return 1;
}
// As fx_trim_sprite (0 as it is, 1 cut to f[0..3]: the fractions along TL -> TR (f0..f1) and TL -> BL (f2..f3), 2 left
// out; `why` alike) for a quad that is The kept part
//   one colour
//   a parallelogram in the world, in UV (any affine UV: rotated texture frames too) and on the game's screen
//   at a mip level <= 2: texels a pixel from the screen Jacobian
int fx_trim_quad(const b3asset::ParticleVertex* v, const float* s, const float* px, const FxAlphaMask* m, float f[4], int* why) {
    *why = 3;
    const b3asset::ParticleVertex &tl = v[0], &tr = v[1], &bl = v[2], &br = v[3];
    if (std::memcmp(tl.rgba, tr.rgba, 4) != 0 || std::memcmp(tl.rgba, bl.rgba, 4) != 0 || std::memcmp(tl.rgba, br.rgba, 4) != 0) return 0;
    for (int c = 0; c < 4; ++c)
        if (!std::isfinite(v[c].s) || !std::isfinite(v[c].t)) return 0;
    for (int c = 0; c < 8; ++c)
        if (!std::isfinite(s[c])) return 0;
    float len = 0.0f;
    for (int e = 0; e < 3; ++e) len += std::fabs(tr.pos[e] - tl.pos[e]) + std::fabs(bl.pos[e] - tl.pos[e]);
    if (!(len > 0.0f) || !std::isfinite(len)) return 0;
    for (int e = 0; e < 3; ++e)   // (1e-5: a few float steps; a looser parallelogram moves the cut quad's diagonal off the old one's planes)
        if (!(std::fabs(tl.pos[e] + br.pos[e] - tr.pos[e] - bl.pos[e]) <= 1e-5f * len)) return 0;
    const float du1 = tr.s - tl.s, dv1 = tr.t - tl.t, du2 = bl.s - tl.s, dv2 = bl.t - tl.t;
    const float uvlen = std::fabs(du1) + std::fabs(dv1) + std::fabs(du2) + std::fabs(dv2);
    if (!(uvlen > 0.0f) || !std::isfinite(uvlen)) return 0;
    if (!(std::fabs(tl.s + br.s - tr.s - bl.s) <= 1e-5f * uvlen) || !(std::fabs(tl.t + br.t - tr.t - bl.t) <= 1e-5f * uvlen)) return 0;
    if (!(std::fabs(du1 * dv2 - du2 * dv1) > 1e-6f * uvlen * uvlen)) return 0;   // (a UV frame of no area)
    // the screen in PS2 pixels x 0.75 (the native's at >= 600 wide: B3VITA_3D_SCALE below 600 turns the trim off)
    float X[4], Y[4];
    for (int c = 0; c < 4; ++c) {
        X[c] = s[2 * c] * px[0] * 0.75f;
        Y[c] = s[2 * c + 1] * px[1] * 0.75f;
    }
    const float e1x = X[1] - X[0], e1y = Y[1] - Y[0], e2x = X[2] - X[0], e2y = Y[2] - Y[0];
    const float slen = std::fabs(e1x) + std::fabs(e1y) + std::fabs(e2x) + std::fabs(e2y);
    if (!(slen > 0.0f) || !std::isfinite(slen)) return 0;
    if (!(std::fabs(X[0] + X[3] - X[1] - X[2]) <= 0.25f + 1e-3f * slen) || !(std::fabs(Y[0] + Y[3] - Y[1] - Y[2]) <= 0.25f + 1e-3f * slen)) return 0;
    const float det = e1x * e2y - e2x * e1y;
    if (!(std::fabs(det) > 1e-3f) || !std::isfinite(det)) return 0;
    if (!m) { *why = 2; return 0; }
    // texels a pixel: G E^-1 (G: the edges in texels, E: on the screen), its x and y columns
    const float g1u = du1 * float(m->w0), g1v = dv1 * float(m->h0), g2u = du2 * float(m->w0), g2v = dv2 * float(m->h0);
    const float jxu = (g1u * e2y - g2u * e1y) / det, jxv = (g1v * e2y - g2v * e1y) / det;
    const float jyu = (g2u * e1x - g1u * e2x) / det, jyv = (g2v * e1x - g1v * e2x) / det;
    const float rho = 1.0625f * std::max(std::fabs(jxu) + std::fabs(jxv), std::fabs(jyu) + std::fabs(jyv));
    if (!std::isfinite(rho)) return 0;
    const int k = rho <= 1.0f ? 0 : int(std::ceil(std::log2(rho)));
    if (k >= FxAlphaMask::kReach) { *why = 1; return 0; }
    const float ua = std::min(std::min(tl.s, tr.s), std::min(bl.s, br.s)), ub = std::max(std::max(tl.s, tr.s), std::max(bl.s, br.s));
    const float va = std::min(std::min(tl.t, tr.t), std::min(bl.t, br.t)), vb = std::max(std::max(tl.t, tr.t), std::max(bl.t, br.t));
    *why = 0;
    float box[4];
    if (!fx_kept_box(m, k, FxAlphaMask::bucket(tl.rgba[3]), ua, ub, va, vb, box)) return 2;
    // the unit square in (a, b), uv = TL + a (TR - TL) + b (BL - TL), clipped to the box's bounding sides
    struct P2 { double a, b; };
    P2 poly[12], tmp[12];
    int n = 4;
    poly[0] = {0.0, 0.0}; poly[1] = {1.0, 0.0}; poly[2] = {1.0, 1.0}; poly[3] = {0.0, 1.0};
    const double eps = 1e-6;
    // half-plane sg x (uv(a, b)[comp] - lim) >= 0
    auto clip = [&](int comp, double lim, double sg) {
        const double o = comp == 0 ? double(tl.s) : double(tl.t);
        const double da = comp == 0 ? double(du1) : double(dv1), db = comp == 0 ? double(du2) : double(dv2);
        auto val = [&](const P2& q) { return sg * (o + q.a * da + q.b * db - lim); };
        int m2 = 0;
        for (int i = 0; i < n; ++i) {
            const P2& A = poly[i];
            const P2& B = poly[(i + 1) % n];
            const double fa = val(A), fb = val(B);
            if (fa >= 0.0) tmp[m2++] = A;
            if ((fa >= 0.0) != (fb >= 0.0)) {
                const double t = fa / (fa - fb);
                tmp[m2++] = {A.a + t * (B.a - A.a), A.b + t * (B.b - A.b)};
            }
        }
        n = m2;
        for (int i = 0; i < n; ++i) poly[i] = tmp[i];
    };
    if (box[0] > ua) clip(0, double(box[0]) - eps, 1.0);
    if (n > 0 && box[1] < ub) clip(0, double(box[1]) + eps, -1.0);
    if (n > 0 && box[2] > va) clip(1, double(box[2]) - eps, 1.0);
    if (n > 0 && box[3] < vb) clip(1, double(box[3]) + eps, -1.0);
    if (n == 0) return 2;   // (no point of the quad maps into the box)
    double a0 = 1.0, a1 = 0.0, b0 = 1.0, b1 = 0.0;
    for (int i = 0; i < n; ++i) {
        a0 = std::min(a0, poly[i].a); a1 = std::max(a1, poly[i].a);
        b0 = std::min(b0, poly[i].b); b1 = std::max(b1, poly[i].b);
    }
    auto lo_ = [](double x) { return x <= 1e-6 ? 0.0f : float(std::min(x - 1e-7, 1.0)); };   // (rounded outwards)
    auto hi_ = [](double x) { return x >= 1.0 - 1e-6 ? 1.0f : float(std::max(x + 1e-7, 0.0)); };
    f[0] = lo_(a0); f[1] = hi_(a1); f[2] = lo_(b0); f[3] = hi_(b1);
    if (!(f[1] > f[0]) || !(f[3] > f[2])) { *why = 3; return 0; }   // (rounding: kept whole)
    if (f[0] == 0.0f && f[1] == 1.0f && f[2] == 0.0f && f[3] == 1.0f) return 0;
    return 1;
}
// (c2) a strip quad's four vertices (TL TR BL BR as built) cut to f[0..3] (fx_trim_quad): each new corner the four old
// corners' bilinear mix (on a kept edge exactly; an old corner keeps its own bits), position and UV alike
void fx_cut_quad(b3gfx::Vertex* q, const float f[4]) {
    const b3gfx::Vertex c0[4] = {q[0], q[1], q[2], q[3]};
    const float fu[4] = {f[0], f[1], f[0], f[1]}, fv[4] = {f[2], f[2], f[3], f[3]};
    auto mix = [&](float a, float b, float c, float d, float u, float w) {   // corners a (TL) b (TR) c (BL) d (BR)
        const float top = u == 0.0f ? a : u == 1.0f ? b : a + u * (b - a);
        const float bot = u == 0.0f ? c : u == 1.0f ? d : c + u * (d - c);
        return w == 0.0f ? top : w == 1.0f ? bot : top + w * (bot - top);
    };
    for (int j = 0; j < 4; ++j) {
        const bool eu = fu[j] == 0.0f || fu[j] == 1.0f, ev = fv[j] == 0.0f || fv[j] == 1.0f;
        if (eu && ev) {
            q[j] = c0[(fu[j] == 1.0f ? 1 : 0) + (fv[j] == 1.0f ? 2 : 0)];
            continue;
        }
        b3gfx::Vertex o = c0[0];
        for (int e = 0; e < 3; ++e) o.pos[e] = mix(c0[0].pos[e], c0[1].pos[e], c0[2].pos[e], c0[3].pos[e], fu[j], fv[j]);
        for (int e = 0; e < 2; ++e) o.uv[e] = mix(c0[0].uv[e], c0[1].uv[e], c0[2].uv[e], c0[3].uv[e], fu[j], fv[j]);
        q[j] = o;
    }
}
// a triangle's screen share (its corners held to the screen: a rough clip)
float fx_tri_area(const b3asset::ParticlePacket& p, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
    auto cl = [](float x) { return std::isfinite(x) ? std::min(std::max(x, -1.0f), 1.0f) : 0.0f; };
    const float ax = cl(p.scr[2 * a]), ay = cl(p.scr[2 * a + 1]), bx = cl(p.scr[2 * b]), by = cl(p.scr[2 * b + 1]);
    const float cx = cl(p.scr[2 * c]), cy = cl(p.scr[2 * c + 1]);
    return 0.125f * std::fabs((bx - ax) * (cy - ay) - (cx - ax) * (by - ay));   // (half the cross product over the clip square's 4)
}
void fx_tri_fill(ParticleFill& fl, const b3asset::ParticlePacket& p, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
    fl.scr[p.array] += fx_tri_area(p, a, b, c);
    ++fl.tris;   // (c2) a triangle not in a strip quad
}

// RACE-60 r2 user option B3VITA_FX_SMOKE_CAP (PICTURE CHANGE, default off; sparks.h FxCapStats): which units
// build_particles leaves out so the build's fill (fx_screen_area / fx_tri_area) is at most `cap` screens.
void fx_cap_plan(const std::vector<b3asset::ParticlePacket>& pk, const float cam[3], float cap, std::vector<std::uint8_t>& drop, FxCapStats& st) {
    struct Unit {
        float area, d2;
        std::uint32_t alpha, at, n;
    };
    std::vector<Unit> u;
    std::size_t total = 0;
    for (const b3asset::ParticlePacket& p : pk) total += p.v.size();
    drop.assign(total, 0);
    auto faint = [](const b3asset::ParticlePacket& p, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
        return p.v[a].rgba[3] < 2 && p.v[b].rgba[3] < 2 && p.v[c].rgba[3] < 2;
    };
    auto dist2 = [cam](const b3asset::ParticleVertex& v) {
        const float dx = v.pos[0] - cam[0], dy = v.pos[1] - cam[1], dz = v.pos[2] - cam[2];
        const float d = dx * dx + dy * dy + dz * dz;
        return std::isfinite(d) ? d : 0.0f;
    };
    std::uint32_t vo = 0;
    for (const b3asset::ParticlePacket& p : pk) {
        const std::uint32_t nv = std::uint32_t(p.v.size());
        if (p.scr.size() == 2 * p.v.size()) {
            if (p.sprite) {
                for (std::uint32_t k = 0; k + 3 < nv; k += 4) {
                    if (faint(p, k, k + 1, k + 2) && p.v[k + 3].rgba[3] < 2) continue;
                    const float* sc = p.scr.data() + 2 * k;   // TL x y, TR x y, BL x y, BR x y
                    const float a = fx_screen_area(sc[0], sc[2], sc[1], sc[5]);
                    std::uint32_t am = 0;
                    for (std::uint32_t j = 0; j < 4; ++j) am = std::max<std::uint32_t>(am, p.v[k + j].rgba[3]);
                    if (a > 0.0f) u.push_back(Unit{a, dist2(p.v[k]), am, vo + k, 1});
                }
            } else if ((p.prim & 7) == 4) {   // a run: the drawing kicks k0 ..
                for (std::uint32_t k = 2; k < nv;) {
                    if (p.v[k].adc) { ++k; continue; }
                    const std::uint32_t k0 = k;
                    float a = 0.0f;
                    for (; k < nv && !p.v[k].adc; ++k)
                        if (!faint(p, k - 2, k - 1, k)) a += fx_tri_area(p, k - 2, k - 1, k);
                    std::uint32_t am = 0;
                    for (std::uint32_t j = k0 - 2; j < k; ++j) am = std::max<std::uint32_t>(am, p.v[j].rgba[3]);
                    if (a > 0.0f) u.push_back(Unit{a, dist2(p.v[k0]), am, vo + k0, k - k0});
                }
            } else if ((p.prim & 7) == 3) {
                for (std::uint32_t k = 2; k < nv; k += 3) {
                    if (faint(p, k - 2, k - 1, k)) continue;
                    const float a = fx_tri_area(p, k - 2, k - 1, k);
                    const std::uint32_t am = std::max<std::uint32_t>(p.v[k - 2].rgba[3], std::max<std::uint32_t>(p.v[k - 1].rgba[3], p.v[k].rgba[3]));
                    if (a > 0.0f) u.push_back(Unit{a, dist2(p.v[k - 2]), am, vo + k, 1});
                }
            }
        }
        vo += nv;
    }
    float sum = 0.0f;
    for (const Unit& x : u) sum += x.area;
    st.scr = sum;
    st.units = std::uint32_t(u.size());
    if (!(sum > cap)) return;
    std::vector<std::uint32_t> order(u.size());
    for (std::uint32_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&u](std::uint32_t l, std::uint32_t r) {
        const Unit& a = u[l];
        const Unit& b = u[r];
        if ((a.alpha >> 3) != (b.alpha >> 3)) return (a.alpha >> 3) < (b.alpha >> 3);   // the faintest first
        if (a.d2 != b.d2) return a.d2 > b.d2;                                              // then the most distant
        return a.at > b.at;                                                                // then the latest built
    });
    float left = sum;
    for (std::uint32_t i : order) {
        if (!(left > cap)) break;
        const Unit& x = u[i];
        for (std::uint32_t j = 0; j < x.n; ++j) drop[x.at + j] = 1;
        left -= x.area;
        st.dropped += x.area;
        ++st.left_out;
        st.max_alpha = std::max(st.max_alpha, x.alpha);
    }
}
}  // namespace

namespace {
struct KeepCtx {
    int smoke_level, debris_level;
};
bool particle_array_is_debris(int array) { return array < 6; }   // fxdebris, fxgravel, fxsnow, fxglass: the debris family
int particle_level_of(const KeepCtx& k, int array, int bank) { return (bank == 1 || particle_array_is_debris(array)) ? k.debris_level : k.smoke_level; }
bool particle_keep(void* user, int array, int bank, int slot) {
    const KeepCtx& k = *static_cast<const KeepCtx*>(user);
    return particle_kept(particle_level_of(k, array, bank), particle_id(std::uint32_t(array) + 8u, std::uint32_t(bank), std::uint32_t(slot)));
}
}  // namespace

bool build_particles(const ContactFx& c, bool crash, int smoke_level, int debris_level, b3asset::ParticleVu& vu,
                     std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, std::vector<ParticleDraw>& draws,
                     ParticleBuildStats* stats, float time_add, const ParticleTrimIn* trim) {
    using namespace b3asset;
    if (!c.particles_valid || !c.particle_cam || !vu.loaded() || (smoke_level <= 0 && debris_level <= 0)) return false;
    ParticleArrayIn in[kParticleArrays];
    const KeepCtx kc{smoke_level, debris_level};
    bool any = false;
    for (int a = 0; a < kParticleArrays; ++a) {
        const auto& s = c.particles[a];
        if (!s) continue;
        for (int b = 0; b < 2; ++b) {
            const int lv = particle_level_of(kc, a, b);
            const std::uint32_t capy = rd32(s->head + (b == 0 ? 0xE8 : 0x114) + 0x14);
            if (lv <= 0 || s->rec[b].size() != particle_bank_bytes(capy)) continue;
            if (!particle_bank_dispatched(s->head, b, crash, c.particle_skip, s->params[0x5D])) continue;
            in[a].head = s->head;
            in[a].bank[b].rec = s->rec[b].data();
            in[a].bank[b].capacity = capy;
            in[a].bank[b].dispatch = true;
            any = true;
        }
    }
    if (!any) return false;
    std::vector<ParticlePacket> pk;
    ParticleStats ps;
    std::string why;
    const bool thin = smoke_level < 3 || debris_level < 3;
    if (!vu.run(c.particle_cam->data(), in, pk, &ps, &why, thin ? &particle_keep : nullptr, const_cast<KeepCtx*>(&kc), -1e30f, time_add)) return false;
    if (stats) { stats->vu = ps; }
    const std::size_t i0 = idx.size();
    (void)i0;
    // RACE-60 crash windows (c) (sparks.h B3VITA_FX_FILL / B3VITA_FX_TRIM): null / both off: nothing below runs
    const bool fx_on = trim && (trim->fill || trim->trim) && stats;
    std::vector<b3gfx::Vertex>* fx_ref = fx_on && trim->trim ? trim->ref : nullptr;
    std::shared_ptr<const FxAlphaMask> fx_mask[kParticleArrays];
    bool fx_mask_got[kParticleArrays] = {};
    // RACE-60 r2 B3VITA_FX_SMOKE_CAP (sparks.h FxCapStats; PICTURE CHANGE): cap 0 (default): cap_drop stays empty,
    // nothing changes
    std::vector<std::uint8_t> cap_drop;
    if (trim && trim->cap > 0.0f) {
        float cam[3];
        std::memcpy(cam, c.particle_cam->data() + 0xD0, sizeof cam);   // (the particle log's cam)
        FxCapStats cs;
        fx_cap_plan(pk, cam, trim->cap, cap_drop, cs);
        if (stats) stats->cap = cs;
    }
    std::size_t cap_next = 0;
    for (const ParticlePacket& p : pk) {
        const std::size_t cap_vo = cap_next;   // (this packet's first vertex in cap_drop)
        cap_next += p.v.size();
        auto cap_out = [&](std::uint32_t k) { return !cap_drop.empty() && cap_drop[cap_vo + k] != 0; };
        const std::uint32_t base = std::uint32_t(verts.size());
        const std::uint32_t first = std::uint32_t(idx.size());
        for (const ParticleVertex& v : p.v) {
            b3gfx::Vertex o;
            std::memset(&o, 0, sizeof o);
            o.pos[0] = v.pos[0]; o.pos[1] = v.pos[1]; o.pos[2] = v.pos[2];
            o.normal[1] = 1;
            o.uv[0] = v.s;
            o.uv[1] = v.t;
            o.rgba = std::uint32_t(v.rgba[0]) | std::uint32_t(v.rgba[1]) << 8 | std::uint32_t(v.rgba[2]) << 16 | std::uint32_t(v.rgba[3]) << 24;
            verts.push_back(o);
            if (fx_ref) fx_ref->push_back(o);   // (the verify build: the untrimmed vertex beside it)
        }
        // vertices with next to no opacity (RGBA alpha under 2 of 128) draw nothing visible: dropped before they cost
        // fill
        auto faint = [&](std::uint32_t a, std::uint32_t b, std::uint32_t c) { return p.v[a].rgba[3] < 2 && p.v[b].rgba[3] < 2 && p.v[c].rgba[3] < 2; };
        const bool fx_scr = fx_on && p.array >= 0 && p.array < kParticleArrays && p.scr.size() == 2 * p.v.size();
        if (p.sprite) {
            // the draw's blend keeps Cd where As = 0 (GS ALPHA C = As, D = Cd; not FIX, not D = 0)
            const bool fx_blend = ((p.alpha >> 4) & 3u) == 0 && ((p.alpha >> 6) & 3u) == 1;
            const FxAlphaMask* fx_m = nullptr;
            if (fx_scr && fx_blend) {
                if (!fx_mask_got[p.array]) {
                    fx_mask_got[p.array] = true;
                    if (c.particles[p.array]) fx_mask[p.array] = fx_alpha_mask_find(std::string(c.particles[p.array]->tex));
                }
                fx_m = fx_mask[p.array].get();
            }
            for (std::uint32_t k = 0; k + 3 < p.v.size(); k += 4) {
                if (faint(k, k + 1, k + 2) && p.v[k + 3].rgba[3] < 2) continue;
                if (cap_out(k)) continue;   // RACE-60 r2 B3VITA_FX_SMOKE_CAP: left out
                if (fx_scr) {   // the sprite's screen share; what the mask cuts
                    ParticleFill& fl = stats->fill;
                    const float* sc = p.scr.data() + 2 * k;   // TL x y, TR x y, BL x y, BR x y
                    const float full = fx_screen_area(sc[0], sc[2], sc[1], sc[5]);
                    fl.scr[p.array] += full;
                    ++fl.sprites;
                    float f[4] = {0, 1, 0, 1};
                    int why = 3;
                    const int r = fx_blend ? fx_trim_sprite(&p.v[k], sc, p.px, fx_m, f, &why) : 0;
                    if (r == 0) {
                        if (why == 1) ++fl.lod;
                        else if (why == 2) ++fl.nomask;
                        else if (why == 3) ++fl.other;
                    } else {
                        const float kept = r == 2 ? 0.0f
                                                  : fx_screen_area(sc[0] + f[0] * (sc[2] - sc[0]), sc[0] + f[1] * (sc[2] - sc[0]),
                                                                   sc[1] + f[2] * (sc[5] - sc[1]), sc[1] + f[3] * (sc[5] - sc[1]));
                        fl.trim[p.array] += std::max(0.0f, full - kept);
                        if (r == 2) ++fl.dropped;
                        else ++fl.trimmed;
                    }
                    if (r != 0 && trim->trim) {
                        b3gfx::Vertex* q = verts.data() + base + k;
                        const b3gfx::Vertex c0[4] = {q[0], q[1], q[2], q[3]};   // TL TR BL BR as built
                        if (r == 2) {
                            if (!fx_ref) continue;   // nothing of it can show: left out
                            for (int j = 0; j < 4; ++j) q[j] = c0[0];   // (the verify build: a zero-area quad in its place)
                        } else {
                            const float fu[4] = {f[0], f[1], f[0], f[1]}, fv[4] = {f[2], f[2], f[3], f[3]};
                            const float du = c0[1].uv[0] - c0[0].uv[0], dv = c0[2].uv[1] - c0[0].uv[1];
                            for (int j = 0; j < 4; ++j) {
                                const bool eu = fu[j] == 0.0f || fu[j] == 1.0f, ev = fv[j] == 0.0f || fv[j] == 1.0f;
                                if (eu && ev) {   // an old corner: its own bits
                                    q[j] = c0[(fu[j] == 1.0f ? 1 : 0) + (fv[j] == 1.0f ? 2 : 0)];
                                    continue;
                                }
                                b3gfx::Vertex o = c0[0];
                                // (review: the four corners' bilinear mix, so a cut corner on a kept edge lies on that
                                // edge, TR..BR or BL..BR included: the affine TL-based mix put it off the BR edges by
                                // the parallelogram check's tolerance, up to 1e-4 of the sprite, and pixels along a
                                // visible edge could flip; for an exact parallelogram the two are the same point)
                                for (int e = 0; e < 3; ++e) {
                                    const float top = fu[j] == 0.0f ? c0[0].pos[e] : fu[j] == 1.0f ? c0[1].pos[e]
                                                                    : c0[0].pos[e] + fu[j] * (c0[1].pos[e] - c0[0].pos[e]);
                                    const float bot = fu[j] == 0.0f ? c0[2].pos[e] : fu[j] == 1.0f ? c0[3].pos[e]
                                                                    : c0[2].pos[e] + fu[j] * (c0[3].pos[e] - c0[2].pos[e]);
                                    o.pos[e] = fv[j] == 0.0f ? top : fv[j] == 1.0f ? bot : top + fv[j] * (bot - top);
                                }
                                o.uv[0] = fu[j] == 0.0f ? c0[0].uv[0] : fu[j] == 1.0f ? c0[1].uv[0] : c0[0].uv[0] + fu[j] * du;
                                o.uv[1] = fv[j] == 0.0f ? c0[0].uv[1] : fv[j] == 1.0f ? c0[2].uv[1] : c0[0].uv[1] + fv[j] * dv;
                                q[j] = o;
                            }
                        }
                    }
                }
                const std::uint32_t b0 = base + k, tri[6] = {b0, b0 + 1, b0 + 2, b0 + 2, b0 + 1, b0 + 3};
                idx.insert(idx.end(), tri, tri + 6);
                if (stats) ++stats->quads;
            }
        } else if ((p.prim & 7) == 4) {   // a triangle per drawing kick once three vertices are in (ADC vertices only
            // shift in)
            const bool fx_blend = fx_scr && ((p.alpha >> 4) & 3u) == 0 && ((p.alpha >> 6) & 3u) == 1;
            const FxAlphaMask* fx_m = nullptr;
            if (fx_blend) {
                if (!fx_mask_got[p.array]) {
                    fx_mask_got[p.array] = true;
                    if (c.particles[p.array]) fx_mask[p.array] = fx_alpha_mask_find(std::string(c.particles[p.array]->tex));
                }
                fx_m = fx_mask[p.array].get();
            }
            const std::uint32_t nv = std::uint32_t(p.v.size());
            for (std::uint32_t k = 2; k < nv; ++k) {
                if (p.v[k].adc || faint(k - 2, k - 1, k)) continue;
                if (cap_out(k)) continue;   // RACE-60 r2 B3VITA_FX_SMOKE_CAP
                if (fx_scr && k + 1 < nv && !p.v[k + 1].adc && (k < 4 || p.v[k - 2].adc) && (k < 3 || p.v[k - 1].adc) &&
                    (k + 2 >= nv || p.v[k + 2].adc) && (k + 3 >= nv || p.v[k + 3].adc)) {
                    ParticleFill& fl = stats->fill;
                    const bool faint2 = faint(k - 1, k, k + 1);
                    const float full = fx_tri_area(p, k - 2, k - 1, k) + (faint2 ? 0.0f : fx_tri_area(p, k - 1, k, k + 1));
                    fl.scr[p.array] += full;
                    ++fl.quads;
                    float f[4] = {0, 1, 0, 1};
                    int why = 3;
                    const int r = fx_blend ? fx_trim_quad(&p.v[k - 2], p.scr.data() + 2 * (k - 2), p.px, fx_m, f, &why) : 0;
                    if (r == 0) {
                        if (why == 1) ++fl.qlod;
                        else if (why == 2) ++fl.qnomask;
                        else if (why == 3) ++fl.qother;
                    } else {   // (one colour: faint2 is false)
                        const float kept = r == 2 ? 0.0f : full * (f[1] - f[0]) * (f[3] - f[2]);
                        fl.trim[p.array] += std::max(0.0f, full - kept);
                        if (r == 2) ++fl.qdropped;
                        else ++fl.qtrimmed;
                    }
                    if (r != 0 && trim->trim) {
                        b3gfx::Vertex* q = verts.data() + base + (k - 2);
                        if (r == 2) {
                            if (!fx_ref) { ++k; continue; }   // nothing of it can show: both triangles left out
                            const b3gfx::Vertex v0 = q[0];
                            for (int j = 0; j < 4; ++j) q[j] = v0;   // (the verify build: zero-area triangles in their place)
                        } else {
                            fx_cut_quad(q, f);
                        }
                    }
                    idx.push_back(base + k - 2); idx.push_back(base + k - 1); idx.push_back(base + k);
                    if (stats) ++stats->triangles;
                    if (!faint2) {
                        idx.push_back(base + k - 1); idx.push_back(base + k); idx.push_back(base + k + 1);
                        if (stats) ++stats->triangles;
                    }
                    ++k;   // (k + 1's triangle done here)
                    continue;
                }
                idx.push_back(base + k - 2); idx.push_back(base + k - 1); idx.push_back(base + k);
                if (stats) ++stats->triangles;
                if (fx_scr) fx_tri_fill(stats->fill, p, k - 2, k - 1, k);   // RACE-60 crash windows (c)
            }
        } else if ((p.prim & 7) == 3) {   // TRIANGLE
            for (std::uint32_t k = 2; k < p.v.size(); k += 3) {
                if (faint(k - 2, k - 1, k)) continue;
                if (cap_out(k)) continue;   // RACE-60 r2 B3VITA_FX_SMOKE_CAP: left out
                idx.push_back(base + k - 2); idx.push_back(base + k - 1); idx.push_back(base + k);
                if (stats) ++stats->triangles;
                if (fx_scr) fx_tri_fill(stats->fill, p, k - 2, k - 1, k);   // RACE-60 crash windows (c)
            }
        }
        const std::uint32_t count = std::uint32_t(idx.size()) - first;
        if (count == 0) continue;
        const char* tex = c.particles[p.array] ? c.particles[p.array]->tex : "";
        if (!draws.empty() && draws.back().array == p.array && draws.back().alpha == p.alpha && draws.back().test == p.test && draws.back().first + draws.back().count == first) {
            draws.back().count += count;   // consecutive packets of one array and state: one draw
        } else {
            ParticleDraw d;
            d.array = p.array;
            d.bank = p.bank;
            d.texture = tex;
            d.alpha = p.alpha;
            d.test = p.test;
            d.first = first;
            d.count = count;
            draws.push_back(std::move(d));
        }
    }
    if (std::getenv("B3PORT_PARTICLE_LOG") && !pk.empty()) {
        float cp[3]; std::memcpy(cp, c.particle_cam->data() + 0xD0, 12);
        for (std::size_t k = 0; k < pk.size() && k < 12; ++k) {
            const auto& p = pk[k];
            std::fprintf(stderr, "  pk array %d bank %d tex %s prim 0x%x alpha 0x%llx%s test 0x%llx%s nv %zu v0 (%.2f %.2f %.2f) st (%.2f %.2f) rgba %d %d %d %d  cam (%.2f %.2f %.2f)\n", p.array, p.bank,
                         c.particles[p.array]->tex, p.prim, static_cast<unsigned long long>(p.alpha), p.has_alpha ? "" : "(inh)", static_cast<unsigned long long>(p.test), p.has_test ? "" : "(inh)", p.v.size(),
                         p.v[0].pos[0], p.v[0].pos[1], p.v[0].pos[2], p.v[0].s, p.v[0].t, p.v[0].rgba[0], p.v[0].rgba[1], p.v[0].rgba[2], p.v[0].rgba[3], cp[0], cp[1], cp[2]);
        }
    }
    if (stats) stats->banks = int(pk.size());
    return !draws.empty();
}

}  // namespace b3replay
