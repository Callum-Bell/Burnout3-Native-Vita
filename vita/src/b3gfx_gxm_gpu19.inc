    // ==== Draws that cannot reach the frame: counted per class, left out exactly ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: scene_pass's phase walk (g19_cut), draw_frame (g19_frame: the read
    // budget), class_log (g19_census), the 300-frame lines (g19_line).
    // The device draws without the game's camera tests (its tick camera is not the in-between frame's), so many draws are
    // clipped away whole after paying their vertices, uniforms and binds.
    // B3VITA_GXM_OFFCULL=<bits>: a 3D draw whose every vertex lies beyond one clip plane of the pass's own view_proj (w +- x,
    // w +- y, w) is left out of the pass's buckets. Exact: such a draw covers no pixel and writes no depth; the other draws
    // keep their order.
    //   bit 1: static buffers: the model-space box from draw_bounds, the 8 corners' plane values bounded in double with a margin
    //          of 1e-4 of the terms' size + 1e-6;
    //   bit 2: dynamic buffers: the same test on the box of the vertices read now (draws of <= 3072 indices, 120 k a frame);
    //   bit 4: car parts: the zone blend's bound (as car_fog_proved); undeformed parts the plain box.
    // Never: 2D, the sky, line meshes (widened in screen space), nothing with B3NATIVE_SIXTY_REPLAY=1.
    // B3VITA_GXM_OFFCULL_VERIFY=<n>: every n-th live pass each cut draw's vertices are transformed one by one and must all be
    // beyond the plane that cut it. The census (B3VITA_GPU_CLASSLOG frames): off-frame draws / triangles by class.
    const int g19_bits_ = [] { const char* e = std::getenv("B3VITA_GXM_OFFCULL"); return e && *e ? std::clamp(std::atoi(e), 0, 7) : 0; }();
    const int g19_verify_ = [] { const char* e = std::getenv("B3VITA_GXM_OFFCULL_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    long g19_dyn_budget_ = 0;
    std::uint64_t g19_seen_ = 0, g19_cut_ = 0, g19_tris_seen_ = 0, g19_tris_cut_ = 0, g19_passes_ = 0, g19_dyn_reads_ = 0, g19_frames_ = 0;
    std::uint64_t g19_cls_d_[8] = {}, g19_cls_t_[8] = {};
    std::uint64_t g19_checked_ = 0, g19_check_bad_ = 0;
    bool g19_check_pass_ = false;
    std::vector<std::pair<const DrawItem*, int>> g19_check_;   // the verify pass's cut draws and their planes
    static int g19_class(const DrawItem& it) {   // class_log's classes
        if (it.post_fog) return 7;
        if (it.effect) return 6;
        if (it.shading == Shading::kCar) return 5;
        if (it.shading == Shading::kSky) return 3;
        if (is_line(it)) return 2;
        if (it.blend == Blend::kAlpha) return 4;
        if (it.instance[3] >= 0.0f) return 1;
        return 0;
    }
    static bool g19_eligible(const DrawItem& it) {
        return !it.overlay && it.index_count > 0 && it.shading != Shading::kSky && !(it.shading == Shading::kTrack && it.track_type == 3);
    }
    // the clip rows of view_proj x model as plane coefficients over model space: x, y, w rows (a[0..2] . p + a[3])
    static void g19_rows(const float vp[16], const float m[16], double rx[4], double ry[4], double rw[4]) {
        for (int j = 0; j < 4; ++j) {
            double sx = 0, sy = 0, sw = 0;
            for (int k = 0; k < 4; ++k) {
                const double mk = double(m[j * 4 + k]);
                sx += double(vp[k * 4 + 0]) * mk;
                sy += double(vp[k * 4 + 1]) * mk;
                sw += double(vp[k * 4 + 3]) * mk;
            }
            rx[j] = sx;
            ry[j] = sy;
            rw[j] = sw;
        }
    }
    // the first plane (0 w + x, 1 w - x, 2 w + y, 3 w - y, 4 w) the whole box lies beyond, -1 none
    // (`cp` with zones: a car part's deformation bounded on top, see bit 4)
    static int g19_box_plane(const float vp[16], const float m[16], const float lo[3], const float hi[3], const CarParams* cp = nullptr) {
        double rx[4], ry[4], rw[4];
        g19_rows(vp, m, rx, ry, rw);
        const int nz = cp ? std::min(cp->zones, 8) : 0;
        auto bmax = [&](const double c[3], double c3) {   // max over the box of c.p + c3
            double s = c3;
            for (int j = 0; j < 3; ++j) s += std::max(c[j] * double(lo[j]), c[j] * double(hi[j]));
            return s;
        };
        double lmag = 0.0;   // the box's size: the margin's scale
        for (int j = 0; j < 3; ++j) lmag = std::max(lmag, std::max(std::fabs(double(lo[j])), std::fabs(double(hi[j]))));
        for (int pl = 0; pl < 5; ++pl) {
            const double sa = pl == 0 || pl == 2 ? 1.0 : -1.0;
            const double* r2 = pl < 2 ? rx : ry;
            double a[4];
            for (int j = 0; j < 4; ++j) a[j] = pl == 4 ? rw[j] : rw[j] + sa * r2[j];
            double mx, mag = std::fabs(a[3]) + (std::fabs(a[0]) + std::fabs(a[1]) + std::fabs(a[2])) * lmag;
            if (nz <= 0) {
                mx = bmax(a, a[3]);
            } else {   // car_fog_proved's bound with this plane's row
                double zmax = 0.0;
                for (int k = 0; k < nz; ++k) {
                    const float* z = cp->zone[k];
                    double e[3];
                    for (int j = 0; j < 3; ++j) e[j] = a[0] * z[j * 4 + 0] + a[1] * z[j * 4 + 1] + a[2] * z[j * 4 + 2];
                    const double e3 = a[0] * z[12] + a[1] * z[13] + a[2] * z[14];
                    zmax = std::max(zmax, bmax(e, e3));
                    mag += 2.0 * ((std::fabs(e[0]) + std::fabs(e[1]) + std::fabs(e[2])) * lmag + std::fabs(e3));
                }
                const double na[3] = {-a[0], -a[1], -a[2]};
                const double pabs = std::max(bmax(a, 0.0), bmax(na, 0.0));
                mx = a[3] + 2.0 * zmax + pabs;
            }
            if (!std::isfinite(mx) || !std::isfinite(mag)) return -1;
            if (mx < -(1e-4 * mag + 1e-6)) return pl;
        }
        return -1;
    }
    // the draw's index range's vertex box (any buffer); false: a bad index, a non-finite position or nothing to read
    bool g19_read_box(const DrawItem& it, float lo[3], float hi[3]) const {
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (!vb.mem || !ib.mem || std::size_t(it.first_index + it.index_count) * 4 > ib.cap) return false;
        const std::uint32_t* idx = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
        const std::uint8_t* vbytes = static_cast<const std::uint8_t*>(vb.mem);
        const std::size_t nv = vb.cap / sizeof(Vertex);
        for (int c = 0; c < 3; ++c) { lo[c] = 1e30f; hi[c] = -1e30f; }
        for (std::uint32_t j = 0; j < it.index_count; ++j) {
            const std::uint32_t v = idx[j];
            if (v >= nv) return false;
            float q[3];
            std::memcpy(q, vbytes + std::size_t(v) * sizeof(Vertex) + offsetof(Vertex, pos), 12);
            for (int c = 0; c < 3; ++c) {
                if (!std::isfinite(q[c])) return false;
                lo[c] = std::min(lo[c], q[c]);
                hi[c] = std::max(hi[c], q[c]);
            }
        }
        return it.index_count > 0;
    }
    // the box test of one draw: the plane it lies beyond, -1 none / not tested. `bits` which buffers may be read.
    int g19_test(const FrameParams& fp, const DrawItem& it, int bits, bool* dyn_read = nullptr) {
        if (!g19_eligible(it) || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) return -1;
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (it.shading == Shading::kCar) {
            if (!(bits & 4) || vb.dyn || ib.dyn) return -1;
            const DB* d = draw_bounds(it);
            if (!d || !d->box) return -1;
            const CarParams& cp = it.car();
            return g19_box_plane(fp.view_proj, it.model, d->lo, d->hi, &cp);
        }
        if (!vb.dyn && !ib.dyn) {
            if (!(bits & 1)) return -1;
            const DB* d = draw_bounds(it);
            if (!d || !d->box) return -1;
            return g19_box_plane(fp.view_proj, it.model, d->lo, d->hi);
        }
        if (!(bits & 2) || it.index_count > 3072 || g19_dyn_budget_ < long(it.index_count)) return -1;
        g19_dyn_budget_ -= long(it.index_count);
        if (dyn_read) *dyn_read = true;
        float lo[3], hi[3];
        if (!g19_read_box(it, lo, hi)) return -1;
        return g19_box_plane(fp.view_proj, it.model, lo, hi);
    }
    void g19_frame() {
        g19_dyn_budget_ = 120000;
        ++g19_frames_;
    }
    // scene_pass's walk: true = the draw is left out of this pass
    bool g19_cut(const FrameParams& fp, const DrawItem& it) {
        if (!g19_bits_ || !fast_ || rr_on_) return false;
        bool dr = false;
        const int pl = g19_test(fp, it, g19_bits_, &dr);
        if (live_pass_) {
            ++g19_seen_;
            g19_tris_seen_ += it.index_count / 3;
            g19_dyn_reads_ += dr;
        }
        if (pl < 0) return false;
        if (live_pass_) {
            ++g19_cut_;
            g19_tris_cut_ += it.index_count / 3;
            const int c = g19_class(it);
            ++g19_cls_d_[c];
            g19_cls_t_[c] += it.index_count / 3;
            if (g19_check_pass_) g19_check_.emplace_back(&it, pl);
        }
        return true;
    }
    // the verify: called before the walk (arms the pass) and after it (checks the cut draws vertex by vertex, in float)
    void g19_check_begin(bool two_d) {
        g19_check_.clear();
        g19_check_pass_ = g19_bits_ && g19_verify_ > 0 && live_pass_ && !two_d && (++g19_passes_ % std::uint64_t(g19_verify_)) == 0;
    }
    void g19_check_end(const FrameParams& fp) {
        if (!g19_check_pass_) return;
        g19_check_pass_ = false;
        std::uint64_t bad = 0;
        for (const auto& [ip, pl] : g19_check_) {
            const DrawItem& it = *ip;
            const Buf& vb = buffers_[it.vertices];
            const Buf& ib = buffers_[it.indices];
            float M[16];   // column-major view_proj x model (class_log's form)
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r) {
                    float s = 0.0f;
                    for (int k = 0; k < 4; ++k) s += fp.view_proj[k * 4 + r] * it.model[c * 4 + k];
                    M[c * 4 + r] = s;
                }
            const std::uint32_t* x = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
            const Vertex* vv = static_cast<const Vertex*>(vb.mem);
            const std::size_t nv = vb.cap / sizeof(Vertex);
            bool ok = true;
            for (std::uint32_t i = 0; i < it.index_count && ok; ++i) {
                const std::uint32_t q = x[i];
                if (q >= nv) { ok = false; break; }
                const float* p = vv[q].pos;
                const float cx = M[0] * p[0] + M[4] * p[1] + M[8] * p[2] + M[12], cy = M[1] * p[0] + M[5] * p[1] + M[9] * p[2] + M[13];
                const float cw = M[3] * p[0] + M[7] * p[1] + M[11] * p[2] + M[15];
                const float v = pl == 0 ? cw + cx : pl == 1 ? cw - cx : pl == 2 ? cw + cy : pl == 3 ? cw - cy : cw;
                ok = v < 0.0f;
            }
            ++g19_checked_;
            bad += !ok;
        }
        g19_check_bad_ += bad;
        std::printf("[b3gfx] GPU-19 OFFCULL check (B3VITA_GXM_OFFCULL_VERIFY %d) frame %llu: %zu cut draws checked, %llu not wholly beyond their "
                    "plane%s (total %llu checked, %llu bad)\n",
                    g19_verify_, (unsigned long long)frames_, g19_check_.size(), (unsigned long long)bad, bad ? " (DIFFERS)" : "",
                    (unsigned long long)g19_checked_, (unsigned long long)g19_check_bad_);
        g19_check_.clear();
    }
    void g19_line() {
        if (!g19_bits_) return;
        static const char* const kName[8] = {"track", "instances", "lines", "sky", "blended track", "cars", "effects", "post-fog"};
        const double fr = g19_frames_ ? double(g19_frames_) : 1.0;
        std::string by;
        char buf[96];
        for (int c = 0; c < 8; ++c) {
            if (!g19_cls_d_[c]) continue;
            std::snprintf(buf, sizeof buf, "%s%s %.1f d %.1f k t", by.empty() ? "" : "; ", kName[c], double(g19_cls_d_[c]) / fr,
                          double(g19_cls_t_[c]) / fr / 1e3);
            by += buf;
        }
        std::printf("[b3gfx] GPU-19 OFFCULL %d: %.1f of %.1f 3D draws left out a frame (%.1f k of %.1f k triangles; %llu frames) | by class: %s | "
                    "dynamic boxes read %.1f a frame\n",
                    g19_bits_, double(g19_cut_) / fr, double(g19_seen_) / fr, double(g19_tris_cut_) / fr / 1e3, double(g19_tris_seen_) / fr / 1e3,
                    (unsigned long long)g19_frames_, by.empty() ? "-" : by.c_str(), double(g19_dyn_reads_) / fr);
        g19_seen_ = g19_cut_ = g19_tris_seen_ = g19_tris_cut_ = g19_dyn_reads_ = g19_frames_ = 0;
        for (int c = 0; c < 8; ++c) g19_cls_d_[c] = g19_cls_t_[c] = 0;
    }
    // the class log's off-frame census (the list as given, every class; cars undeformed)
    void g19_census(const FrameParams& fp, const Items& items, std::uint64_t rf) {
        static const char* const kName[8] = {"track", "instances", "lines", "sky", "blended track", "cars", "effects", "post-fog"};
        std::uint64_t d[8] = {}, t[8] = {}, od[8] = {}, ot[8] = {}, bd[8] = {};
        const long keep_budget = g19_dyn_budget_;
        g19_dyn_budget_ = 1L << 30;   // (the census reads every dynamic draw; the frame's own budget restored after)
        for (const DrawItem& it : items) {
            if (it.overlay || !it.index_count || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) continue;
            const int c = g19_class(it);
            const std::uint64_t tr = it.index_count / 3;
            ++d[c];
            t[c] += tr;
            if (g19_test(fp, it, 7) >= 0) ++bd[c];
            if (c == 3) continue;   // (the sky: a direction)
            const Buf& vb = buffers_[it.vertices];
            const Buf& ib = buffers_[it.indices];
            if (!vb.mem || !ib.mem || std::size_t(it.first_index + it.index_count) * 4 > ib.cap) continue;
            float M[16];
            for (int cc = 0; cc < 4; ++cc)
                for (int r = 0; r < 4; ++r) {
                    float s = 0.0f;
                    for (int k = 0; k < 4; ++k) s += fp.view_proj[k * 4 + r] * it.model[cc * 4 + k];
                    M[cc * 4 + r] = s;
                }
            const std::uint32_t* x = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
            const Vertex* vv = static_cast<const Vertex*>(vb.mem);
            const std::size_t nv = vb.cap / sizeof(Vertex);
            unsigned all = 31u;   // the planes every vertex so far lies beyond
            for (std::uint32_t i = 0; i < it.index_count && all; ++i) {
                const std::uint32_t q = x[i];
                if (q >= nv) { all = 0; break; }
                const float* p = vv[q].pos;
                const float cx = M[0] * p[0] + M[4] * p[1] + M[8] * p[2] + M[12], cy = M[1] * p[0] + M[5] * p[1] + M[9] * p[2] + M[13];
                const float cw = M[3] * p[0] + M[7] * p[1] + M[11] * p[2] + M[15];
                unsigned b = 0;
                if (cw + cx < 0.0f) b |= 1u;
                if (cw - cx < 0.0f) b |= 2u;
                if (cw + cy < 0.0f) b |= 4u;
                if (cw - cy < 0.0f) b |= 8u;
                if (cw < 0.0f) b |= 16u;
                all &= b;
            }
            if (all) {
                ++od[c];
                ot[c] += tr;
            }
        }
        g19_dyn_budget_ = keep_budget;
        std::string line;
        char buf[160];
        std::uint64_t sd = 0, so = 0, sb = 0, st = 0, sot = 0;
        for (int c = 0; c < 8; ++c) {
            std::snprintf(buf, sizeof buf, "%s%s %llu d (%llu off, %llu box) %.1f k t (%.1f k off)", c ? "; " : "", kName[c], (unsigned long long)d[c],
                          (unsigned long long)od[c], (unsigned long long)bd[c], double(t[c]) / 1e3, double(ot[c]) / 1e3);
            line += buf;
            sd += d[c];
            so += od[c];
            sb += bd[c];
            st += t[c];
            sot += ot[c];
        }
        std::printf("[b3gfx] off-frame by class (GPU-19) race frame %llu: %s | all %llu d (%llu off, %llu box) %.1f k t (%.1f k off)\n",
                    (unsigned long long)rf, line.c_str(), (unsigned long long)sd, (unsigned long long)so, (unsigned long long)sb, double(st) / 1e3,
                    double(sot) / 1e3);
    }
