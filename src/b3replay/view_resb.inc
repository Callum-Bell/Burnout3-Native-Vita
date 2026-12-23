// fewer draws a frame; included at the end of view.cpp; the core in resb_core.h.
//   1 = the EXACT scheduler. At load (build_scene's reorder hook) each scene's unit statics of the opaque phase
//   2 = the EQUIVALENT free order (both passes without the conflict test: the upper bound; ties may flip, as WB=2's).
//   3 = A census of mode 2 (13 checks, 4 with a difference: 22 / 551 / 3 / 457 px) put 1011 of its 1033 pixels in pass
//   0 = off

#include "resb_core.h"

#include <mutex>
#if defined(__vita__)
#include <pthread.h>
#else
#include <thread>
#endif

namespace b3replay {

namespace {
constexpr int kResbDefault = 0;
int resb_env(const char* k, int def) {
    const char* e = std::getenv(k);
    return e && *e ? std::atoi(e) : def;
}
bool resb_phase1(const b3gfx::DrawItem& it) {   // the GXM backend's phase_of == 1 (the opaque phase) for a unit item
    return !it.post_fog && !it.effect && !it.overlay && it.shading != b3gfx::Shading::kSky &&
           !(it.blend == b3gfx::Blend::kAlpha && it.shading != b3gfx::Shading::kCar);
}
bool resb_line(const b3gfx::DrawItem& it) { return it.shading == b3gfx::Shading::kTrack && it.track_type == 3; }
// the material has an alpha test (the GXM backend's item_discards before gpu2's proof): the device proves per DRAW
// whether it can discard (its UV box) and ALATE draws the ones that can after the plain ones
bool resb_atest(const b3gfx::DrawItem& it) {
    if (it.overlay || it.shading == b3gfx::Shading::kCar || resb_line(it)) return false;
    const int model = int(it.shading);
    const unsigned test = it.gs_test;
    const float aref = it.blend == b3gfx::Blend::kAlphaTest ? it.alpha_ref : 0.0f;
    return model == 0 ? aref > 0.0f : model <= 2 ? (test & 1u) && ((test >> 12) & 3u) == 0 && ((test >> 1) & 7u) != 1 : false;
}
}  // namespace

struct View::Resb {
    int mode = 0, passes = 3;
    // a census difference falls back 3 -> 1 -> off
    std::atomic<int> rule{1};
    int atest_mode = 1;   // B3NATIVE_RESB_ATEST: 0 alpha-tested unit items are barriers, 1 never merged (fixed statics)
    bool analysed = false, split = false;
    std::vector<float> box;               // per gid: its world box (6 floats; lo > hi: none)
    std::vector<resb::Geo> geo0, geo1;
    float gap = 0.08f;                    // world boxes apart by more: no common depth on any pixel
    std::uint64_t tests = 0;
    // the layout (build_scene's hook), by item index
    std::vector<std::int32_t> grp[2];      // 0 high, 1 LOD: the item's layout group (-1 none)
    std::vector<std::int32_t> gsize[2];    // a group's members
    std::vector<std::vector<std::int32_t>> gmem[2];   // a group's members in layout order (item indices)
    std::vector<std::int32_t> gidx[2];     // the item's place in gmem (-1 none)
    std::size_t lay_items[2] = {0, 0}, lay_groups[2] = {0, 0}, lay_multi[2] = {0, 0};
    // per gid (high item k: k; LOD item k: nh + k)
    std::size_t nh = 0, nl = 0;
    std::vector<std::uint8_t> kind;
    std::vector<std::int32_t> key;
    std::vector<std::uint32_t> fi;
    std::vector<std::int32_t> unit;        // per gid: its unit (-1 none)
    std::vector<char> inst;                // per gid: a unit instance
    std::vector<std::uint32_t> hi_uf, lo_uf, inl;   // per unit: drawn high / LOD in this list (stamp)
    std::uint32_t uframe = 0;
    int bridge = 4000;                     // B3NATIVE_RESB_BRIDGE: a gap's indices at most (0: no bridging)
    std::int32_t n_keys = 0;
    std::uint64_t n_kind[5] = {0, 0, 0, 0, 0};
    std::uint64_t n_classes = 0, n_class_multi = 0;
    // the conflict analysis
    struct Src {
        const b3asset::Model* m = nullptr;
        std::uint32_t first = 0, count = 0;
        float M[16];
        bool ident = true;
    };
    std::vector<resb::Item> items;
    std::vector<Src> src;
    resb::Analysis an;
    std::vector<std::uint32_t> off, part;
    double budget_ms = 8000.0;
    bool running = false, reported = false;
#if defined(__vita__)
    pthread_t th{};
#else
    std::thread th;
#endif
    ~Resb() {   // (a View destroyed without clear(): the thread joined while the scenes it reads still stand: declared before resb_)
        if (!running) return;
#if defined(__vita__)
        pthread_join(th, nullptr);
#else
        if (th.joinable()) th.join();
#endif
    }
    bool ready = false;              // the scheduler may run
    std::atomic<bool> dead{false};   // a verify census differed
    void tris(std::size_t i, std::vector<resb::Tri>& out) const {
        const Src& s = src[i];
        const b3asset::Model& m = *s.m;
        const std::size_t nv = m.vertices.size();
        for (std::uint32_t t = s.first; t + 2 < s.first + s.count && t + 2 < m.indices.size(); t += 3) {
            resb::Tri tr;
            bool ok = true;
            for (int c = 0; c < 3 && ok; ++c) {
                const std::uint32_t vi = m.indices[t + std::uint32_t(c)];
                if (vi >= nv) { ok = false; break; }
                const float* p = m.vertices[vi].pos;
                if (s.ident) {
                    for (int a = 0; a < 3; ++a) tr.v[3 * c + a] = p[a];
                } else {
                    for (int a = 0; a < 3; ++a) tr.v[3 * c + a] = s.M[a] * p[0] + s.M[4 + a] * p[1] + s.M[8 + a] * p[2] + s.M[12 + a];
                }
            }
            if (ok) out.push_back(tr);
        }
    }
    // the analysis's result kept on disk (routecache's folder, resb_<hash>.bin; the hash covers every item's kind,
    // flags and triangles and the rule's version): a route's later loads read it (B3NATIVE_RESB_CACHE=0: never)
    std::string cache_dir;
    std::string cache_path(std::uint64_t h) const {
        char b[40];
        std::snprintf(b, sizeof b, "/resb_%016llx.bin", (unsigned long long)h);
        return cache_dir + b;
    }
    void run() {
        using Edges = std::vector<std::pair<std::uint32_t, std::uint32_t>>;
        std::function<bool(std::uint64_t, Edges&)> load;
        std::function<void(std::uint64_t, const Edges&)> save;
        if (!cache_dir.empty()) {
            load = [this](std::uint64_t h, Edges& out) {
                std::FILE* f = std::fopen(cache_path(h).c_str(), "rb");
                if (!f) return false;
                std::uint32_t head[4] = {0, 0, 0, 0};
                std::uint64_t hh = 0;
                bool ok = std::fread(head, 4, 4, f) == 4 && head[0] == 0x42523342u && head[1] == resb::kRuleVersion &&
                          std::fread(&hh, 8, 1, f) == 1 && hh == h;
                if (ok) {
                    out.resize(head[2]);
                    ok = head[2] == 0 || std::fread(out.data(), sizeof out[0], out.size(), f) == out.size();
                }
                std::fclose(f);
                if (!ok) out.clear();
                return ok;
            };
            save = [this](std::uint64_t h, const Edges& e) {
                const std::string path = cache_path(h), tmp = path + ".tmp";
                std::FILE* f = std::fopen(tmp.c_str(), "wb");
                if (!f) return;
                const std::uint32_t head[4] = {0x42523342u, resb::kRuleVersion, std::uint32_t(e.size()), 0};
                bool ok = std::fwrite(head, 4, 4, f) == 4 && std::fwrite(&h, 8, 1, f) == 1 &&
                          (e.empty() || std::fwrite(e.data(), sizeof e[0], e.size(), f) == e.size());
                ok = std::fclose(f) == 0 && ok;
                if (ok) {
                    std::remove(path.c_str());
                    ok = std::rename(tmp.c_str(), path.c_str()) == 0;
                }
                if (!ok) std::remove(tmp.c_str());
            };
        }
        resb::analyse(items, [this](std::size_t i, std::vector<resb::Tri>& out) { tris(i, out); }, budget_ms, an, load, save);
    }
    // per list
    resb::Scheduler sch;
    std::vector<resb::Ent> e0, e1;
    std::vector<std::uint32_t> o1, o2;
    std::vector<const b3gfx::DrawItem*> tmp;
    std::uint64_t lists = 0, items_in = 0, n_st = 0, n_in = 0, n_bar = 0, draws0 = 0, draws1 = 0, sampled = 0, br_items = 0, br_idx = 0, br_gaps = 0;
    std::uint64_t mv[4] = {0, 0, 0, 0}, rf[4] = {0, 0, 0, 0};
    std::vector<const b3gfx::DrawItem*> outv;
    // the census (B3NATIVE_RESB_CENSUS / _VERIFY)
    int census_every = 0;
    std::atomic<int> verify_left{0};   // (read by the list's builder, counted down by the census on the render thread)
    bool keep = false;
    std::uint64_t parts = 0;
    bool capture_now = false;
    std::vector<const b3gfx::DrawItem*> seg0;
    std::size_t seg_s0 = 0, seg_end = 0;
    std::uint64_t seg_moved = 0;
    std::mutex mu;
    std::vector<b3gfx::DrawItem> c_ref, c_sched;
    // the census's split (B3NATIVE_RESB_SPLIT, and once on a verify difference): the part after each step, and the gids
    // of the units' part as captured (reference / sent)
    std::vector<std::vector<const b3gfx::DrawItem*>> steps;   // the units' part after pass 1..4 and the bridging
    std::vector<std::string> step_name;
    std::vector<std::vector<b3gfx::DrawItem>> c_steps;
    std::vector<std::string> c_step_name;
    std::vector<std::uint32_t> c_gref, c_gsched;
    float c_vp[16] = {};
    bool c_has_vp = false;   // the camera the part was built for (sp_V_)
    bool split_now = false;
    std::uint64_t c_moved = 0;
    bool c_ready = false;
    std::atomic<bool> c_flag{false};
    std::uint64_t c_checks = 0, c_differ = 0, c_pixels = 0, c_failed = 0;
    long long c_noise = -1;
};

#if defined(__vita__)
static void* resb_thread_main(void* p) {
    static_cast<View::Resb*>(p)->run();
    return nullptr;
}
#endif

int View::resb_mode() { static const int v = resb_env("B3NATIVE_RESB", kResbDefault); return v; }

void View::resb_hooks(std::function<void(b3view::Scene&)>& hi_hook, std::function<void(b3view::Scene&)>& lo_hook) {
    resb_join();
    resb_ = std::make_shared<Resb>();
    Resb& R = *resb_;
    R.mode = resb_mode();
    R.passes = resb_env("B3NATIVE_RESB_PASSES", 15);
    R.bridge = std::max(0, resb_env("B3NATIVE_RESB_BRIDGE", 4000));
    R.budget_ms = double(resb_env("B3NATIVE_RESB_BUDGET_MS", 15000));
    R.census_every = std::max(0, resb_env("B3NATIVE_RESB_CENSUS", 0));
    R.verify_left.store(R.mode == 1 ? std::max(0, resb_env("B3NATIVE_RESB_VERIFY", 2)) : 0);
    R.keep = resb_env("B3NATIVE_RESB_KEEP", 0) == 1;
    R.rule.store(std::clamp(resb_env("B3NATIVE_RESB_RULE", 1), 1, 3));
    R.atest_mode = std::clamp(resb_env("B3NATIVE_RESB_ATEST", 1), 0, 2);
    R.split = resb_env("B3NATIVE_RESB_SPLIT", 0) == 1;
    if (R.mode == 3) R.rule.store(1);   // the instances' passes by the per-frame rule alone
    if (R.mode <= 0) return;
    hi_hook = [this](b3view::Scene& s) { resb_layout(s, true); };
    lo_hook = [this](b3view::Scene& s) { resb_layout(s, false); };
}

// WP-W's layout (mode 2's grouping, wb_reorder), keeping each item's group; line meshes and animated items stay out
void View::resb_layout(b3view::Scene& sc, bool high) {
    const auto t0 = std::chrono::steady_clock::now();
    Resb* Rp = resb_.get();
    if (!Rp) return;
    Resb& R = *Rp;
    const int si = high ? 0 : 1;
    b3asset::Model& m = sc.model;
    const std::size_t nd = m.draws.size();
    const char* const which = high ? "high" : "LOD";
    R.grp[si].assign(sc.items.size(), -1);
    R.gsize[si].clear();
    if (sc.item_base != 0 || sc.items.size() != nd || m.indices.empty()) {
        std::printf("[b3live] RES-B layout (%s): not laid out (items %zu, draws %zu, base %zu)\n", which, sc.items.size(), nd, sc.item_base);
        return;
    }
    constexpr std::uint32_t cap = 65535;   // the list merge's run at most (hud_mergeable)
    std::vector<std::uint32_t> ord(nd);
    for (std::size_t k = 0; k < nd; ++k) ord[k] = std::uint32_t(k);
    std::sort(ord.begin(), ord.end(), [&](std::uint32_t a, std::uint32_t b) {
        return m.draws[a].first_index != m.draws[b].first_index ? m.draws[a].first_index < m.draws[b].first_index
                                                                 : m.draws[a].index_count < m.draws[b].index_count;
    });
    std::vector<char> shared(nd, 0);
    for (std::size_t i = 0; i < nd; ++i) {
        const auto& d = m.draws[ord[i]];
        if (std::uint64_t(d.first_index) + d.index_count > m.indices.size()) {
            std::printf("[b3live] RES-B layout (%s): not laid out (draw %u's range beyond the indices)\n", which, ord[i]);
            return;
        }
        if (i == 0) continue;
        const auto& e = m.draws[ord[i - 1]];
        if (d.first_index == e.first_index && d.index_count == e.index_count) { shared[ord[i]] = shared[ord[i - 1]] = 1; continue; }
        if (d.index_count > 0 && std::uint64_t(e.first_index) + e.index_count > d.first_index) {
            std::printf("[b3live] RES-B layout (%s): not laid out (draws %u and %u overlap)\n", which, ord[i - 1], ord[i]);
            return;
        }
    }
    std::map<int, std::vector<int>> by_unit;
    for (std::size_t k = 0; k < nd; ++k) {
        const std::string& p = m.draws[k].part;
        int u = 0;
        if (std::sscanf(p.c_str(), "unit %d", &u) == 1 && p.find("instance") == std::string::npos) by_unit[u].push_back(int(k));
    }
    std::vector<int> seq;
    for (const auto& [u, ks] : by_unit)
        for (const int k : ks)
            if (resb_phase1(sc.items[std::size_t(k)])) seq.push_back(k);
    struct G { std::vector<int> mem; std::uint32_t count = 0; };
    std::vector<G> gs;
    std::map<b3gfx::TextureId, std::vector<int>> by_tex;   // the groups of a texture (only those can share a state)
    std::vector<int> gof(nd, -1);
    for (const int k : seq) {
        const b3gfx::DrawItem& it = sc.items[std::size_t(k)];
        const auto& d = m.draws[std::size_t(k)];
        bool elig = d.transform < 0 && d.anim < 0 && !it.car_ && it.index_count > 0 && it.index_count % 3 == 0 && it.index_count <= cap &&
                    !shared[std::size_t(k)] && !resb_line(it) && it.first_index == d.first_index && it.index_count == d.index_count &&
                    !(R.atest_mode <= 1 && resb_atest(it));
        for (std::uint32_t i = d.first_index; elig && i < d.first_index + d.index_count; ++i) elig = m.indices[i] < m.vertices.size();
        if (!elig) continue;   // (laid out below with the other ranges, in their old order)
        int g = -1;
        std::vector<int>& cand = by_tex[it.texture];
        for (auto j = cand.rbegin(); j != cand.rend() && g < 0; ++j) {
            G& c = gs[std::size_t(*j)];
            if (std::uint64_t(c.count) + it.index_count > cap) continue;
            b3gfx::DrawItem t = it;
            const b3gfx::DrawItem& h = sc.items[std::size_t(c.mem[0])];
            t.first_index = h.first_index;
            t.index_count = h.index_count;
            if (items_same(h, t)) g = *j;
        }
        if (g < 0) {
            g = int(gs.size());
            gs.emplace_back();
            cand.push_back(g);
        }
        gof[std::size_t(k)] = g;
        gs[std::size_t(g)].mem.push_back(k);
        gs[std::size_t(g)].count += it.index_count;
    }
    std::vector<std::uint32_t> nfirst(nd, UINT32_MAX);
    std::vector<std::uint32_t> nidx;
    nidx.reserve(m.indices.size());
    for (const G& c : gs)
        for (const int k : c.mem) {
            const auto& d = m.draws[std::size_t(k)];
            if (nfirst[std::size_t(k)] != UINT32_MAX) continue;
            nfirst[std::size_t(k)] = std::uint32_t(nidx.size());
            nidx.insert(nidx.end(), m.indices.begin() + d.first_index, m.indices.begin() + d.first_index + d.index_count);
        }
    for (std::size_t i = 0; i < nd; ++i) {   // every other range in its old order (identical ranges keep one copy)
        const std::uint32_t k = ord[i];
        if (nfirst[k] != UINT32_MAX) continue;
        const auto& d = m.draws[k];
        if (i > 0 && nfirst[ord[i - 1]] != UINT32_MAX && m.draws[ord[i - 1]].first_index == d.first_index &&
            m.draws[ord[i - 1]].index_count == d.index_count) {
            nfirst[k] = nfirst[ord[i - 1]];
            continue;
        }
        nfirst[k] = std::uint32_t(nidx.size());
        nidx.insert(nidx.end(), m.indices.begin() + d.first_index, m.indices.begin() + d.first_index + d.index_count);
    }
    if (nidx.size() != m.indices.size()) {   // (not expected: every group member's range is its own; leave the buffer as it was)
        std::printf("[b3live] RES-B layout (%s): not laid out (%zu indices -> %zu)\n", which, m.indices.size(), nidx.size());
        return;
    }
    m.indices.swap(nidx);
    std::vector<std::uint32_t>().swap(nidx);
    for (std::size_t k = 0; k < nd; ++k) {
        m.draws[k].first_index = nfirst[k];
        sc.items[k].first_index = nfirst[k];
    }
    // the groups of eligible items, numbered in order
    std::vector<int> num(gs.size(), -1);
    for (std::size_t k = 0; k < nd; ++k) {
        const int g = gof[k];
        if (g < 0) continue;
        if (num[std::size_t(g)] < 0) {
            num[std::size_t(g)] = int(R.gsize[si].size());
            R.gsize[si].push_back(0);
        }
        R.grp[si][k] = num[std::size_t(g)];
        ++R.gsize[si][std::size_t(num[std::size_t(g)])];
    }
    R.gmem[si].assign(R.gsize[si].size(), {});
    R.gidx[si].assign(sc.items.size(), -1);
    {
        std::vector<std::pair<std::uint32_t, int>> lay;   // (new first index, item) of the groups' members
        for (std::size_t k = 0; k < nd; ++k) if (R.grp[si][k] >= 0) lay.emplace_back(nfirst[k], int(k));
        std::sort(lay.begin(), lay.end());
        for (const auto& [f, k] : lay) {
            auto& v = R.gmem[si][std::size_t(R.grp[si][std::size_t(k)])];
            R.gidx[si][std::size_t(k)] = std::int32_t(v.size());
            v.push_back(k);
        }
    }
    R.lay_items[si] = seq.size();
    R.lay_groups[si] = R.gsize[si].size();
    for (const std::int32_t n : R.gsize[si]) R.lay_multi[si] += n >= 2;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[b3live] RES-B layout (%s): %zu units, %zu opaque-phase static items, %zu state groups (%zu of 2+ items); %.1f ms\n", which,
                by_unit.size(), seq.size(), R.lay_groups[si], R.lay_multi[si], ms);
    std::fflush(stdout);
}

