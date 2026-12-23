// Exact draw batching, the rule both sides use. The GXM backend (vita/src/b3gfx_gxm.cpp, B3VITA_GXM_INST) draws a run of
// neighbouring mesh draws that differ only in their model matrix and instance colour as ONE instanced draw: each instance's
// matrix and colour in a per-instance vertex stream, read by mesh_v.cg's VV_INST variants with the same expressions. The GPU
// processes instances and their triangles in order, so the draw order is the list's. The PC side (src/b3replay/view.cpp,
// B3_BATCH_STATS) counts the runs and checks every member expands back from the run's head field for field.
#ifndef B3GFX_BATCH_H
#define B3GFX_BATCH_H

#include <cstdint>
#include <cstring>

#include "b3gfx/b3gfx.h"

namespace b3gfx {
namespace batch {

inline bool bits_eq(const float* a, const float* b, std::size_t n) { return std::memcmp(a, b, n * sizeof(float)) == 0; }

// a draw that can be one instance of an instanced draw: a mesh draw (not a car part, not a line mesh, not the 2D stage, not
// an effect), unblended (opaque or alpha tested: no blend by As or FIX), whole triangles, nothing of it on the CPU side
// that reads the matrix (the GXM backend's per-draw decisions read the vertex alpha, the instance alpha, the texture and
// the state: kept equal across a run below)
inline bool instance_candidate(const DrawItem& it) {
    return it.index_count > 0 && it.index_count % 3 == 0 && !it.overlay && !it.effect && !it.car_ && it.shading != Shading::kCar &&
           it.blend != Blend::kAlpha && !(it.blend_fix >= 0.0f) &&
           !(it.shading == Shading::kTrack && it.track_type == 3);   // (line meshes: their own blend and widening)
}

// `b` drawn as another instance of `a`'s draw: both candidates, and every field the same except `model` and the instance
// colour's rgb (floats compared by their bits; the instance alpha stays equal: the alpha-test decision reads it)
inline bool instance_mergeable(const DrawItem& a, const DrawItem& b) {
    if (!instance_candidate(a) || !instance_candidate(b)) return false;
    return a.vertices == b.vertices && a.indices == b.indices && a.first_index == b.first_index && a.index_count == b.index_count &&
           a.texture == b.texture && a.blend == b.blend && bits_eq(a.tint, b.tint, 4) && bits_eq(&a.lighting, &b.lighting, 1) &&
           bits_eq(&a.alpha_ref, &b.alpha_ref, 1) && a.shading == b.shading && a.track_type == b.track_type &&
           bits_eq(a.track_param, b.track_param, 2) && bits_eq(&a.instance[3], &b.instance[3], 1) && a.gs_test == b.gs_test &&
           a.textured == b.textured && bits_eq(&a.blend_fix, &b.blend_fix, 1) && a.cull == b.cull && bits_eq(&a.uv_scroll, &b.uv_scroll, 1) &&
           a.post_fog == b.post_fog && a.gs_alpha == b.gs_alpha && a.clamp_uv == b.clamp_uv && a.overlay_blend == b.overlay_blend &&
           a.alpha_only == b.alpha_only && a.point_sample == b.point_sample && a.repeat_u == b.repeat_u && a.repeat_v == b.repeat_v &&
           a.sharp_alpha == b.sharp_alpha && bits_eq(&a.sharp_level, &b.sharp_level, 1) && bits_eq(a.scissor, b.scissor, 4) &&
           a.overlay_ztest == b.overlay_ztest && a.overlay_zwrite == b.overlay_zwrite;
}

// one instance's stream record (mesh_v.cg VV_INST: i_m0..i_m3 = the matrix's 16 floats as the `model` uniform takes them,
// i_c = the instance colour as the `inst` uniform takes it)
struct InstanceRecord {
    float model[16];
    float inst[4];
};
static_assert(sizeof(InstanceRecord) == 80, "instance record");

inline void instance_record(const DrawItem& it, InstanceRecord& r) {
    std::memcpy(r.model, it.model, sizeof r.model);
    std::memcpy(r.inst, it.instance, sizeof r.inst);
}

// the list-level check: `m` rebuilt from the run's head and m's own record equals m in every field (true: exact)
inline bool expands_to(const DrawItem& head, const DrawItem& m) {
    DrawItem e = head;
    InstanceRecord r;
    instance_record(m, r);
    std::memcpy(e.model, r.model, sizeof e.model);
    std::memcpy(e.instance, r.inst, sizeof e.instance);
    return instance_mergeable(e, m) && bits_eq(e.model, m.model, 16) && bits_eq(e.instance, m.instance, 4) && e.car_ == m.car_ &&
           e.effect == m.effect && e.overlay == m.overlay;
}

// The GXM backend's car palette (vita/src/b3gfx_gxm_carpal.inc, B3VITA_GXM_CARPAL): in a run of consecutive unblended car
// parts, the parts one draw can carry (same buffers, texture, fragment and car-level vertex inputs) are drawn together at
// the first one's place. The list-level rule here is at least as wide as the device's, so a PC pixel check of this order
// (live.cpp B3_CARPAL_CHECK) covers the device's moves.
inline bool car_palette_opaque(const DrawItem& it) {
    if (it.shading != Shading::kCar || !it.car_ || !it.index_count || it.overlay) return false;
    const CarParams& c = *it.car_;
    return !c.alpha_as && c.fix == 128.0f && c.fade == 1.0f;
}
inline bool car_palette_same(const DrawItem& a, const DrawItem& b) {
    const CarParams& p = *a.car_;
    const CarParams& q = *b.car_;
    if (a.vertices != b.vertices || a.indices != b.indices || a.texture != b.texture || a.blend != b.blend || a.cull != b.cull) return false;
    return p.env_mode == q.env_mode && bits_eq(p.env_colour, q.env_colour, 4) && p.env_texture == q.env_texture &&
           p.env_frame_units == q.env_frame_units && bits_eq(&p.reflect, &q.reflect, 1) && bits_eq(&p.sky_open, &q.sky_open, 1) &&
           p.zones == q.zones && bits_eq(&p.zone[0][0], &q.zone[0][0], 16 * std::size_t(p.zones < 0 ? 0 : p.zones > 8 ? 8 : p.zones)) &&
           bits_eq(p.sh, q.sh, 16) && bits_eq(p.view_dir, q.view_dir, 3);
}
// `in` in the palette's order into `out`; returns the parts drawn away from their own place
template <class Vec>
inline std::size_t car_palette_order(const Vec& in, Vec& out, unsigned max_group = 16) {
    out.clear();
    out.reserve(in.size());
    std::size_t moved = 0;
    std::vector<std::size_t> heads;
    std::vector<int> group;
    for (std::size_t j = 0; j < in.size();) {
        if (!car_palette_opaque(in[j])) { out.push_back(in[j++]); continue; }
        std::size_t e = j;
        while (e < in.size() && car_palette_opaque(in[e])) ++e;
        heads.clear();
        group.assign(e - j, -1);
        std::vector<std::vector<std::size_t>> gm;
        for (std::size_t k = j; k < e; ++k) {
            for (std::size_t g = 0; g < heads.size(); ++g)
                if (gm[g].size() < max_group && car_palette_same(in[heads[g]], in[k])) { group[k - j] = int(g); gm[g].push_back(k); break; }
            if (group[k - j] < 0) { group[k - j] = int(heads.size()); heads.push_back(k); gm.push_back({k}); }
        }
        for (std::size_t k = j; k < e; ++k) {
            const auto& m = gm[std::size_t(group[k - j])];
            if (m.front() != k) continue;   // drawn with its group
            for (std::size_t x : m) {
                moved += x != out.size();   // (out holds one item per item of `in` before it: its new index)
                out.push_back(in[x]);
            }
        }
        j = e;
    }
    return moved;
}

}  // namespace batch
}  // namespace b3gfx

#endif
