// view.h g20_; included at the end of view.cpp: the props beyond the frame left out where the list is built.

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace b3replay {

void View::g20_init() {
    if (g20_on_ >= 0) return;
    const char* e = std::getenv("B3_PROP_FRUSTUM");
    g20_on_ = e && *e && std::atoi(e) == 0 ? 0 : 1;   // default 1; =0 off
    const char* v = std::getenv("B3_PROP_FRUSTUM_VERIFY");
    g20_verify_ = v && *v ? std::max(0, std::atoi(v)) : 0;
    std::printf("[b3live] GPU-20: B3_PROP_FRUSTUM %d (props beyond the frame's planes not listed), VERIFY %d\n", g20_on_, g20_verify_);
    std::fflush(stdout);
}

void View::g20_build() {
    g20_init();
    g20_box_.clear();
    g20_memo_.clear();
    g20_lbox_.clear();
    g20_verts_.clear();
    if (g20_on_ <= 0) return;
    const b3view::Scene& sc = hi;
    // a hi item's draw range's model-space box (false: no range or no vertices) and (VERIFY) its positions
    auto range_box = [&](int k, float lo[3], float hi3[3]) {
        for (int a = 0; a < 3; ++a) { lo[a] = 1e30f; hi3[a] = -1e30f; }
        if (k < 0 || std::size_t(k) < sc.item_base || std::size_t(k) - sc.item_base >= sc.model.draws.size()) return false;
        const auto& r = sc.model.draws[std::size_t(k) - sc.item_base];
        bool got = false;
        for (std::uint32_t i = r.first_index; i < r.first_index + r.index_count && i < sc.model.indices.size(); ++i) {
            const std::uint32_t vi = sc.model.indices[i];
            if (vi >= sc.model.vertices.size()) continue;
            const float* p = sc.model.vertices[vi].pos;
            for (int a = 0; a < 3; ++a) { lo[a] = std::min(lo[a], p[a]); hi3[a] = std::max(hi3[a], p[a]); }
            got = true;
        }
        if (got && g20_verify_ > 0) {
            const std::uint64_t key = std::uint64_t(r.first_index) << 32 | r.index_count;
            if (!g20_verts_.count(key)) {
                std::vector<std::uint32_t> ix(sc.model.indices.begin() + std::ptrdiff_t(std::min<std::size_t>(r.first_index, sc.model.indices.size())),
                                              sc.model.indices.begin() + std::ptrdiff_t(std::min<std::size_t>(std::size_t(r.first_index) + r.index_count,
                                                                                                            sc.model.indices.size())));
                std::sort(ix.begin(), ix.end());
                ix.erase(std::unique(ix.begin(), ix.end()), ix.end());
                std::vector<float>& vs = g20_verts_[key];
                for (std::uint32_t vi : ix)
                    if (vi < sc.model.vertices.size()) for (int a = 0; a < 3; ++a) vs.push_back(sc.model.vertices[vi].pos[a]);
            }
        }
        return got && std::isfinite(lo[0] + lo[1] + lo[2] + hi3[0] + hi3[1] + hi3[2]);
    };
    std::size_t boxed = 0;
    g20_box_.assign(always.size() * 6, 0.0f);
    for (std::size_t q = 0; q < always.size(); ++q) {
        float* b = &g20_box_[q * 6];
        b[0] = 1.0f; b[3] = -1.0f;   // no box: always kept
        float lo[3], hi3[3];
        const int k = always[q];
        if (!range_box(k, lo, hi3) || std::size_t(k) >= sc.items.size()) continue;
        const float* M = sc.items[std::size_t(k)].model;   // its fixed placement (column-major)
        float ilo[3] = {1e30f, 1e30f, 1e30f}, ihi[3] = {-1e30f, -1e30f, -1e30f};
        for (int c = 0; c < 8; ++c) {
            const float x = (c & 1) ? hi3[0] : lo[0], y = (c & 2) ? hi3[1] : lo[1], z = (c & 4) ? hi3[2] : lo[2];
            const float w[3] = {M[0] * x + M[4] * y + M[8] * z + M[12], M[1] * x + M[5] * y + M[9] * z + M[13], M[2] * x + M[6] * y + M[10] * z + M[14]};
            for (int a = 0; a < 3; ++a) { ilo[a] = std::min(ilo[a], w[a]); ihi[a] = std::max(ihi[a], w[a]); }
        }
        if (!std::isfinite(ilo[0] + ilo[1] + ilo[2] + ihi[0] + ihi[1] + ihi[2])) continue;
        for (int a = 0; a < 3; ++a) { b[a] = ilo[a]; b[a + 3] = ihi[a]; }
        ++boxed;
    }
    std::size_t dyn = 0;
    g20_lbox_.assign(sc.items.size() * 6, 0.0f);
    for (std::size_t k = 0; k < sc.items.size(); ++k) { g20_lbox_[k * 6] = 1.0f; g20_lbox_[k * 6 + 3] = -1.0f; }
    for (const auto& [pl, ks] : prop_items) {
        (void)pl;
        for (int k : ks) {
            float lo[3], hi3[3];
            if (k < 0 || std::size_t(k) >= sc.items.size() || !range_box(k, lo, hi3)) continue;
            for (int a = 0; a < 3; ++a) { g20_lbox_[std::size_t(k) * 6 + std::size_t(a)] = lo[a]; g20_lbox_[std::size_t(k) * 6 + 3 + std::size_t(a)] = hi3[a]; }
            ++dyn;
        }
    }
    std::size_t nv = 0;
    for (const auto& [key, vs] : g20_verts_) { (void)key; nv += vs.size() / 3; }
    std::printf("[b3live] GPU-20 B3_PROP_FRUSTUM build: %zu of %zu static props boxed, %zu dynamic prop items boxed%s (%zu ranges, %zu positions kept)\n",
                boxed, always.size(), dyn, g20_verify_ > 0 ? "; VERIFY" : "", g20_verts_.size(), nv);
    std::fflush(stdout);
}

namespace {
// the box (lo, hi) at column-major M wholly beyond one plane of V (x = +-w g, y = +-w g, w = 0), as clip_one tests it
bool g20_box_out(const float* V, const float lo[3], const float hi3[3], float g) {
    int out[5] = {0, 0, 0, 0, 0};
    for (int c = 0; c < 8; ++c) {
        const float x = (c & 1) ? hi3[0] : lo[0], y = (c & 2) ? hi3[1] : lo[1], z = (c & 4) ? hi3[2] : lo[2];
        const float cx = V[0] * x + V[4] * y + V[8] * z + V[12], cy = V[1] * x + V[5] * y + V[9] * z + V[13];
        const float cw = V[3] * x + V[7] * y + V[11] * z + V[15], gw = cw * g;
        out[0] += cx < -gw; out[1] += cx > gw; out[2] += cy < -gw; out[3] += cy > gw; out[4] += cw <= 0.0f;
    }
    for (int k = 0; k < 5; ++k) if (out[k] == 8) return true;
    return false;
}
// every position (model space, at column-major M) in one of the half-spaces x < -w g, x > w g, y < -w g, y > w g
bool g20_verts_out(const float* V, const float* M, const std::vector<float>& vs, float g) {
    const std::size_t n = vs.size() / 3;
    if (n == 0) return true;
    std::size_t out[5] = {0, 0, 0, 0, 0};
    for (std::size_t i = 0; i < n; ++i) {
        const float x = vs[i * 3], y = vs[i * 3 + 1], z = vs[i * 3 + 2];
        const float w[3] = {M[0] * x + M[4] * y + M[8] * z + M[12], M[1] * x + M[5] * y + M[9] * z + M[13], M[2] * x + M[6] * y + M[10] * z + M[14]};
        const float cx = V[0] * w[0] + V[4] * w[1] + V[8] * w[2] + V[12], cy = V[1] * w[0] + V[5] * w[1] + V[9] * w[2] + V[13];
        const float cw = V[3] * w[0] + V[7] * w[1] + V[11] * w[2] + V[15], gw = cw * g;
        out[0] += cx < -gw; out[1] += cx > gw; out[2] += cy < -gw; out[3] += cy > gw; out[4] += cw <= 0.0f;
    }
    for (int k = 0; k < 5; ++k) if (out[k] == n) return true;
    return false;
}
}  // namespace

bool View::g20_dyn_out(int k, const float* model) {
    if (g20_on_ <= 0 || free_view || cull_view_proj == nullptr || (sun_shadows && prop_shadows)) return false;
    if (k < 0 || std::size_t(k) * 6 + 6 > g20_lbox_.size()) return false;
    const float* lb = &g20_lbox_[std::size_t(k) * 6];
    if (!(lb[0] <= lb[3])) return false;
    const float* V2 = replay_tag ? (cull_vp2_on ? cull_vp2 : nullptr) : nullptr;
    if (replay_tag && V2 == nullptr) return false;   // a replayed in-between camera unknown here
    ++g20_dseen_;
    const float* M = model;
    float ilo[3] = {1e30f, 1e30f, 1e30f}, ihi[3] = {-1e30f, -1e30f, -1e30f};
    for (int c = 0; c < 8; ++c) {
        const float x = (c & 1) ? lb[3] : lb[0], y = (c & 2) ? lb[4] : lb[1], z = (c & 4) ? lb[5] : lb[2];
        const float w[3] = {M[0] * x + M[4] * y + M[8] * z + M[12], M[1] * x + M[5] * y + M[9] * z + M[13], M[2] * x + M[6] * y + M[10] * z + M[14]};
        for (int a = 0; a < 3; ++a) { ilo[a] = std::min(ilo[a], w[a]); ihi[a] = std::max(ihi[a], w[a]); }
    }
    if (!std::isfinite(ilo[0] + ilo[1] + ilo[2] + ihi[0] + ihi[1] + ihi[2])) return false;
    const float g = std::max(cull_guard, 1.02f);
    if (!g20_box_out(cull_view_proj, ilo, ihi, g)) return false;
    if (V2 != nullptr && !g20_box_out(V2, ilo, ihi, g)) return false;
    ++g20_dcut_;
    return true;
}

void View::g20_static_end(const float* V, const float* V2, float guard) {
    ++g20_parts_;
    if (g20_verify_ > 0 && g20_parts_ % std::uint64_t(g20_verify_) == 0 && V != nullptr) {
        ++g20_vparts_;
        std::uint64_t bad0 = g20_bad_;
        for (int q : g20_cut_now_) {
            const int k = always[std::size_t(q)];
            if (std::size_t(k) < hi.item_base || std::size_t(k) - hi.item_base >= hi.model.draws.size()) continue;
            const auto& r = hi.model.draws[std::size_t(k) - hi.item_base];
            const auto vs = g20_verts_.find(std::uint64_t(r.first_index) << 32 | r.index_count);
            if (vs == g20_verts_.end()) continue;
            ++g20_checked_;
            const float* M = hi.items[std::size_t(k)].model;
            const bool ok = g20_verts_out(V, M, vs->second, guard) && (V2 == nullptr || g20_verts_out(V2, M, vs->second, guard));
            if (!ok && ++g20_bad_ <= 8)
                std::printf("[b3live] GPU-20 PROP_FRUSTUM check: prop %d (item %d) cut with a vertex in the frame (DIFFERS)\n", q, k);
        }
        if (g20_vparts_ <= 4 || g20_vparts_ % 50 == 0 || g20_bad_ != bad0)
            std::printf("[b3live] GPU-20 PROP_FRUSTUM check: %llu parts checked, %llu cut props checked, %llu with a vertex in the frame%s\n",
                        (unsigned long long)g20_vparts_, (unsigned long long)g20_checked_, (unsigned long long)g20_bad_, g20_bad_ ? " (DIFFERS)" : "");
    }
    if (g20_parts_ <= 4 || g20_parts_ % 600 == 0) {
        const double n = double(g20_parts_);
        std::printf("[b3live] GPU-20 B3_PROP_FRUSTUM: %.1f of %.1f props left out a static part (%.1f k of %.1f k triangles; guard %.3f%s); "
                    "dynamic %llu of %llu so far; check %llu cut, %llu DIFFER\n",
                    double(g20_cut_) / n, double(g20_seen_) / n, double(g20_tris_cut_) / n / 1e3, double(g20_tris_seen_) / n / 1e3, double(guard),
                    V2 ? ", with cull_vp2" : "", (unsigned long long)g20_dcut_, (unsigned long long)g20_dseen_, (unsigned long long)g20_checked_,
                    (unsigned long long)g20_bad_);
        std::fflush(stdout);
    }
}

}  // namespace b3replay