// after the units are indexed (load_prepared): kinds, keys and classes per item; the conflict analysis started
void View::resb_start() {
    Resb* Rp = resb_.get();
    if (!Rp || Rp->mode <= 0) return;
    Resb& R = *Rp;
    R.nh = hi.items.size();
    R.nl = lo.items.size();
    const std::size_t n = R.nh + R.nl;
    R.kind.assign(n, resb::kOther);
    R.key.assign(n, -1);
    R.fi.assign(n, 0);
    R.unit.assign(n, -1);
    R.inst.assign(n, 0);
    std::vector<std::int32_t>& unit = R.unit;
    std::vector<char>& inst = R.inst;
    const std::int32_t hi_groups = std::int32_t(R.gsize[0].size());
    const std::int32_t st_keys = hi_groups + std::int32_t(R.gsize[1].size());
    auto statics = [&](const b3view::Scene& sc, const std::map<int, std::vector<int>>& units, int si, std::size_t base, std::int32_t kbase) {
        for (const auto& [u, ks] : units)
            for (const int k : ks) {
                if (k < 0 || std::size_t(k) >= sc.items.size()) continue;
                const b3gfx::DrawItem& it = sc.items[std::size_t(k)];
                const std::size_t g = base + std::size_t(k);
                unit[g] = u;
                R.fi[g] = it.first_index;
                if (!resb_phase1(it)) continue;
                if (resb_line(it) || (R.atest_mode == 0 && resb_atest(it))) { R.kind[g] = resb::kBarrier; continue; }
                const std::int32_t gr = std::size_t(k) < R.grp[si].size() ? R.grp[si][std::size_t(k)] : -1;
                if (gr >= 0 && R.gsize[si][std::size_t(gr)] >= 2) {
                    R.kind[g] = resb::kStatic;
                    R.key[g] = kbase + gr;
                } else {
                    R.kind[g] = resb::kFixed;
                }
            }
    };
    statics(hi, hi_unit, 0, 0, 0);
    statics(lo, lo_unit, 1, R.nh, hi_groups);
    // the instances' classes: instance_mergeable to a class's first member (by mesh range and texture first)
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, std::vector<std::int32_t>> buckets;
    std::vector<int> reps;
    std::vector<std::int32_t> csize;
    for (const auto& [u, ks] : hi_inst)
        for (const int k : ks) {
            if (k < 0 || std::size_t(k) >= hi.items.size()) continue;
            const b3gfx::DrawItem& it = hi.items[std::size_t(k)];
            const std::size_t g = std::size_t(k);
            unit[g] = u;
            inst[g] = 1;
            if (!resb_phase1(it)) continue;
            if (resb_line(it) || (R.atest_mode == 0 && resb_atest(it))) { R.kind[g] = resb::kBarrier; continue; }
            R.kind[g] = resb::kFixed;
            const bool anim = std::size_t(k) < hi.model.draws.size() && hi.model.draws[std::size_t(k)].anim >= 0;
            if (anim || !b3gfx::batch::instance_candidate(it)) continue;
            auto& b = buckets[{std::uint32_t(it.vertices), it.first_index, it.index_count, std::uint32_t(it.texture)}];
            std::int32_t c = -1;
            for (const std::int32_t r : b)
                if (b3gfx::batch::instance_mergeable(hi.items[std::size_t(reps[std::size_t(r)])], it)) { c = r; break; }
            if (c < 0) {
                c = std::int32_t(reps.size());
                reps.push_back(k);
                csize.push_back(0);
                b.push_back(c);
            }
            ++csize[std::size_t(c)];
            R.key[g] = st_keys + c;
        }
    R.n_classes = reps.size();
    for (std::size_t g = 0; g < R.nh; ++g)
        if (inst[g] && R.key[g] >= 0) {
            if (csize[std::size_t(R.key[g] - st_keys)] >= 2) R.kind[g] = resb::kInstance;
            else R.key[g] = -1;
        }
    for (const std::int32_t s : csize) R.n_class_multi += s >= 2;
    R.n_keys = st_keys + std::int32_t(reps.size());
    for (std::size_t g = 0; g < n; ++g) ++R.n_kind[R.kind[g]];
    R.sch.size(n, std::size_t(std::max(1, R.n_keys)));
    int umax = 0;
    for (const std::int32_t u : unit) umax = std::max(umax, int(u));
    R.hi_uf.assign(std::size_t(umax) + 1, 0);
    R.lo_uf.assign(std::size_t(umax) + 1, 0);
    R.inl.assign(n, 0);
    R.uframe = 0;
    std::printf("[b3live] RES-B items (B3NATIVE_RESB %d, passes %d): %llu statics that may move, %llu instances that may move (%llu classes, "
                "%llu of 2+), %llu opaque-phase items that stay, %llu barriers (line meshes), %llu other\n",
                R.mode, R.passes, (unsigned long long)R.n_kind[resb::kStatic], (unsigned long long)R.n_kind[resb::kInstance],
                (unsigned long long)R.n_classes, (unsigned long long)R.n_class_multi, (unsigned long long)R.n_kind[resb::kFixed],
                (unsigned long long)R.n_kind[resb::kBarrier], (unsigned long long)R.n_kind[resb::kOther]);
    std::fflush(stdout);
    {
        R.box.assign(n * 6, 0.0f);
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::array<float, 6>> mesh_box;
        std::uint64_t boxed = 0;
        for (std::size_t g = 0; g < n; ++g) {
            float* b = &R.box[g * 6];
            b[0] = 1.0f; b[3] = -1.0f;
            if (R.kind[g] == resb::kOther) continue;
            const bool lod = g >= R.nh;
            const b3view::Scene& sc = lod ? lo : hi;
            const std::size_t k = lod ? g - R.nh : g;
            if (k >= sc.items.size()) continue;
            const b3gfx::DrawItem& it = sc.items[k];
            const b3asset::Model& m = sc.model;
            const auto key = std::make_pair(it.first_index | (lod ? 0x80000000u : 0u), it.index_count);   // (per scene: two index buffers)
            auto mb = mesh_box.find(key);
            if (mb == mesh_box.end()) {
                std::array<float, 6> l = {1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f};
                for (std::uint32_t i = it.first_index; i < it.first_index + it.index_count && i < m.indices.size(); ++i) {
                    const std::uint32_t vi = m.indices[i];
                    if (vi >= m.vertices.size()) continue;
                    const float* q = m.vertices[vi].pos;
                    for (int a = 0; a < 3; ++a) { l[std::size_t(a)] = std::min(l[std::size_t(a)], q[a]); l[std::size_t(a) + 3] = std::max(l[std::size_t(a) + 3], q[a]); }
                }
                mb = mesh_box.emplace(key, l).first;
            }
            const std::array<float, 6>& l = mb->second;
            if (l[0] > l[3]) continue;
            const float* M = it.model;
            for (int a = 0; a < 3; ++a) { b[a] = 1e30f; b[a + 3] = -1e30f; }
            for (int c = 0; c < 8; ++c) {
                const float x = (c & 1) ? l[3] : l[0], y = (c & 2) ? l[4] : l[1], z = (c & 4) ? l[5] : l[2];
                for (int a = 0; a < 3; ++a) {
                    const float w = M[a] * x + M[4 + a] * y + M[8 + a] * z + M[12 + a];
                    b[a] = std::min(b[a], w);
                    b[a + 3] = std::max(b[a + 3], w);
                }
            }
            ++boxed;
        }
        (void)boxed;
    }
    if (R.mode >= 2 || !(R.rule.load() & 2)) {   // the free order (2 / 3), or the per-frame rule alone
        R.ready = true;
        return;
    }
    R.analysed = true;
    // mode 1: every opaque-phase unit item with geometry into the analysis
    R.items.clear();
    R.src.clear();
    for (std::size_t g = 0; g < n; ++g) {
        const std::uint8_t kd = R.kind[g];
        if (kd != resb::kStatic && kd != resb::kInstance && kd != resb::kFixed) continue;
        const bool lod = g >= R.nh;
        const b3view::Scene& sc = lod ? lo : hi;
        const std::size_t k = lod ? g - R.nh : g;
        if (k >= sc.model.draws.size()) continue;
        const b3gfx::DrawItem& it = sc.items[k];
        resb::Item ri;
        ri.gid = std::uint32_t(g);
        ri.kind = kd;
        ri.lod = lod;
        ri.inst = inst[g] != 0;
        ri.unit = unit[g];
        Resb::Src s;
        s.m = &sc.model;
        s.first = it.first_index;
        s.count = it.index_count;
        std::memcpy(s.M, it.model, sizeof s.M);
        static const float I[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        s.ident = std::memcmp(s.M, I, sizeof I) == 0;
        ri.ident = s.ident;
        R.items.push_back(ri);
        R.src.push_back(s);
    }
    R.an = resb::Analysis{};
    R.cache_dir = resb_env("B3NATIVE_RESB_CACHE", 1) ? routecache::dir() : std::string();
#if defined(__vita__)
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, std::size_t{256} << 10);
    R.running = pthread_create(&R.th, &a, resb_thread_main, &R) == 0;
    pthread_attr_destroy(&a);
    if (!R.running) R.run();   // (no thread: here)
#else
    R.th = std::thread([&R] { R.run(); });
    R.running = true;
#endif
}

