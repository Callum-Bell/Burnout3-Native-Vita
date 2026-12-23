// view.h g17_; included at the end of view.cpp: exact culls of what the PS2 never drew.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace b3replay {

struct View::Gpu17 {
    bool car_on = false, bfc_on = false;
    float cell = 8.0f, margin = 4.0f;
    // car cull: per model its largest part-space vertex radius (keyed by the model's item array and sizes)
    struct CarR { const void* items = nullptr; std::size_t nv = 0, ni = 0; float r = -1.0f; };
    std::map<const b3view::CarModel*, CarR> car_r;
    std::uint64_t car_seen = 0, car_cut = 0, car_draws_cut = 0, car_tris_cut = 0, car_calls = 0;
    // BFC: 3 slots; each an index buffer and the copies of the held units' items
    struct Slot {
        b3gfx::BufferId ib = b3gfx::kNone;
        std::size_t cap = 0;
        std::vector<std::uint32_t> idx;
        std::vector<b3gfx::DrawItem> items;
        std::map<const b3gfx::DrawItem*, std::size_t> of;   // original -> its copy
        int cell[3] = {0, 0, 0};
        float s = 0.0f;
        std::uint64_t units_key = 0;
        std::uint64_t last_use = 0;   // prepare's frame count when g17_apply last took it (atomic below)
        bool valid = false;
    };
    Slot slots[3];
    std::atomic<int> cur{-1};
    std::atomic<std::uint64_t> use_frame[3] = {0, 0, 0};
    std::uint64_t frames = 0;
    std::uint64_t builds = 0, build_ns = 0, build_tris_in = 0, build_tris_out = 0, build_refused = 0;
    std::atomic<std::uint64_t> applies{0}, apply_hits{0}, apply_items{0}, apply_tris_in{0}, apply_tris_out{0};
    // per original item: its triangles' planes are recomputed per build (positions only; no cache: the held set is
    // small)
};

View::Gpu17& View::g17() {
    if (!g17_) {
        auto g = std::make_shared<Gpu17>();
        auto on = [](const char* n) { const char* e = std::getenv(n); return e && *e && std::atoi(e) != 0; };
        {   // default 1; =0 off
            const char* e = std::getenv("B3_CAR_FRUSTUM");
            g->car_on = !(e && *e && std::atoi(e) == 0);
        }
        g->bfc_on = on("B3_TRACK_BFC");
        if (const char* e = std::getenv("B3_TRACK_BFC_CELL"); e && *e && std::atof(e) > 0.5) g->cell = float(std::atof(e));
        if (const char* e = std::getenv("B3_TRACK_BFC_MARGIN"); e && *e && std::atof(e) >= 0.0) g->margin = float(std::atof(e));
        std::printf("[b3live] GPU-17: B3_CAR_FRUSTUM %d (vehicles beyond the frame's planes not drawn), B3_TRACK_BFC %d (cell %.1f m, margin "
                    "%.1f m: the held units' back faces for the cell left out of their index lists)\n",
                    int(g->car_on), int(g->bfc_on), double(g->cell), double(g->margin));
        std::fflush(stdout);
        g17_ = g;
    }
    return *g17_;
}

