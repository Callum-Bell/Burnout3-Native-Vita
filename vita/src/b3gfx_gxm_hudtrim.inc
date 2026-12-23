    // ==== The HUD's blended draws clipped to where their texture can change a pixel (B3VITA_GPU_HUDTRIM=1) ====
    // (included in the GXM backend's class body; the 2D stage's loop in scene_pass calls hudtrim_clip per draw)
    // HUD quads are large and mostly transparent. With the 2D stage's source-alpha blends (blend_class 2) and MODULATE, a pixel
    // whose bilinear taps all read alpha-0 texels keeps Cd exactly. Per texture, level 0's box of texels with alpha > 0
    // (Tex::hb, made where texels are written; dropped by any later write). Per eligible 2D draw (textured, that blend, no
    // instance colour, no sharp alpha, no depth, <= kHtMaxIdx indices, w = 1, not a movie texture; a mip chain only where
    // magnified), each triangle is clipped in screen space to the texel box grown by the bilinear footprint and a texel; the
    // union of the pieces' pixel boxes becomes the draw's region clip (with its scissor). Nothing left: not drawn. Only pixels
    // whose As is exactly 0 are left out.
    // B3VITA_GPU_HUDTRIM_VERIFY=<n>: every n-th frame drawn offscreen with the trim on / off and compared; a difference turns
    // it off.
    const int hudtrim_ = [] { const char* e = std::getenv("B3VITA_GPU_HUDTRIM"); return e && *e ? std::atoi(e) : 0; }();
    const int hudtrim_verify_ = [] { const char* e = std::getenv("B3VITA_GPU_HUDTRIM_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    static constexpr std::uint32_t kHtMaxIdx = 96;
    bool hudtrim_off_ = false;    // the verify's reference pass
    bool hudtrim_dead_ = false;   // a verify differed: off for the run
    std::uint64_t ht_frames_ = 0, ht_draws_ = 0, ht_elig_ = 0, ht_trim_ = 0, ht_skip_ = 0, ht_nobox_ = 0;
    double ht_before_ = 0, ht_after_ = 0;
    std::uint64_t ht_vchecks_ = 0, ht_vbad_ = 0;
    std::uint32_t ht_ftrim_ = 0, ht_fskip_ = 0;   // this pass's counts (the verify's line)
    bool hudtrim_live() const { return hudtrim_ > 0 && !hudtrim_off_ && !hudtrim_dead_; }

    // level 0's alpha box from tightly packed RGBA rows (w x h)
    static void hud_alpha_box(const std::uint8_t* rgba, int w, int h, std::int16_t* b) {
        int x0 = w, y0 = h, x1 = -1, y1 = -1;
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* r = rgba + std::size_t(y) * std::size_t(w) * 4u + 3u;
            int fx = -1, lx = -1;
            for (int x = 0; x < w; ++x)
                if (r[std::size_t(x) * 4u]) {
                    if (fx < 0) fx = x;
                    lx = x;
                }
            if (fx >= 0) {
                x0 = std::min(x0, fx);
                x1 = std::max(x1, lx);
                y0 = std::min(y0, y);
                y1 = y;
            }
        }
        if (x1 < 0) { b[0] = 0; b[1] = 0; b[2] = -1; b[3] = -1; }
        else { b[0] = std::int16_t(x0); b[1] = std::int16_t(y0); b[2] = std::int16_t(x1); b[3] = std::int16_t(y1); }
    }
    void hud_box_set(Tex& t, const std::uint8_t* rgba, int w, int h) {
        if (hudtrim_ <= 0 || !rgba || w != t.w || h != t.h || w <= 0 || h <= 0 || w > 4096 || h > 4096) { t.hb_ok = false; return; }
        hud_alpha_box(rgba, w, h, t.hb);
        t.hb_ok = true;
        t.hb_ver = t.pre_ver;
    }

    // Sutherland-Hodgman against one bound of an affine coordinate (k 2 = u, 3 = v; lo: keep >= val, else <= val)
    static int ht_clip(const float (*in)[4], int n, float (*out)[4], int k, float val, bool lo) {
        int m = 0;
        for (int i = 0; i < n; ++i) {
            const float* a = in[i];
            const float* b = in[(i + 1) % n];
            const float da = lo ? a[k] - val : val - a[k], db = lo ? b[k] - val : val - b[k];
            if (da >= 0) { for (int c = 0; c < 4; ++c) out[m][c] = a[c]; ++m; }
            if ((da >= 0) != (db >= 0)) {
                const float t = da / (da - db);
                for (int c = 0; c < 4; ++c) out[m][c] = a[c] + (b[c] - a[c]) * t;
                ++m;
            }
        }
        return m;
    }
    // The draw's region clip. 0: not eligible; 1: clip set in r (x0 y0 x1 y1 inclusive pixels, inside [0, W) x [0,
    // H)); 2: nothing can change (not drawn). sc: the scissor in pixels (x0 y0 x1 y1 exclusive) or none.
    int hudtrim_clip(const DrawItem& it, int W, int H, const int* sc, int* r) {
        ++ht_draws_;
        if (!it.textured || it.texture == kNone || it.texture >= textures_.size() || it.alpha_only || it.sharp_alpha ||
            it.blend_fix >= 0.0f || it.instance[3] >= 0.0f || it.shading != Shading::kTrack || it.overlay_ztest || it.overlay_zwrite ||
            !it.overlay_blend)
            return 0;
        bool rad = false;
        if (blend_class(it, &rad) != 2) return 0;
        if (!it.index_count || it.index_count % 3 || it.index_count > kHtMaxIdx || it.vertices >= buffers_.size() || it.indices >= buffers_.size())
            return 0;
        ++ht_elig_;
        const Tex& t = textures_[it.texture];
        if (!t.hb_ok || t.hb_ver != t.pre_ver || t.ref || t.w <= 0 || t.h <= 0) { ++ht_nobox_; return 0; }
        const bool mipped = sceGxmTextureGetMipmapCount(&t.t) > 1;
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (!vb.mem || !ib.mem || std::size_t(it.first_index + it.index_count) * 4 > ib.cap) { ++ht_nobox_; return 0; }
        const std::uint32_t* idx = reinterpret_cast<const std::uint32_t*>(shadow_bytes(it.indices)) + it.first_index;
        const std::uint8_t* vbytes = shadow_bytes(it.vertices);
        const std::size_t nv = vb.cap / sizeof(Vertex);
        const float* m = it.model;
        const float TW = float(t.w), TH = float(t.h);
        const bool empty = t.hb[2] < t.hb[0];
        // the UV bounds a sample can reach a non-zero texel from (bilinear: taps floor(s), floor(s) + 1, s = u TW - 0.5;
        // a non-zero tap iff s in (x0 - 1, x1 + 1)), one texel of margin; an edge texel inside the box: clamped UVs past
        // it read it, so that side has no bound
        const float kInf = 1e30f;
        float ulo = (float(t.hb[0]) - 1.5f) / TW, uhi = (float(t.hb[2]) + 2.5f) / TW;
        float vlo = (float(t.hb[1]) - 1.5f) / TH, vhi = (float(t.hb[3]) + 2.5f) / TH;
        if (t.hb[0] <= 1) ulo = -kInf;
        if (t.hb[2] >= t.w - 2) uhi = kInf;
        if (t.hb[1] <= 1) vlo = -kInf;
        if (t.hb[3] >= t.h - 2) vhi = kInf;
        if (it.repeat_u && (ulo == -kInf || uhi == kInf)) { ulo = -kInf; uhi = kInf; }   // (a repeated axis: the far edge's taps wrap)
        if (it.repeat_v && (vlo == -kInf || vhi == kInf)) { vlo = -kInf; vhi = kInf; }
        const float scroll = it.uv_scroll;   // mesh_v.cg: v_uv.x += flags.y (the track model)
        float bx0 = kInf, by0 = kInf, bx1 = -kInf, by1 = -kInf;   // the pieces' union
        float ax0 = kInf, ay0 = kInf, ax1 = -kInf, ay1 = -kInf;   // the triangles' (the area before)
        for (std::uint32_t j = 0; j < it.index_count; j += 3) {
            float tri[3][4];
            for (int q = 0; q < 3; ++q) {
                const std::uint32_t v = idx[j + std::uint32_t(q)];
                if (v >= nv) { ++ht_nobox_; return 0; }
                const std::uint8_t* p = vbytes + std::size_t(v) * sizeof(Vertex);
                float pos[3], uv[2];
                std::memcpy(pos, p, sizeof pos);
                std::memcpy(uv, p + offsetof(Vertex, uv), sizeof uv);
                const float cx = m[0] * pos[0] + m[4] * pos[1] + m[8] * pos[2] + m[12];
                const float cy = m[1] * pos[0] + m[5] * pos[1] + m[9] * pos[2] + m[13];
                const float cw = m[3] * pos[0] + m[7] * pos[1] + m[11] * pos[2] + m[15];
                if (!(std::fabs(cw - 1.0f) <= 1e-6f)) { ++ht_nobox_; return 0; }   // (w = 1: the UVs affine in the screen)
                tri[q][0] = (cx * 0.5f + 0.5f) * float(W);
                tri[q][1] = (0.5f - cy * 0.5f) * float(H);
                tri[q][2] = uv[0] + scroll;
                tri[q][3] = uv[1];
                if (!std::isfinite(tri[q][0]) || !std::isfinite(tri[q][1]) || !std::isfinite(tri[q][2]) || !std::isfinite(tri[q][3])) { ++ht_nobox_; return 0; }
            }
            for (int q = 0; q < 3; ++q) {
                ax0 = std::min(ax0, tri[q][0]); ax1 = std::max(ax1, tri[q][0]);
                ay0 = std::min(ay0, tri[q][1]); ay1 = std::max(ay1, tri[q][1]);
            }
            const float e1x = tri[1][0] - tri[0][0], e1y = tri[1][1] - tri[0][1], e2x = tri[2][0] - tri[0][0], e2y = tri[2][1] - tri[0][1];
            const float det = e1x * e2y - e2x * e1y;
            if (det == 0.0f) continue;   // (zero area: no pixel)
            if (mipped) {   // a mip chain: only where the draw magnifies (level 0 sampled)
                const float du1 = (tri[1][2] - tri[0][2]) * TW, du2 = (tri[2][2] - tri[0][2]) * TW;
                const float dv1 = (tri[1][3] - tri[0][3]) * TH, dv2 = (tri[2][3] - tri[0][3]) * TH;
                const float ux = (du1 * e2y - du2 * e1y) / det, uy = (du2 * e1x - du1 * e2x) / det;
                const float vx = (dv1 * e2y - dv2 * e1y) / det, vy = (dv2 * e1x - dv1 * e2x) / det;
                const float rho = std::max(ux * ux + vx * vx, uy * uy + vy * vy);   // (squared)
                if (!(rho < 0.81f)) { ++ht_nobox_; return 0; }
            }
            if (empty) continue;
            float lu = ulo, hu = uhi, lv = vlo, hv = vhi;
            const float tu0 = std::min({tri[0][2], tri[1][2], tri[2][2]}), tu1 = std::max({tri[0][2], tri[1][2], tri[2][2]});
            const float tv0 = std::min({tri[0][3], tri[1][3], tri[2][3]}), tv1 = std::max({tri[0][3], tri[1][3], tri[2][3]});
            if (it.repeat_u && (tu0 < 0.0f || tu1 > 1.0f)) { lu = -kInf; hu = kInf; }   // (a repeated copy of the box)
            if (it.repeat_v && (tv0 < 0.0f || tv1 > 1.0f)) { lv = -kInf; hv = kInf; }
            if (lu == -kInf && hu == kInf && lv == -kInf && hv == kInf) {   // (no bound: the whole triangle)
                for (int q = 0; q < 3; ++q) {
                    bx0 = std::min(bx0, tri[q][0]); bx1 = std::max(bx1, tri[q][0]);
                    by0 = std::min(by0, tri[q][1]); by1 = std::max(by1, tri[q][1]);
                }
                continue;
            }
            float a[9][4], b[9][4];
            int n = 3;
            for (int q = 0; q < 3; ++q) for (int c = 0; c < 4; ++c) a[q][c] = tri[q][c];
            if (lu > -kInf) n = ht_clip(a, n, b, 2, lu, true); else for (int q = 0; q < n; ++q) for (int c = 0; c < 4; ++c) b[q][c] = a[q][c];
            if (n && hu < kInf) n = ht_clip(b, n, a, 2, hu, false); else for (int q = 0; q < n; ++q) for (int c = 0; c < 4; ++c) a[q][c] = b[q][c];
            if (n && lv > -kInf) n = ht_clip(a, n, b, 3, lv, true); else for (int q = 0; q < n; ++q) for (int c = 0; c < 4; ++c) b[q][c] = a[q][c];
            if (n && hv < kInf) n = ht_clip(b, n, a, 3, hv, false); else for (int q = 0; q < n; ++q) for (int c = 0; c < 4; ++c) a[q][c] = b[q][c];
            for (int q = 0; q < n; ++q) {
                bx0 = std::min(bx0, a[q][0]); bx1 = std::max(bx1, a[q][0]);
                by0 = std::min(by0, a[q][1]); by1 = std::max(by1, a[q][1]);
            }
        }
        // the scissor (and the target) in pixels
        int cx0 = 0, cy0 = 0, cx1 = W, cy1 = H;
        if (sc) { cx0 = std::max(cx0, sc[0]); cy0 = std::max(cy0, sc[1]); cx1 = std::min(cx1, sc[2]); cy1 = std::min(cy1, sc[3]); }
        auto area = [&](float x0, float y0, float x1, float y1) {
            const float w = std::min(x1, float(cx1)) - std::max(x0, float(cx0)), h = std::min(y1, float(cy1)) - std::max(y0, float(cy0));
            return w > 0 && h > 0 ? double(w) * double(h) / (double(W) * double(H)) : 0.0;
        };
        const double before = ax1 >= ax0 ? area(ax0, ay0, ax1, ay1) : 0.0;
        ht_before_ += before;
        if (!(bx1 >= bx0)) {   // no piece: nothing can change
            ++ht_skip_;
            ++ht_fskip_;
            return 2;
        }
        // pixel centres at +0.5: one pixel of margin round the pieces' box
        const int x0 = std::max(cx0, int(std::floor(bx0)) - 1), y0 = std::max(cy0, int(std::floor(by0)) - 1);
        const int x1 = std::min(cx1, int(std::ceil(bx1)) + 1), y1 = std::min(cy1, int(std::ceil(by1)) + 1);   // (exclusive)
        if (x1 <= x0 || y1 <= y0) {
            ++ht_skip_;
            ++ht_fskip_;
            return 2;
        }
        ht_after_ += area(float(x0), float(y0), float(x1), float(y1));
        ++ht_trim_;
        ++ht_ftrim_;
        r[0] = x0;
        r[1] = y0;
        r[2] = x1 - 1;
        r[3] = y1 - 1;
        return 1;
    }
    // once a live frame (draw_frame_items' end): the counters' line
    void hudtrim_frame() {
        if (hudtrim_ <= 0 || ++ht_frames_ % 600 != 0) return;
        const double f = double(ht_frames_ >= 600 ? 600 : ht_frames_);
        std::printf("[b3gfx] HUDTRIM (B3VITA_GPU_HUDTRIM %d%s) 600 frames: %.1f 2D draws a frame, %.1f eligible, %.1f trimmed, %.1f skipped (nothing "
                    "visible), %.1f no box; area a frame before %.3f screens, after %.3f (saved %.3f: ~%.2f ms of GPU at ~1.8 ms a screen, S71)\n",
                    hudtrim_, hudtrim_dead_ ? ", OFF: a verify differed" : "", double(ht_draws_) / f, double(ht_elig_) / f, double(ht_trim_) / f,
                    double(ht_skip_) / f, double(ht_nobox_) / f, ht_before_ / f, ht_after_ / f, (ht_before_ - ht_after_) / f,
                    1.8 * (ht_before_ - ht_after_) / f);
        ht_draws_ = ht_elig_ = ht_trim_ = ht_skip_ = ht_nobox_ = 0;
        ht_before_ = ht_after_ = 0;
    }
    // B3VITA_GPU_HUDTRIM_VERIFY: the frame offscreen with the trim and without, byte for byte (draw_frame_spans)
    void hudtrim_verify(const FrameParams& fp, const Items& items) {
        if (hudtrim_ <= 0 || hudtrim_verify_ <= 0 || hudtrim_dead_ || fp.reproj.kind == 2) return;
        if (frames_ % std::uint64_t(hudtrim_verify_) != std::uint64_t(hudtrim_verify_ / 2)) return;
        // (the counters of the two passes left out of the live line)
        const std::uint64_t s0 = ht_draws_, s1 = ht_elig_, s2 = ht_trim_, s3 = ht_skip_, s4 = ht_nobox_;
        const double s5 = ht_before_, s6 = ht_after_;
        std::vector<std::uint8_t> on, off;
        ht_ftrim_ = ht_fskip_ = 0;
        const bool a = draw_offscreen(kW, kH, fp, items, on);
        const std::uint32_t trimmed = ht_ftrim_, skipped = ht_fskip_;
        hudtrim_off_ = true;
        const bool b = draw_offscreen(kW, kH, fp, items, off);
        hudtrim_off_ = false;
        ht_draws_ = s0; ht_elig_ = s1; ht_trim_ = s2; ht_skip_ = s3; ht_nobox_ = s4; ht_before_ = s5; ht_after_ = s6;
        std::size_t differ = 0;
        for (std::size_t i = 0; a && b && i < on.size() && i < off.size(); ++i) differ += on[i] != off[i];
        const bool bad = !(a && b) || differ || on.size() != off.size();
        ++ht_vchecks_;
        if (bad && (a && b)) { ++ht_vbad_; hudtrim_dead_ = true; }
        std::printf("[b3gfx] HUDTRIM verify (B3VITA_GPU_HUDTRIM_VERIFY %d) frame %llu: %s (%zu bytes differ; %u draws trimmed, %u skipped); "
                    "%llu checks, %llu bad%s\n", hudtrim_verify_, (unsigned long long)frames_, !(a && b) ? "NOT CHECKED" : differ ? "DIFFER" : "identical",
                    differ, unsigned(trimmed), unsigned(skipped), (unsigned long long)ht_vchecks_, (unsigned long long)ht_vbad_,
                    hudtrim_dead_ ? " (HUDTRIM off for the run)" : "");
        std::fflush(stdout);
    }