// before the model's CPU copy goes (load_prepared) or the scene is cleared: the analysis joined, the conflicts kept
void View::resb_join() {
    Resb* Rp = resb_.get();
    if (!Rp) return;
    Resb& R = *Rp;
    if (R.running) {
#if defined(__vita__)
        pthread_join(R.th, nullptr);
#else
        R.th.join();
#endif
        R.running = false;
    }
    if (R.mode != 1 || R.reported || R.kind.empty() || !R.analysed) return;
    R.reported = true;
    if (R.an.done) {
        resb::csr(R.kind.size(), R.an.edges, R.off, R.part);
        R.sch.off = R.off.data();
        R.sch.part = R.part.data();
        R.sch.check = true;
        R.ready = true;
    } else if (R.rule.load() & 1) {   // (over the budget: the per-frame rule alone)
        R.rule.store(1);
        R.ready = true;
    }
    std::printf("[b3live] RES-B conflicts (B3NATIVE_RESB 1, rule %u): %zu opaque-phase unit items, %llu item pairs whose boxes touch, %llu "
                "triangle pairs (%llu tested exactly): %zu conflicting item pairs (one plane: overlap %llu, seam %llu; crossing %llu; an "
                "instance's contact %llu); %.1f ms on a thread%s%s\n",
                unsigned(resb::kRuleVersion), R.items.size(), (unsigned long long)R.an.item_pairs, (unsigned long long)R.an.tri_tests,
                (unsigned long long)R.an.exact_tests, R.an.edges.size(), (unsigned long long)R.an.by_code[1], (unsigned long long)R.an.by_code[3],
                (unsigned long long)R.an.by_code[2], (unsigned long long)R.an.by_code[4], R.an.ms, R.an.cached ? " (from the cache)" : "",
                R.an.done ? "" : ": OVER THE BUDGET, the scheduler stays off");
    std::fflush(stdout);
    std::vector<resb::Item>().swap(R.items);
    std::vector<Resb::Src>().swap(R.src);
    std::vector<std::pair<std::uint32_t, std::uint32_t>>().swap(R.an.edges);
}