namespace {

// the view's handedness from its matrix (column-major, clip = V (p, 1)): +1 when a triangle facing the eye is CCW in
// NDC
float g17_handedness(const float* V, const float eye[3]) {
    float fw[3] = {V[3], V[7], V[11]};   // w's gradient: the view direction
    const float fl = std::sqrt(fw[0] * fw[0] + fw[1] * fw[1] + fw[2] * fw[2]);
    if (!(fl > 0.0f)) return 0.0f;
    for (float& c : fw) c /= fl;
    float a[3] = {0, 0, 0};   // a vector across the view, then b = fw x a
    const int k = std::fabs(fw[0]) < 0.6f ? 0 : std::fabs(fw[1]) < 0.6f ? 1 : 2;
    a[k] = 1.0f;
    const float d = a[0] * fw[0] + a[1] * fw[1] + a[2] * fw[2];
    for (int i = 0; i < 3; ++i) a[i] -= d * fw[i];
    const float b[3] = {fw[1] * a[2] - fw[2] * a[1], fw[2] * a[0] - fw[0] * a[2], fw[0] * a[1] - fw[1] * a[0]};
    float p[3][3];
    for (int i = 0; i < 3; ++i) {
        p[0][i] = eye[i] + 10.0f * fw[i];
        p[1][i] = p[0][i] + a[i];
        p[2][i] = p[0][i] + b[i];
    }
    float x[3], y[3];
    for (int j = 0; j < 3; ++j) {
        const float cx = V[0] * p[j][0] + V[4] * p[j][1] + V[8] * p[j][2] + V[12], cy = V[1] * p[j][0] + V[5] * p[j][1] + V[9] * p[j][2] + V[13];
        const float cw = V[3] * p[j][0] + V[7] * p[j][1] + V[11] * p[j][2] + V[15];
        if (!(cw > 0.0f)) return 0.0f;
        x[j] = cx / cw;
        y[j] = cy / cw;
    }
    const float ndc = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
    // world: n = a x b (= fw x a x ...) against e - p0 = -10 fw
    const float n[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    const float w = -10.0f * (n[0] * fw[0] + n[1] * fw[1] + n[2] * fw[2]);
    if (ndc == 0.0f || w == 0.0f) return 0.0f;
    return (ndc > 0.0f) == (w > 0.0f) ? 1.0f : -1.0f;
}

bool g17_identity(const float* m) {
    static const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    return std::memcmp(m, id, sizeof id) == 0;
}

}  // namespace

bool View::g17_car_out(const b3view::CarModel& cm, const b3view::CarPose& p) {
    Gpu17& g = g17();
    if (!g.car_on) return false;
    const float* V = g17_car_vp_;
    const float* V2 = replay_tag ? (cull_vp2_on ? cull_vp2 : nullptr) : nullptr;
    if (replay_tag && V2 == nullptr) return false;   // a replayed in-between camera unknown here
    ++g.car_seen;
    Gpu17::CarR& cr = g.car_r[&cm];
    const auto& mv = cm.scene.model.vertices;
    if (cr.items != cm.scene.items.data() || cr.nv != mv.size() || cr.ni != cm.scene.model.indices.size() || cr.r < 0.0f) {
        float r2 = 0.0f;
        for (const auto& v : mv) r2 = std::max(r2, v.pos[0] * v.pos[0] + v.pos[1] * v.pos[1] + v.pos[2] * v.pos[2]);
        cr.items = cm.scene.items.data();
        cr.nv = mv.size();
        cr.ni = cm.scene.model.indices.size();
        cr.r = std::isfinite(r2) ? std::sqrt(r2) * 1.001f + 0.01f : 1e30f;
    }
    const float R = cr.r;
    auto scale = [](const b3view::RowMat& m) {   // the 3x3's Frobenius norm (>= its largest stretch)
        float s = 0.0f;
        for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) s += m.r[i][j] * m.r[i][j];
        return std::sqrt(s);
    };
    auto reach = [&](int nz, const b3view::RowMat* z) {   // the part-space radius with the zone blend
        if (nz <= 0 || z == nullptr) return R;
        float mx = 0.0f;
        for (int k = 0; k < nz; ++k) {
            const float t = std::sqrt(z[k].r[3][0] * z[k].r[3][0] + z[k].r[3][1] * z[k].r[3][1] + z[k].r[3][2] * z[k].r[3][2]);
            mx = std::max(mx, scale(z[k]) * R + t);
        }
        return R + 2.0f * mx;
    };
    auto outside = [](const float* M, const float c[3], float r) {   // the sphere beyond one plane of M (2% guard)
        const float g = 1.02f;
        float row[4][4];
        for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) row[i][j] = M[4 * j + i];
        float pl[5][4];
        for (int j = 0; j < 4; ++j) {
            pl[0][j] = g * row[3][j] + row[0][j];
            pl[1][j] = g * row[3][j] - row[0][j];
            pl[2][j] = g * row[3][j] + row[1][j];
            pl[3][j] = g * row[3][j] - row[1][j];
            pl[4][j] = row[3][j];
        }
        for (auto& q : pl) {
            const float nl = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
            const float d = q[0] * c[0] + q[1] * c[1] + q[2] * c[2] + q[3];
            if (d < -r * nl * 1.0001f - 1e-4f) return true;
        }
        return false;
    };
    bool any_in = false;
    auto test = [&](const b3view::RowMat& m, float rl) {
        if (any_in) return;
        const float c[3] = {m.r[3][0], m.r[3][1], m.r[3][2]};
        const float r = rl * scale(m) + 0.01f;
        if (!std::isfinite(r) || !std::isfinite(c[0] + c[1] + c[2])) { any_in = true; return; }
        if (!outside(V, c, r)) any_in = true;
        else if (V2 != nullptr && !outside(V2, c, r)) any_in = true;
    };
    test(p.body, reach(p.deformed ? 8 : 0, p.zone));
    const int nbit = p.parts ? p.nbit : cm.npanel;
    for (int k = 0; k < nbit && k < 7; ++k) {
        if (p.parts) test(p.bit[k], reach(p.bit_deformed[k] ? 2 : 0, p.bit_zone[k]));
        else test(b3view::row_mul(cm.panel_frame[k], p.body), R);
    }
    const int nwheel = p.parts ? p.nwheel : cm.nwheel;
    for (int w = 0; w < nwheel && w < 6; ++w) test(p.parts ? p.wheel[w] : b3view::row_mul(cm.wheel_frame[w], p.main), R);
    for (int i = 0; i < p.npay && i < b3view::CarPose::kMaxPayload; ++i) test(p.pay[i], R);
    if (any_in) return false;
    ++g.car_cut;
    for (const auto& it : cm.scene.items) { ++g.car_draws_cut; g.car_tris_cut += it.index_count / 3; }   // (an upper bound: every list)
    if (g.car_cut <= 4 || g.car_cut % 2000 == 0)
        std::printf("[b3live] GPU-17 B3_CAR_FRUSTUM: %llu of %llu vehicles left out (beyond the frame), their models' %llu draws / %.1f k triangles "
                    "(every list; the drawn share is about half)\n",
                    (unsigned long long)g.car_cut, (unsigned long long)g.car_seen, (unsigned long long)g.car_draws_cut, double(g.car_tris_cut) / 1e3);
    return true;
}