// static_part's units' part list_src_[s0, end): the passes (in place of WP-W's sort, which runs when RES-B is off).
void View::resb_sort(std::size_t s0, bool whole) {
    Resb* Rp = resb_.get();
    const bool census_on = Rp && (Rp->census_every > 0 || Rp->verify_left > 0);
    if (census_on) {
        Rp->seg0.assign(list_src_.begin() + std::ptrdiff_t(s0), list_src_.end());
        Rp->seg_s0 = s0;
        Rp->seg_end = list_src_.size();
        Rp->capture_now = false;
    }
    const bool on = Rp && Rp->mode > 0 && Rp->ready && !Rp->dead.load(std::memory_order_relaxed);
    if (!on) {
        if (wb_.ready) wb_sort(s0);
        if (census_on && Rp->census_every > 0 && wb_.ready) {   // WP-W's own order: its depth-tie census
            std::uint64_t mv = 0;
            for (std::size_t i = 0; i < Rp->seg0.size(); ++i) mv += Rp->seg0[i] != list_src_[s0 + i];
            Rp->seg_moved = mv;
            Rp->capture_now = mv > 0 && ++Rp->parts % std::uint64_t(Rp->census_every) == 0;
        }
        return;
    }
    Resb& R = *Rp;
    const std::size_t n = list_src_.size() - s0;
    const b3gfx::DrawItem* const hb = hi.items.data();
    const b3gfx::DrawItem* const lb = lo.items.data();
    auto gid_of = [&](const b3gfx::DrawItem* p) -> std::uint32_t {
        if (p >= hb && p < hb + R.nh) return std::uint32_t(p - hb);
        if (p >= lb && p < lb + R.nl) return std::uint32_t(R.nh + std::size_t(p - lb));
        return ~0u;
    };
    R.e0.resize(n);
    std::uint64_t st = 0, in = 0, bar = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const b3gfx::DrawItem* p = list_src_[s0 + i];
        const std::uint32_t g = gid_of(p);
        resb::Ent& e = R.e0[i];
        if (g < R.kind.size()) {
            e.gid = g;
            e.kind = R.kind[g];
            e.key = R.key[g];
            e.fi = p->first_index;
        } else {
            e = resb::Ent{};
        }
        st += e.kind == resb::kStatic;
        in += e.kind == resb::kInstance;
        bar += e.kind == resb::kBarrier;
    }
    auto draws = [](const std::vector<const b3gfx::DrawItem*>& v, std::size_t a, std::size_t b) {
        std::uint64_t d = 0;
        for (std::size_t i = a; i < b; ++i)
            d += i == a || !(hud_mergeable(*v[i - 1], *v[i]) || b3gfx::batch::instance_mergeable(*v[i - 1], *v[i]));
        return d;
    };
    const bool sample = R.lists % 16 == 0;   // the draw counts on 1 list in 16 (hud_mergeable twice an item)
    const std::uint64_t d0 = sample ? draws(list_src_, s0, s0 + n) : 0;
    // the passes, each on the last one's order: 1 statics earlier, 2 instances later, 3 statics later (joins the slots
    // pass 1 had to open again behind a conflict), 4 instances earlier
    static const struct { std::uint8_t mover; bool earlier; } kPass[4] = {
        {resb::kStatic, true}, {resb::kInstance, false}, {resb::kStatic, false}, {resb::kInstance, true}};
    std::uint64_t mvp = 0;
    const int rule = R.mode == 3 ? 1 : R.rule.load(std::memory_order_relaxed);
    R.geo1.assign(n, resb::Geo{});
    if ((R.mode == 1 && (rule & 1)) || R.mode == 3) {
        const float* V = sp_V_;
        const float* V2 = sp_V2_;
        const bool widen = sp_reuse_ && V2 == nullptr;
        const float rm = 0.012f + (widen ? std::max(0.0f, sp_guard_ - 1.0f) : 0.0f);
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint32_t g = R.e0[i].gid;   // (this list's entries: R.e1 is the last list's until the passes; the cause of a device hang)
            if (g >= R.kind.size() || std::size_t(g) * 6 + 5 >= R.box.size()) continue;
            resb::Geo& q = R.geo1[i];
            const float* b = &R.box[std::size_t(g) * 6];
            if (b[0] > b[3]) continue;
            std::memcpy(q.box, b, sizeof q.box);
            q.has_box = true;
            if (!V) continue;
            bool okp = true;
            float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, w0 = 1e30f, w1 = -1e30f;
            for (const float* M : {V, V2}) {
                if (!M) continue;
                for (int c = 0; c < 8 && okp; ++c) {
                    const float x = (c & 1) ? b[3] : b[0], y = (c & 2) ? b[4] : b[1], z = (c & 4) ? b[5] : b[2];
                    const float cx = M[0] * x + M[4] * y + M[8] * z + M[12], cy = M[1] * x + M[5] * y + M[9] * z + M[13];
                    const float cw = M[3] * x + M[7] * y + M[11] * z + M[15];
                    if (!(cw > 0.05f)) { okp = false; break; }   // at or behind the eye: no rect
                    x0 = std::min(x0, cx / cw); x1 = std::max(x1, cx / cw);
                    y0 = std::min(y0, cy / cw); y1 = std::max(y1, cy / cw);
                    w0 = std::min(w0, cw); w1 = std::max(w1, cw);
                }
            }
            if (!okp) continue;
            const float wm = widen ? 0.06f * w1 + 3.0f : 1e-4f * w1 + 0.02f;
            q.x0 = x0 - rm; q.x1 = x1 + rm; q.y0 = y0 - rm; q.y1 = y1 + rm;
            q.w0 = w0 - wm; q.w1 = w1 + wm;
            q.proj = true;
        }
    }
    R.sch.rule = rule;
    R.sch.gap = R.gap;
    R.sch.check = R.mode == 1;   // (mode 3: per pass below)
    const bool snap = census_on;   // the census's split: the part after each step
    if (snap) {
        R.steps.clear();
        R.step_name.clear();
    }
    R.e1 = R.e0;
    R.tmp.assign(list_src_.begin() + std::ptrdiff_t(s0), list_src_.end());
    const std::uint64_t t0 = R.sch.tests;
    for (int k = 0; k < 4; ++k) {
        if (!(R.passes >> k & 1)) continue;
        const std::uint64_t m = R.sch.moved, r = R.sch.refused;
        if (R.mode == 3) R.sch.check = kPass[k].mover == resb::kInstance;   // statics free, instances by rule 1
        R.sch.pass(R.e1, kPass[k].mover, kPass[k].earlier, R.o1, R.geo1.data());
        R.mv[k] += R.sch.moved - m;
        R.rf[k] += R.sch.refused - r;
        mvp += R.sch.moved - m;
        R.e0.resize(n);
        R.geo0.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            R.e0[i] = R.e1[R.o1[i]];
            R.geo0[i] = R.geo1[R.o1[i]];
            list_src_[s0 + i] = R.tmp[R.o1[i]];
        }
        R.e1.swap(R.e0);
        R.geo1.swap(R.geo0);
        R.tmp.assign(list_src_.begin() + std::ptrdiff_t(s0), list_src_.end());
        if (snap) {
            static const char* const kName[4] = {"pass 1 (statics earlier)", "pass 2 (instances later)", "pass 3 (statics later)",
                                                 "pass 4 (instances earlier)"};
            R.steps.push_back(R.tmp);
            R.step_name.push_back(kName[k]);
        }
    }
    R.tests += R.sch.tests - t0;
    // the gap bridging (B3NATIVE_RESB_BRIDGE): two neighbours of one state group whose layout ranges have a gap between
    // them are joined into one draw by drawing the group members in the gap too
    std::uint64_t bgaps = 0, bitems = 0, bidx = 0;
    if (whole && R.bridge > 0 && (R.passes & 5) && !free_view) {
        if (++R.uframe == 0) {
            std::fill(R.hi_uf.begin(), R.hi_uf.end(), 0u);
            std::fill(R.lo_uf.begin(), R.lo_uf.end(), 0u);
            std::fill(R.inl.begin(), R.inl.end(), 0u);
            R.uframe = 1;
        }
        const std::uint32_t uf = R.uframe;
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint32_t g = R.e1[i].gid;
            if (g >= R.kind.size()) continue;
            R.inl[g] = uf;
            const std::int32_t u = R.unit[g];
            if (u < 0 || R.inst[g]) continue;
            (g < R.nh ? R.hi_uf : R.lo_uf)[std::size_t(u)] = uf;
        }
        R.outv.clear();
        std::uint32_t run = 0;   // the merged run's indices so far (ending at outv.back())
        auto push = [&](const b3gfx::DrawItem* p) {
            if (!R.outv.empty() && R.outv.back()->first_index + R.outv.back()->index_count == p->first_index &&
                hud_mergeable(*R.outv.back(), *p))
                run += p->index_count;
            else
                run = p->index_count;
            R.outv.push_back(p);
        };
        for (std::size_t i = 0; i < n; ++i) {
            const b3gfx::DrawItem* p = list_src_[s0 + i];
            push(p);
            if (i + 1 >= n) break;
            const resb::Ent& a = R.e1[i];
            const resb::Ent& b = R.e1[i + 1];
            if (a.kind != resb::kStatic || b.kind != resb::kStatic || a.key != b.key) continue;
            const b3gfx::DrawItem* q = list_src_[s0 + i + 1];
            if (p->first_index + p->index_count >= q->first_index) continue;   // no gap (or not in layout order)
            const int si = a.gid < R.nh ? 0 : 1;
            const std::size_t ka = si ? a.gid - R.nh : a.gid, kb = si ? b.gid - R.nh : b.gid;
            const std::int32_t gr = R.grp[si][ka];
            const std::int32_t ia = R.gidx[si][ka], ib = R.gidx[si][kb];
            if (gr < 0 || ia < 0 || ib <= ia + 1) continue;
            const std::vector<std::int32_t>& mem = R.gmem[si][std::size_t(gr)];
            const b3view::Scene& sc = si ? lo : hi;
            std::uint32_t gap = 0;
            bool ok = true;
            for (std::int32_t j = ia + 1; j < ib && ok; ++j) {
                const std::size_t k = std::size_t(mem[std::size_t(j)]);
                const std::uint32_t g = std::uint32_t(si ? R.nh + k : k);
                const std::int32_t u = R.unit[g];
                ok = R.inl[g] != uf && u >= 0 && !skip_units.count(u) && (si ? R.hi_uf : R.lo_uf)[std::size_t(u)] != uf;
                gap += sc.items[k].index_count;
            }
            if (!ok || gap > std::uint32_t(R.bridge) || std::uint64_t(run) + gap + q->index_count > 0xFFFFu) continue;
            for (std::int32_t j = ia + 1; j < ib; ++j) push(&sc.items[std::size_t(mem[std::size_t(j)])]);
            ++bgaps;
            bitems += std::uint64_t(ib - ia - 1);
            bidx += gap;
        }
        if (bitems) {
            list_src_.resize(s0);
            list_src_.insert(list_src_.end(), R.outv.begin(), R.outv.end());
            if (snap) {
                R.steps.emplace_back(R.outv.begin(), R.outv.end());
                R.step_name.push_back("the bridging");
            }
        }
    }
    const std::size_t n1 = list_src_.size() - s0;
    const std::uint64_t d1 = sample ? draws(list_src_, s0, s0 + n1) : 0;
    R.sampled += sample;
    ++R.lists;
    R.items_in += n;
    R.n_st += st;
    R.n_in += in;
    R.n_bar += bar;
    R.draws0 += d0;
    R.draws1 += d1;
    R.br_gaps += bgaps;
    R.br_items += bitems;
    R.br_idx += bidx;
    if (census_on) {
        R.seg_end = list_src_.size();   // (the bridged items lengthen the part)
        R.seg_moved = mvp + bitems;
        const bool due = R.census_every > 0 && R.seg_moved > 0 && ++R.parts % std::uint64_t(R.census_every) == 0;
        const bool verify = R.verify_left > 0 && R.seg_moved >= 16;
        R.capture_now = due || verify;
    }
    if (R.lists <= 3 || R.lists % 600 == 0) {
        const double L = double(R.lists);
        const double S = double(std::max<std::uint64_t>(1, R.sampled));
        std::printf("[b3live] RES-B lists (B3NATIVE_RESB %d, passes %d, bridge %d): %llu static parts; the units' part a list: %.1f items (%.1f "
                    "statics that may move, %.1f instances that may move, %.1f barriers) -> %.1f draws in list order, %.1f after the passes "
                    "(1 list in 16); moved by pass %.1f / %.1f / %.1f / %.1f, refused (a conflict) %.1f / %.1f / %.1f / %.1f; bridged %.1f gaps "
                    "(%.1f culled items, %.0f indices); rule %d, %.0f pair tests a list%s\n",
                    R.mode, R.passes, R.bridge, (unsigned long long)R.lists, double(R.items_in) / L, double(R.n_st) / L, double(R.n_in) / L,
                    double(R.n_bar) / L, double(R.draws0) / S, double(R.draws1) / S, double(R.mv[0]) / L, double(R.mv[1]) / L,
                    double(R.mv[2]) / L, double(R.mv[3]) / L, double(R.rf[0]) / L, double(R.rf[1]) / L, double(R.rf[2]) / L,
                    double(R.rf[3]) / L, double(R.br_gaps) / L, double(R.br_items) / L, double(R.br_idx) / L,
                    R.rule.load(), double(R.tests) / L, R.dead.load() ? " (OFF: a census differed)" : "");
        std::fflush(stdout);
    }
}