void View::g17_prepare(b3gfx::Device& dev, const Frame& f, const float eye[3]) {
    Gpu17& g = g17();
    if (!g.bfc_on) return;
    ++g.frames;
    const float* V = cull_view_proj;
    if (V == nullptr || free_view) return;
    const float s = g17_handedness(V, eye);
    if (s == 0.0f) return;
    int cell[3];
    for (int a = 0; a < 3; ++a) cell[a] = int(std::floor(eye[a] / g.cell));
    std::uint64_t key = 1469598103934665603ull;   // the held units (slot, unit, kind)
    for (int j = 0; j < 17; ++j) key = (key ^ std::uint64_t(std::uint32_t(f.slot_unit[j]) * 4u + std::uint32_t(f.slot_kind[j] & 3))) * 1099511628211ull;
    const int c = g.cur.load(std::memory_order_acquire);
    if (c >= 0) {
        const Gpu17::Slot& cs = g.slots[c];
        if (cs.valid && cs.s == s && cs.units_key == key && cs.cell[0] == cell[0] && cs.cell[1] == cell[1] && cs.cell[2] == cell[2]) return;
    }
    // a slot neither current nor taken in the last 8 frames (the GPU and any kept list are done with it)
    int k = -1;
    for (int i = 0; i < 3 && k < 0; ++i)
        if (i != c && g.frames > g.use_frame[i].load(std::memory_order_relaxed) + 8) k = i;
    if (k < 0) { ++g.build_refused; return; }
    const std::uint64_t t0 = b3perf::now_ns();
    Gpu17::Slot& S = g.slots[k];
    S.valid = false;
    S.idx.clear();
    S.items.clear();
    S.of.clear();
    // the eye box: the cell grown by the margin
    float bc[3], bh[3];
    for (int a = 0; a < 3; ++a) {
        bc[a] = (float(cell[a]) + 0.5f) * g.cell;
        bh[a] = 0.5f * g.cell + g.margin;
    }
    std::uint64_t tin = 0, tout = 0;
    // the held units' items of both scenes, each scene's in ascending first index (their order in the new buffer)
    std::vector<const b3gfx::DrawItem*> src;
    std::set<int> done;
    for (int j = 0; j < 17; ++j) {
        const int u = f.slot_unit[j];
        if (u < 0 || done.count(u) || skip_units.count(u)) continue;
        done.insert(u);
        const bool high = f.slot_kind[j] == 0;
        const auto& items = high ? hi_unit : lo_unit;
        const auto& sc = high ? hi : lo;
        if (auto it = items.find(u); it != items.end())
            for (int q : it->second) if (q >= 0 && std::size_t(q) < sc.items.size()) src.push_back(&sc.items[std::size_t(q)]);
    }
    const b3gfx::DrawItem* const hb = hi.items.data();
    std::stable_sort(src.begin(), src.end(), [hb, nh = hi.items.size()](const b3gfx::DrawItem* a, const b3gfx::DrawItem* b) {
        const bool ah = a >= hb && a < hb + nh, bh2 = b >= hb && b < hb + nh;
        if (ah != bh2) return ah;
        return a->first_index < b->first_index;
    });
    S.items.reserve(src.size());
    for (const b3gfx::DrawItem* p : src) {
        const bool in_hi = p >= hb && p < hb + hi.items.size();
        const b3asset::Model& m = in_hi ? hi.model : lo.model;
        const std::size_t f0 = p->first_index, n = p->index_count;
        if (f0 + n > m.indices.size() || n % 3 != 0 || n == 0) continue;   // (left as it is)
        const bool elig = p->cull && p->shading == b3gfx::Shading::kTrack && p->track_type != 3 && !p->overlay && !p->effect && !p->post_fog &&
                          g17_identity(p->model);
        b3gfx::DrawItem d = *p;
        d.first_index = std::uint32_t(S.idx.size());
        const std::uint32_t* I = m.indices.data() + f0;
        if (!elig) {
            S.idx.insert(S.idx.end(), I, I + n);
        } else {
            std::size_t kept = 0;
            for (std::size_t t = 0; t < n; t += 3) {
                const std::uint32_t i0 = I[t], i1 = I[t + 1], i2 = I[t + 2];
                bool away = false;
                if (i0 < m.vertices.size() && i1 < m.vertices.size() && i2 < m.vertices.size()) {
                    const float* a = m.vertices[i0].pos;
                    const float* b = m.vertices[i1].pos;
                    const float* cc = m.vertices[i2].pos;
                    const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {cc[0] - a[0], cc[1] - a[1], cc[2] - a[2]};
                    const float nn[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                    const float nl = std::fabs(nn[0]) + std::fabs(nn[1]) + std::fabs(nn[2]);
                    const float dc[3] = {bc[0] - a[0], bc[1] - a[1], bc[2] - a[2]};
                    const float dist = std::fabs(dc[0]) + std::fabs(dc[1]) + std::fabs(dc[2]);
                    const float v = s * (nn[0] * dc[0] + nn[1] * dc[1] + nn[2] * dc[2]) + std::fabs(nn[0]) * bh[0] + std::fabs(nn[1]) * bh[1] +
                                    std::fabs(nn[2]) * bh[2];
                    away = nl > 0.0f && std::isfinite(v) && v < -1e-3f * nl * (dist + 1.0f);
                }
                if (away) continue;
                S.idx.push_back(i0);
                S.idx.push_back(i1);
                S.idx.push_back(i2);
                ++kept;
            }
            if (kept == 0) S.idx.insert(S.idx.end(), I, I + 3);   // (a back-facing triangle: the GPU culls it; the item stays)
            tin += n / 3;
            tout += std::max<std::size_t>(kept, 1);
        }
        d.index_count = std::uint32_t(S.idx.size() - d.first_index);
        S.of[p] = S.items.size();
        S.items.push_back(d);
    }
    if (S.idx.empty()) return;
    if (S.ib == b3gfx::kNone || S.idx.size() > S.cap) {   // (the GXM backend never frees a buffer: made rarely, with room)
        S.cap = S.idx.size() + S.idx.size() / 2;
        std::vector<std::uint32_t> room(S.cap, 0u);
        std::copy(S.idx.begin(), S.idx.end(), room.begin());
        S.ib = dev.create_index_buffer(room.data(), room.size());
    } else {
        dev.update_index_buffer(S.ib, S.idx.data(), S.idx.size());
    }
    if (S.ib == b3gfx::kNone) return;
    for (auto& d : S.items) d.indices = S.ib;
    for (int a = 0; a < 3; ++a) S.cell[a] = cell[a];
    S.s = s;
    S.units_key = key;
    S.valid = true;
    g.use_frame[k].store(g.frames, std::memory_order_relaxed);
    g.cur.store(k, std::memory_order_release);
    ++g.builds;
    g.build_ns += b3perf::now_ns() - t0;
    g.build_tris_in += tin;
    g.build_tris_out += tout;
    if (g.builds <= 4 || g.builds % 100 == 0)
        std::printf("[b3live] GPU-17 B3_TRACK_BFC build %llu (frame %llu): %zu held items, eligible %.1f k triangles -> %.1f k (%.0f%% left out), "
                    "%.2f ms (mean %.2f), %llu builds refused (slots busy)\n",
                    (unsigned long long)g.builds, (unsigned long long)g.frames, S.items.size(), double(tin) / 1e3, double(tout) / 1e3,
                    tin ? 100.0 * double(tin - tout) / double(tin) : 0.0, double(b3perf::now_ns() - t0) / 1e6,
                    double(g.build_ns) / double(g.builds) / 1e6, (unsigned long long)g.build_refused);
}

void View::g17_apply(std::size_t s0, const float eye[3]) {
    if (!g17_) return;
    Gpu17& g = *g17_;
    if (!g.bfc_on) return;
    const std::uint64_t na = g.applies.fetch_add(1, std::memory_order_relaxed) + 1;
    const int c = g.cur.load(std::memory_order_acquire);
    bool ok = c >= 0 && sp_V_ != nullptr;
    if (ok) {
        const Gpu17::Slot& S = g.slots[c];
        ok = S.valid && g17_handedness(sp_V_, eye) == S.s;
        for (int a = 0; a < 3 && ok; ++a) {   // the eye within the cell + margin / 2
            const float lo = float(S.cell[a]) * g.cell - 0.5f * g.margin, hi3 = float(S.cell[a] + 1) * g.cell + 0.5f * g.margin;
            ok = eye[a] >= lo && eye[a] <= hi3;
        }
        if (ok && sp_V2_ != nullptr) ok = g17_handedness(sp_V2_, eye) == S.s;
    }
    if (ok) {
        g.use_frame[c].store(g.frames, std::memory_order_relaxed);
        const Gpu17::Slot& S = g.slots[c];
        std::uint64_t items = 0, tin = 0, tout = 0;
        for (std::size_t i = s0; i < list_src_.size(); ++i) {
            const auto it = S.of.find(list_src_[i]);
            if (it == S.of.end()) continue;
            const b3gfx::DrawItem& d = S.items[it->second];
            tin += list_src_[i]->index_count / 3;
            tout += d.index_count / 3;
            ++items;
            list_src_[i] = &d;
        }
        g.apply_hits.fetch_add(1, std::memory_order_relaxed);
        g.apply_items.fetch_add(items, std::memory_order_relaxed);
        g.apply_tris_in.fetch_add(tin, std::memory_order_relaxed);
        g.apply_tris_out.fetch_add(tout, std::memory_order_relaxed);
    }
    if (na <= 4 || na % 600 == 0) {
        const double h = double(std::max<std::uint64_t>(1, g.apply_hits.load()));
        std::printf("[b3live] GPU-17 B3_TRACK_BFC: %llu static lists, %llu with the cell's lists (%.1f%%); %.1f items a list substituted, "
                    "%.1f k triangles a list -> %.1f k; %llu builds (%.2f ms mean)\n",
                    (unsigned long long)na, (unsigned long long)g.apply_hits.load(), 100.0 * double(g.apply_hits.load()) / double(na),
                    double(g.apply_items.load()) / h, double(g.apply_tris_in.load()) / h / 1e3, double(g.apply_tris_out.load()) / h / 1e3,
                    (unsigned long long)g.builds, g.builds ? double(g.build_ns) / double(g.builds) / 1e6 : 0.0);
        std::fflush(stdout);
    }
}

}  // namespace b3replay