// static_part, just before its emit: the census pair (the part in the reference order, unmerged; the part as it goes
// out, merged as static_emit merges it)
void View::resb_capture() {
    Resb* Rp = resb_.get();
    if (!Rp || !Rp->capture_now) return;
    Resb& R = *Rp;
    R.capture_now = false;
    std::lock_guard<std::mutex> l(R.mu);
    if (R.c_ready) return;
    const std::size_t s0 = R.seg_s0;
    if (s0 + R.seg0.size() > list_src_.size() || R.seg_end > list_src_.size() || R.seg_end < s0) return;
    std::uint64_t unused = 0;
    auto build = [&](const std::vector<const b3gfx::DrawItem*>& seg, bool merge, std::vector<b3gfx::DrawItem>& out) {
        out.clear();
        out.reserve(list_src_.size() + 8);
        for (std::size_t i = 0; i < s0; ++i) out.push_back(*list_src_[i]);
        for (const b3gfx::DrawItem* p : seg) out.push_back(*p);
        for (std::size_t i = R.seg_end; i < list_src_.size(); ++i) out.push_back(*list_src_[i]);
        if (merge && world_merge) merge_items(out, 0, unused);
    };
    const std::vector<const b3gfx::DrawItem*> fin(list_src_.begin() + std::ptrdiff_t(s0), list_src_.begin() + std::ptrdiff_t(R.seg_end));
    build(fin, true, R.c_sched);
    build(R.seg0, false, R.c_ref);
    // the split: the reference merged (the merge alone), then the part after each step, merged as it would go out
    R.c_steps.clear();
    R.c_step_name.clear();
    R.c_steps.emplace_back();
    build(R.seg0, true, R.c_steps.back());
    R.c_step_name.push_back("the reference merged");
    for (std::size_t k = 0; k < R.steps.size(); ++k) {
        R.c_steps.emplace_back();
        build(R.steps[k], true, R.c_steps.back());
        R.c_step_name.push_back(R.step_name[k]);
        R.c_steps.emplace_back();
        build(R.steps[k], false, R.c_steps.back());
        R.c_step_name.push_back(R.step_name[k] + " unmerged");
    }
    const b3gfx::DrawItem* const hb = hi.items.data();
    const b3gfx::DrawItem* const lb = lo.items.data();
    auto gid_of = [&](const b3gfx::DrawItem* p) -> std::uint32_t {
        if (p >= hb && p < hb + R.nh) return std::uint32_t(p - hb);
        if (p >= lb && p < lb + R.nl) return std::uint32_t(R.nh + std::size_t(p - lb));
        return ~0u;
    };
    R.c_gref.clear();
    R.c_gsched.clear();
    for (const b3gfx::DrawItem* p : R.seg0) R.c_gref.push_back(gid_of(p));
    for (const b3gfx::DrawItem* p : fin) R.c_gsched.push_back(gid_of(p));
    R.c_has_vp = sp_V_ != nullptr;
    if (sp_V_) std::memcpy(R.c_vp, sp_V_, sizeof R.c_vp);
    R.c_moved = R.seg_moved;
    R.c_ready = true;
    R.c_flag.store(true, std::memory_order_release);
}

// the render thread, before the frame's draw: a captured pair drawn offscreen (960 x 544, the frame's parameters),
// compared.
void View::resb_census(b3gfx::Device& dev, const b3gfx::FrameParams& fp) {
    Resb* Rp = resb_.get();
    if (!Rp || !Rp->c_flag.load(std::memory_order_acquire)) return;
    Resb& R = *Rp;
    std::vector<b3gfx::DrawItem> ref, sched;
    std::vector<std::vector<b3gfx::DrawItem>> steps;
    std::vector<std::string> names;
    std::vector<std::uint32_t> gref, gsched;
    std::uint64_t moved = 0;
    b3gfx::FrameParams fq = fp;   // the frame's parameters with the camera the part was built for
    {
        std::lock_guard<std::mutex> l(R.mu);
        ref.swap(R.c_ref);
        sched.swap(R.c_sched);
        steps.swap(R.c_steps);
        names.swap(R.c_step_name);
        gref.swap(R.c_gref);
        gsched.swap(R.c_gsched);
        moved = R.c_moved;
        if (R.c_has_vp) std::memcpy(fq.view_proj, R.c_vp, sizeof fq.view_proj);
        R.c_ready = false;
        R.c_flag.store(false, std::memory_order_relaxed);
    }
    const b3gfx::FrameParams& fpc = fq;
    constexpr int W = 960, H = 544;
    std::vector<std::uint8_t> a, b;
    const bool ok = dev.draw_offscreen(W, H, fpc, sched, a) && dev.draw_offscreen(W, H, fpc, ref, b) && a.size() == b.size() &&
                    a.size() >= std::size_t(W) * H * 4;
    const bool verify = R.mode == 1 && R.verify_left.load() > 0;
    if (verify) R.verify_left.fetch_sub(1);
    if (!ok) {
        ++R.c_failed;
        std::printf("[b3live] RES-B census: not drawn (offscreen refused; %llu so far)\n", (unsigned long long)R.c_failed);
        std::fflush(stdout);
        return;
    }
    if (R.c_noise < 0) {   // once: the reference drawn twice (0: the census compares only the order)
        std::vector<std::uint8_t> c;
        if (dev.draw_offscreen(W, H, fpc, ref, c) && c.size() == b.size()) {
            long long d = 0;
            for (std::size_t i = 0; i < b.size(); i += 4) d += std::memcmp(&b[i], &c[i], 4) != 0;
            R.c_noise = d;
        }
    }
    struct Diff { std::uint64_t px = 0; int maxc = 0, x0 = W, y0 = H, x1 = -1, y1 = -1; };
    auto diff = [&](const std::vector<std::uint8_t>& p, const std::vector<std::uint8_t>& q) {
        Diff d;
        if (p.size() != q.size()) { d.px = ~0ull; return d; }
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const std::size_t i = (std::size_t(y) * W + std::size_t(x)) * 4;
                if (std::memcmp(&p[i], &q[i], 4) == 0) continue;
                ++d.px;
                for (int c = 0; c < 4; ++c) d.maxc = std::max(d.maxc, std::abs(int(p[i + std::size_t(c)]) - int(q[i + std::size_t(c)])));
                d.x0 = std::min(d.x0, x); d.y0 = std::min(d.y0, y); d.x1 = std::max(d.x1, x); d.y1 = std::max(d.y1, y);
            }
        return d;
    };
    const Diff d = diff(a, b);
    ++R.c_checks;
    R.c_differ += d.px > 0;
    R.c_pixels += d.px;
    const int rule = R.rule.load();
    std::printf("[b3live] RES-B census %llu (B3NATIVE_RESB %d rule %d, WB %d%s): %llu items moved, %zu -> %zu draws: %llu of %d pixels differ "
                "(max channel %d, box %d,%d-%d,%d); totals %llu checks, %llu with a difference, %llu pixels; noise %lld\n",
                (unsigned long long)R.c_checks, R.mode, rule, wb_.ready ? 1 : 0, verify ? ", verify" : "", (unsigned long long)moved, ref.size(),
                sched.size(), (unsigned long long)d.px, W * H, d.maxc, d.x0, d.y0, d.x1, d.y1, (unsigned long long)R.c_checks,
                (unsigned long long)R.c_differ, (unsigned long long)R.c_pixels, R.c_noise);
    if ((d.px > 0 || R.split) && !steps.empty()) {   // the split: each step against the reference and against the step before
        std::string line;
        // (a merged step against the merged step before; its unmerged twin against it: the merge's own pixels)
        std::vector<std::uint8_t> prev = b, cur;
        for (std::size_t k = 0; k < steps.size(); ++k) {
            if (!dev.draw_offscreen(W, H, fpc, steps[k], cur)) { line += "; " + names[k] + ": not drawn"; continue; }
            const bool twin = names[k].size() > 9 && names[k].compare(names[k].size() - 9, 9, " unmerged") == 0;
            const Diff r = diff(cur, b), s = diff(cur, prev);
            char buf[256];
            std::snprintf(buf, sizeof buf, "; %s: %llu px against the reference, %llu against %s (box %d,%d-%d,%d)", names[k].c_str(),
                          (unsigned long long)r.px, (unsigned long long)s.px, twin ? "its merged twin" : "the step before", s.x0, s.y0, s.x1, s.y1);
            line += buf;
            if (!twin) prev.swap(cur);
        }
        std::printf("[b3live] RES-B census %llu split%s\n", (unsigned long long)R.c_checks, line.c_str());
    }
    if (d.px > 0) {   // the suspects: units' items whose box covers the differing box
        std::map<std::uint32_t, int> pr, ps;
        for (std::size_t i = 0; i < gref.size(); ++i) pr[gref[i]] = int(i);
        for (std::size_t i = 0; i < gsched.size(); ++i) ps[gsched[i]] = int(i);
        const float* V = fpc.view_proj;
        int shown = 0, cover = 0;
        std::string line;
        for (int pass = 0; pass < 2; ++pass)   // the moved ones first
            for (std::size_t i = 0; i < gsched.size(); ++i) {
                const std::uint32_t g = gsched[i];
                if (g >= R.kind.size() || g * 6 + 5 >= R.box.size()) continue;
                const int p0 = pr.count(g) ? pr[g] : -1;
                const bool mv = p0 != int(i);
                if ((pass == 0) != mv) continue;
                const float* bx = &R.box[std::size_t(g) * 6];
                if (bx[0] > bx[3]) continue;
                float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
                bool front = true;
                for (int c = 0; c < 8; ++c) {
                    const float x = (c & 1) ? bx[3] : bx[0], y = (c & 2) ? bx[4] : bx[1], z = (c & 4) ? bx[5] : bx[2];
                    const float cx = V[0] * x + V[4] * y + V[8] * z + V[12], cy = V[1] * x + V[5] * y + V[9] * z + V[13];
                    const float cw = V[3] * x + V[7] * y + V[11] * z + V[15];
                    if (!(cw > 0.05f)) { front = false; break; }
                    x0 = std::min(x0, cx / cw); x1 = std::max(x1, cx / cw); y0 = std::min(y0, cy / cw); y1 = std::max(y1, cy / cw);
                }
                int px0 = 0, px1 = W - 1, py0 = 0, py1 = H - 1;   // (behind the eye: the whole screen)
                if (front) {
                    px0 = int((x0 * 0.5f + 0.5f) * W) - 1; px1 = int((x1 * 0.5f + 0.5f) * W) + 1;
                    py0 = int((0.5f - y1 * 0.5f) * H) - 1; py1 = int((0.5f - y0 * 0.5f) * H) + 1;
                }
                const bool hit = px0 <= d.x1 && px1 >= d.x0 && ((py0 <= d.y1 && py1 >= d.y0) || (H - 1 - py1 <= d.y1 && H - 1 - py0 >= d.y0));
                if (!hit) continue;
                ++cover;
                if (shown >= 24) continue;
                ++shown;
                const bool lod = g >= R.nh;
                const b3gfx::DrawItem& it = lod ? lo.items[g - R.nh] : hi.items[g];
                char buf[320];
                std::snprintf(buf, sizeof buf, " [%s %zu unit %d %s key %d %s%s tex %u fi %u n %u pos %d->%d rect %d,%d-%d,%d]", lod ? "lo" : "hi",
                              std::size_t(lod ? g - R.nh : g), int(R.unit[g]),
                              R.kind[g] == resb::kStatic ? "static" : R.kind[g] == resb::kInstance ? "inst" : R.kind[g] == resb::kFixed ? "fixed"
                              : R.kind[g] == resb::kBarrier ? "barrier" : "other",
                              int(R.key[g]), resb_atest(it) ? "atest" : "opaque", it.blend == b3gfx::Blend::kAlphaTest ? "/at" : "",
                              unsigned(it.texture), it.first_index, it.index_count, p0, int(i), px0, py0, px1, py1);
                line += buf;
            }
        std::printf("[b3live] RES-B census %llu suspects (box %d,%d-%d,%d): %d units' items cover it, the first %d (moved first):%s\n",
                    (unsigned long long)R.c_checks, d.x0, d.y0, d.x1, d.y1, cover, shown, line.c_str());
    }
    if (verify && d.px > 0 && R.c_noise == 0 && !R.keep) {
        if (rule == 3) {   // the load-time analysis's moves differ: the per-frame rule alone, checked again
            R.rule.store(1);
            R.verify_left.store(2);
            std::printf("[b3live] RES-B rule 3 -> 1 (B3NATIVE_RESB_VERIFY: the reordered static part differs; the per-frame rule alone from now on)\n");
        } else {
            R.dead.store(true);
            std::printf("[b3live] RES-B scheduler OFF (B3NATIVE_RESB_VERIFY: the reordered static part differs; B3NATIVE_RESB_KEEP=1 keeps it)\n");
        }
    }
    std::fflush(stdout);
}

}  // namespace b3replay
