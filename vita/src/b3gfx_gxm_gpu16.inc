    // ==== The car env pass per vertex and the blurred frame's one 3D scene ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: car_var_key, warm_allowed / compile_variant (the CF_VENV / CV_VENV
    // variants), car_select_fresh (cvenv_pick), car_vals_v (to_sun in deform.yzw), draw_frame (cvenv_verify; bo_want / bo_go /
    // bo_draw), scene_pass mode 3 (bo_ring), the 300-frame lines (gpu16_line); play4's zb_chain, carpal's cs_same.
    // (1) B3VITA_GPU_CARVENV=1: the env pass's sky coordinates per vertex, as the PS2's car VU1 program computes env-map UVs.
    // A car part with an env pass takes the CF_VENV twin of its variant (key + kCarVenv) with the CV_VENV vertex twin (key
    // kVenvCarV + 1 no gloss | 2 no zones | 4 VFOG): car_v.cg computes u = atan2(z, x) / 2 pi in two forms ([0, 1) and
    // (-0.5, 0.5]), the dome row v and the sun term; car_f.cg fetches at the interpolated (u, v), choosing the continuous u
    // form. Not byte-exact (linear interpolation across each triangle, as the PS2); not with the car palette or CARUB.
    // B3VITA_GPU_CARVENV_VERIFY=<n> (default 1) reports the difference; B3VITA_GPU_CARVENV_MAXD=<m> turns it off past m
    // unless B3VITA_GPU_CARVENV_KEEP=1.
    static constexpr int kCarVenv = 0x200000;   // + a car_f variant's key (car_var_key): CF_VENV
    static constexpr int kVenvCarV = 0x4600;    // + 1 no gloss outputs | 2 no zones | 4 VFOG: car_v.cg CV_VENV
    static bool venv_vkey(int k) { return k >= kVenvCarV && k < kVenvCarV + 8; }
    const bool cvenv_env_ = hv_env_i("B3VITA_GPU_CARVENV", 1) == 1;   // default 1; =0 off
    const int cvenv_verify_n_ = std::max(0, hv_env_i("B3VITA_GPU_CARVENV_VERIFY", 1));
    const int cvenv_maxd_ = std::max(0, hv_env_i("B3VITA_GPU_CARVENV_MAXD", 0));
    const bool cvenv_keep_ = hv_env_i("B3VITA_GPU_CARVENV_KEEP", 0) == 1;
    bool cvenv_force_off_ = false, cvenv_dead_ = false, cvenv_refused_ = false;
    int cvenv_vstate_ = 0;
    std::uint64_t cvenv_n_ = 0, cvenv_plain_n_ = 0, cvenv_used_ = 0, cvenv_checks_ = 0, cvenv_bad_ = 0;
    int cvenv_big_ = 0;
    bool cvenv_on() const { return cvenv_env_ && !cvenv_force_off_ && !cvenv_dead_ && !cvenv_refused_ && carub_ == 0 && !cp_live(); }
    // car_select_fresh: the VENV twins for a part with an env pass (envk != 0); nullptr: not now
    Variant* cvenv_pick(const FrameParams&, int ck, bool enh, bool hza, bool var_fog, int zones, Variant*& vv, Variant*& cvf, CarSel& s) {
        const bool vf = var_fog && vfog_live() && !vfog_car_off_;
        if (var_fog && !vf && !fog_tab_) return nullptr;
        const int vk = (enh ? 0 : 1) | (zones <= 0 ? 2 : 0) | (vf ? 4 : 0);
        Variant* v = variant(true, kVenvCarV + vk);
        Variant* vs = v && (sh_bits_ & 2) && sh_on(2) && !hza ? variant(true, kSkyNdV + vk) : nullptr;   // SHCUT SKYND's vertex twin
        sh_sky_ok_ = vs != nullptr;
        Variant* f = v ? hv_car(kCarVarF + (ck | kCarVenv | (vf ? kCarVfog : 0) | (hza ? kCarHza : 0))) : nullptr;
        sh_sky_ok_ = false;
        if (!f) {
            ++cvenv_plain_n_;
            return nullptr;
        }
        if (vs && (sh_last_add_ & kCarSkyNd)) {   // (sh_car took the CF_SKYND twin: its vertex twin)
            v = vs;
            s.skynd = true;
        }
        vv = v;
        if (vf) {
            cvf = v;   // (the VFOG uniform written, no fog table bound: as a VFOG twin)
            s.cnt |= kCcVfog;
        }
        s.hza = hza;
        s.venv = true;
        ++cvenv_n_;
        ++cvenv_used_;
        return f;
    }
    void cvenv_refuse() {
        cvenv_refused_ = true;
        ++cs_epoch_;
        std::printf("[b3gfx] GPU-16 CARVENV: a car_f CF_VENV variant with its car_v CV_VENV twin refused by the patcher: off for the run\n");
        std::fflush(stdout);
    }
    // draw_frame, before the live scenes (as hv_verify)
    void cvenv_verify(const FrameParams& fp, const Items& items) {
        if (!cvenv_env_ || cvenv_verify_n_ <= 0 || cvenv_dead_ || cvenv_refused_ || !cvenv_used_) return;
        if (cvenv_vstate_ == 1 && (cvenv_verify_n_ <= 1 || frames_ % std::uint64_t(cvenv_verify_n_) != 0)) return;
        const std::uint64_t keep_n = cvenv_n_, keep_p = cvenv_plain_n_, keep_u = cvenv_used_;
        std::vector<std::uint8_t> s0, s1;
        cvenv_force_off_ = true;
        ++cs_epoch_;
        const bool a = draw_offscreen(kW, kH, fp, items, s0);
        cvenv_force_off_ = false;
        ++cs_epoch_;
        const std::uint64_t n0 = cvenv_n_;
        const bool b = draw_offscreen(kW, kH, fp, items, s1);
        ++cs_epoch_;
        const std::uint64_t used = cvenv_n_ - n0;
        cvenv_n_ = keep_n;
        cvenv_plain_n_ = keep_p;
        cvenv_used_ = keep_u;
        const bool ok = a && b && s0.size() == s1.size() && !s0.empty();
        if (ok && used == 0) return;   // (no part through it in this frame: a later one)
        cvenv_vstate_ = 1;
        ++cvenv_checks_;
        std::size_t differ = 0, px = 0, over8 = 0, over32 = 0;
        int maxd = 0;
        double sum = 0.0;
        for (std::size_t i = 0; ok && i + 3 < s0.size(); i += 4) {
            bool p = false;
            for (int ch = 0; ch < 4; ++ch) {
                const int d = std::abs(int(s0[i + ch]) - int(s1[i + ch]));
                if (!d) continue;
                ++differ;
                sum += d;
                maxd = std::max(maxd, d);
                over8 += d > 8;
                over32 += d > 32;
                p = true;
            }
            px += p;
        }
        cvenv_big_ = std::max(cvenv_big_, maxd);
        const bool bad = !ok || (cvenv_maxd_ > 0 && maxd > cvenv_maxd_);
        cvenv_bad_ += bad;
        const bool off = bad && !cvenv_keep_;
        if (off) {
            cvenv_dead_ = true;
            ++cs_epoch_;
        }
        std::printf("[b3gfx] GPU-16 CARVENV check (B3VITA_GPU_CARVENV_VERIFY %d) frame %llu: %llu car parts through it: %s (%zu bytes differ, %zu "
                    "pixels, max %d, mean over the differing bytes %.2f, bytes > 8: %zu, > 32: %zu; bound %d%s)%s\n",
                    cvenv_verify_n_, (unsigned long long)frames_, (unsigned long long)used, !ok ? "NOT CHECKED" : differ ? "differ (per vertex)" : "identical",
                    differ, px, maxd, differ ? sum / double(differ) : 0.0, over8, over32, cvenv_maxd_, cvenv_maxd_ ? "" : ": report only",
                    off ? ": off for the run" : bad ? " (B3VITA_GPU_CARVENV_KEEP 1: kept)" : "");
        std::fflush(stdout);
    }

    // (2) B3VITA_GPU_BLURONE=1: a blurred 960 frame without the 3D's store / reload / copy. The game blurs the current frame's
    // 3D, so BLURONE draws the 3D straight into the display buffer, runs the blur chain from it, and the second scene continues
    // on the display buffer (tiles loaded) with the composite blended only over the 32 x 32 blocks where its alpha can be
    // non-zero (radial: the mask's footprint; directional: every block). Outside those blocks the pixels are the 3D's (exact).
    // The mask's texels are read back once per mask texture by a 1:1 point copy. Only on the full-size merged 60 path (no O5,
    // no FRAMEUB, not kept for the reprojection). B3VITA_GPU_BLURONE_VERIFY=<n> (default 1) compares with the normal blurred
    // frame; any byte outside the ring, or inside past B3VITA_GPU_BLURONE_MAXD (2), turns it off unless _KEEP=1.
    const int bo_env_ = hv_env_i("B3VITA_GPU_BLURONE", 0);
    const int bo_verify_n_ = std::max(0, hv_env_i("B3VITA_GPU_BLURONE_VERIFY", 1));
    const int bo_maxd_ = std::max(0, hv_env_i("B3VITA_GPU_BLURONE_MAXD", 2));
    const bool bo_keep_ = hv_env_i("B3VITA_GPU_BLURONE_KEEP", 0) == 1;
    static constexpr int kBoBs = 32, kBoBx = kW / kBoBs, kBoBy = kH / kBoBs, kBoBlocks = kBoBx * kBoBy, kBoRing = 6;   // 30 x 17
    int bo_state_ = 0;   // 0 not checked yet, 1 checked, 2 off
    bool bo_scene_ = false;   // scene_pass mode 3: bo_ring in place of the clear
    const SceGxmTexture* zb_src_ = nullptr;   // zb_chain's source (nullptr: low_.tex)
    SceGxmTexture bo_disp_tex_[kMaxBufs] = {};
    bool bo_disp_made_[kMaxBufs] = {};
    Corner* bo_grid_ = nullptr;
    std::uint16_t* bo_idx_[kBoRing] = {};
    unsigned bo_nidx_ = 0;
    const std::uint16_t* bo_cur_idx_ = nullptr;
    std::uint8_t bo_sel_[kBoBlocks] = {};
    int bo_nsel_ = 0;
    bool bo_all_ = false;
    TextureId bo_mask_id_ = kNone;
    std::uint32_t bo_mask_ver_ = 0;
    int bo_mw_ = 0, bo_mh_ = 0, bo_mdil_ = 0;
    bool bo_mask_ok_ = false, bo_mwrap_u_ = false, bo_mwrap_v_ = false;
    std::vector<int> bo_sat_;   // (mw + 1) x (mh + 1) summed counts of texels with alpha > 0
    std::uint64_t bo_frames_ = 0, bo_blurred_ = 0, bo_blocks_ = 0, bo_radial_ = 0, bo_mask_reads_ = 0, bo_checks_ = 0, bo_bad_ = 0;

    // draw_frame, the blurred frame (zbf) on the full-size path: may it go as BLURONE?
    bool bo_want(bool zbf, bool merged, int rk) {
        if (!zbf) return false;
        ++bo_blurred_;
        return bo_env_ == 1 && bo_state_ != 2 && merged && rk == 0 && full3d_ && low_.rt == rt_ && !o5_on() && ub_mode_ == 0 && fast_ && zb_ok_ &&
               zb_.on && copy_f_.prog;
    }
    bool bo_go(const FrameParams& fp, const Items& items) {
        if (bo_state_ == 0 || (bo_verify_n_ > 1 && bo_blurred_ % std::uint64_t(bo_verify_n_) == 0)) bo_verify(fp, items);
        return bo_state_ == 1;
    }
    const SceGxmTexture& bo_disp(int i) {
        if (!bo_disp_made_[i]) {
            sceGxmTextureInitLinearStrided(&bo_disp_tex_[i], disp_[i].base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, kW, kH, 4u * kStride);
            sceGxmTextureSetMinFilter(&bo_disp_tex_[i], SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(&bo_disp_tex_[i], SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetUAddrMode(&bo_disp_tex_[i], SCE_GXM_TEXTURE_ADDR_CLAMP);
            sceGxmTextureSetVAddrMode(&bo_disp_tex_[i], SCE_GXM_TEXTURE_ADDR_CLAMP);
            bo_disp_made_[i] = true;
        }
        return bo_disp_tex_[i];
    }
    void bo_draw(const FrameParams& fp, const Items& items) {
        scene_pass(rt_, &disp_surf_[back_], &ds_, kW, kH, fp, items, 1, nullptr, sync_[back_]);   // the 3D into the display buffer
        zb_src_ = &bo_disp(back_);
        zb_chain();   // (the blur chain, shots and lines, from the display buffer's 3D)
        zb_src_ = nullptr;
        cur_w_ = kW;
        cur_h_ = kH;
        bo_select();
        {
            B3PERF_SCOPE(kCmdPresent);
            b3perf::count(b3perf::kPasses);
            bo_scene_ = true;
            scene_pass(rt_, &disp_surf_[back_], &ds_, kW, kH, fp, items, 3, nullptr, sync_[back_], fp.present_scale);
            bo_scene_ = false;
        }
        sceGxmPadHeartbeat(&disp_surf_[back_], sync_[back_]);
        zb_draw_ = false;
        zb_folded_ = false;
        ++merged_frames_;
        ++bo_frames_;
        bo_blocks_ += unsigned(bo_nsel_);
        bo_radial_ += zb_.radial;
    }
    // the mask's texels (alpha > 0) read back: a 1:1 point copy into a target of its size
    bool bo_mask_read(TextureId id) {
        bo_mask_id_ = id;
        bo_mask_ver_ = id < textures_.size() ? textures_[id].pre_ver : 0;
        bo_mask_ok_ = false;
        if (id >= textures_.size()) return false;
        const Tex& t = textures_[id];
        const int w = t.w, h = t.h;
        if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return false;
        Off* o = offscreen_target(w, h);
        if (!o) return false;
        ++bo_mask_reads_;
        SceGxmTexture pt = t.t;
        sceGxmTextureSetMinFilter(&pt, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&pt, SCE_GXM_TEXTURE_FILTER_POINT);
        const bool lp = live_pass_;
        live_pass_ = false;
        std::memset(o->out.base, 0x5A, std::size_t(o->stride) * std::size_t(h) * 4);
        sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->out_surf, nullptr);
        state_forget();
        cur_w_ = w;
        cur_h_ = h;
        set_full_viewport();
        const float one[4] = {1, 0, 0, 0};
        fullscreen(copy_f_, BlendKey{}, "scale", one, &pt, false);
        sceGxmEndScene(ctx_, nullptr, nullptr);
        sceGxmFinish(ctx_);
        live_pass_ = lp;
        cur_w_ = kW;
        cur_h_ = kH;
        bo_mw_ = w;
        bo_mh_ = h;
        bo_sat_.assign(std::size_t(w + 1) * std::size_t(h + 1), 0);
        const std::uint8_t* p = static_cast<const std::uint8_t*>(o->out.base);
        int nz = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const int a = p[(std::size_t(y) * o->stride + std::size_t(x)) * 4 + 3] != 0;
                nz += a;
                bo_sat_[std::size_t(y + 1) * (w + 1) + (x + 1)] =
                    a + bo_sat_[std::size_t(y) * (w + 1) + (x + 1)] + bo_sat_[std::size_t(y + 1) * (w + 1) + x] - bo_sat_[std::size_t(y) * (w + 1) + x];
            }
        const int mips = int(sceGxmTextureGetMipmapCount(&t.t));
        bo_mdil_ = mips > 1 ? std::min(1 << std::min(mips - 1, 3), 8) : 0;
        auto wraps = [](SceGxmTextureAddrMode m) { return m == SCE_GXM_TEXTURE_ADDR_REPEAT || m == SCE_GXM_TEXTURE_ADDR_MIRROR; };
        bo_mwrap_u_ = !zb_mask_clamp_ && wraps(sceGxmTextureGetUAddrMode(&t.t));   // (mode 0 reads it clamped)
        bo_mwrap_v_ = !zb_mask_clamp_ && wraps(sceGxmTextureGetVAddrMode(&t.t));
        bo_mask_ok_ = true;
        std::printf("[b3gfx] GPU-16 BLURONE: the radial mask (texture %u, %dx%d, %d mips, U %s, V %s) read back: %d of %d texels with alpha > 0\n",
                    unsigned(id), w, h, mips, bo_mwrap_u_ ? "wraps" : "clamps", bo_mwrap_v_ ? "wraps" : "clamps", nz, w * h);
        std::fflush(stdout);
        return true;
    }
    bool bo_mask_any(double a0, double a1, double b0, double b1) const {   // mask coordinates [a0, a1] x [b0, b1]
        auto span = [](double c0, double c1, int n, int dil, bool wrap, int& i0, int& i1) {
            i0 = int(std::floor(c0 * n - 0.5)) - dil;
            i1 = int(std::floor(c1 * n - 0.5)) + 1 + dil;
            if (wrap && (i0 < 0 || i1 > n - 1)) { i0 = 0; i1 = n - 1; }
            i0 = std::clamp(i0, 0, n - 1);
            i1 = std::clamp(i1, 0, n - 1);
        };
        int x0, x1, y0, y1;
        span(a0, a1, bo_mw_, bo_mdil_, bo_mwrap_u_, x0, x1);
        span(b0, b1, bo_mh_, bo_mdil_, bo_mwrap_v_, y0, y1);
        const int W = bo_mw_ + 1;
        const int s = bo_sat_[std::size_t(y1 + 1) * W + (x1 + 1)] - bo_sat_[std::size_t(y0) * W + (x1 + 1)] - bo_sat_[std::size_t(y1 + 1) * W + x0] +
                      bo_sat_[std::size_t(y0) * W + x0];
        return s > 0;
    }
    // the blocks the composite may change (before the ring scene; between scenes: a mask read-back is its own scene)
    void bo_select() {
        bo_all_ = true;
        bo_nsel_ = kBoBlocks;
        const double rx = zb_.radius[0], ry = zb_.radius[1];
        if (zb_.radial && rx > 1e-5 && ry > 1e-5 && zb_.mask < textures_.size()) {
            if (zb_.mask != bo_mask_id_ || textures_[zb_.mask].pre_ver != bo_mask_ver_) bo_mask_read(zb_.mask);
            if (bo_mask_ok_) bo_all_ = false;
        }
        if (!bo_grid_) {   // the blocks' corners (fixed) and a ring of index lists
            bo_grid_ = static_cast<Corner*>(pool_fixed(unsigned(sizeof(Corner) * (kBoBx + 1) * (kBoBy + 1))));
            for (int k = 0; k < kBoRing; ++k) bo_idx_[k] = static_cast<std::uint16_t*>(pool_fixed(unsigned(2 * 6 * kBoBlocks)));
            if (bo_grid_)
                for (int j = 0; j <= kBoBy; ++j)
                    for (int i = 0; i <= kBoBx; ++i) bo_grid_[j * (kBoBx + 1) + i] = {float(i * kBoBs) / float(kW), float(j * kBoBs) / float(kH)};
        }
        std::uint16_t* idx = bo_idx_[frames_ % kBoRing];
        if (!bo_grid_ || !idx) bo_all_ = true;
        if (bo_all_) {
            std::memset(bo_sel_, 1, sizeof bo_sel_);
            bo_cur_idx_ = nullptr;
            return;
        }
        const double m = double(zb_div_ * kW) / double(std::max(zb_w_, 1)) + 2.0;   // one blur-buffer texel + 2 px
        const double cx = zb_.centre[0], cy = zb_.centre[1];
        bo_nsel_ = 0;
        unsigned n = 0;
        for (int by = 0; by < kBoBy; ++by)
            for (int bx = 0; bx < kBoBx; ++bx) {
                const double x0 = (bx * kBoBs - m) / kW - cx, x1 = ((bx + 1) * kBoBs + m) / kW - cx;
                const double y0 = (by * kBoBs - m) / kH - cy, y1 = ((by + 1) * kBoBs + m) / kH - cy;
                const double ua = (x0 <= 0 && x1 >= 0) ? 0.0 : std::min(std::fabs(x0), std::fabs(x1)), ub = std::max(std::fabs(x0), std::fabs(x1));
                double va = 1e30, vb = -1e30;   // blur_f mode 0: vv = d.y > 0 ? d.y / ry : (flip ? -d.y / ry : 0)
                if (y1 > 0) { va = std::min(va, std::max(y0, 0.0) / ry); vb = std::max(vb, y1 / ry); }
                if (y0 <= 0) {
                    if (zb_.flip) { va = std::min(va, std::max(-y1, 0.0) / ry); vb = std::max(vb, -y0 / ry); }
                    else { va = std::min(va, 0.0); vb = std::max(vb, 0.0); }
                }
                const bool on = bo_mask_any(ua / rx, ub / rx, va, vb);
                bo_sel_[by * kBoBx + bx] = on;
                if (!on) continue;
                ++bo_nsel_;
                const std::uint16_t c0 = std::uint16_t(by * (kBoBx + 1) + bx), c1 = std::uint16_t(c0 + 1), c2 = std::uint16_t(c0 + kBoBx + 1),
                                    c3 = std::uint16_t(c2 + 1);
                idx[n++] = c0; idx[n++] = c1; idx[n++] = c2;
                idx[n++] = c1; idx[n++] = c3; idx[n++] = c2;
            }
        bo_nidx_ = n;
        bo_cur_idx_ = idx;
    }
    // scene_pass mode 3 under BLURONE (in place of the clear): the composite over the drawn blocks (zb_composite's
    // program, blend and uniforms)
    void bo_ring() {
        if (!zb_draw_) return;
        if (bo_all_ || !bo_cur_idx_) {
            zb_pass(2, -1, &zb_tex_[1], zb_blend());
            return;
        }
        if (!bo_nidx_) return;
        Prog& p = zb_split_ ? blur2_f_ : blur_f_;
        SceGxmFragmentProgram* f = fragment_program(p, fsq_v_, zb_blend());
        if (!f) return;
        const float a[4] = {2.0f, zb_.amount, zb_.colour, zb_.flip ? 1.0f : 0.0f};
        const float b[4] = {zb_.centre[0], zb_.centre[1], zb_.radius[0], zb_.radius[1]};
        const float c[4] = {0, 0, zb_.gain, zb_.radial ? 1.0f : 0.0f};
        set_vp(fsq_vp_);
        set_fp(f);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        bind_tex(p, "src", zb_tex_[1]);
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;
        set(fb, p, "a", a, 4);
        set(fb, p, "b", b, 4);
        set(fb, p, "c", c, 4);
        set_stream(bo_grid_);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, bo_cur_idx_, bo_nidx_);
    }
    // the check (see above): before the live scenes, after zb_frame
    void bo_verify(const FrameParams& fp, const Items& items) {
        if (bo_verify_n_ == 0) {   // (no check asked: on unchecked)
            if (bo_state_ == 0) bo_state_ = 1;
            return;
        }
        Off* o = offscreen_target(kW, kH);
        if (!o) {
            if (bo_state_ == 0) {
                bo_state_ = 2;
                std::printf("[b3gfx] GPU-16 BLURONE check frame %llu: NOT CHECKED (no offscreen target): off\n", (unsigned long long)frames_);
                std::fflush(stdout);
            }
            return;
        }
        const int w = kW, h = kH;
        const std::size_t bytes = std::size_t(o->stride) * std::size_t(h) * 4;
        auto read = [&](std::vector<std::uint8_t>& out) {
            sceGxmFinish(ctx_);
            out.resize(std::size_t(w) * h * 4);
            const std::uint8_t* src = static_cast<const std::uint8_t*>(o->out.base);
            for (int y = 0; y < h; ++y) std::memcpy(out.data() + std::size_t(y) * w * 4, src + std::size_t(y) * o->stride * 4, std::size_t(w) * 4);
        };
        const bool lp = live_pass_;
        live_pass_ = false;
        const std::uint64_t sc0 = zb_scenes_;
        std::vector<std::uint8_t> ref, got;
        // The normal blurred frame: the 3D into the GS frame (low_), this run's chain from it, mode 3 with the copy / fold
        std::memset(o->out.base, 0x5A, bytes);
        scene_pass(low_.rt, &low_.surf, &low_.ds, w, h, fp, items, 1);
        SceGxmTexture src = low_.tex;
        sceGxmTextureSetMinFilter(&src, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&src, SCE_GXM_TEXTURE_FILTER_LINEAR);
        zb_chain_draw(src, false);
        zb_draw_ = true;
        scene_pass(o->rt, &o->out_surf, &low_.ds, w, h, fp, items, 3, &low_.tex, nullptr, fp.present_scale);
        zb_draw_ = false;
        zb_folded_ = false;
        read(ref);
        // BLURONE: the 3D into the target, the chain from it, mode 3 continuing on it with the ring
        std::memset(o->out.base, 0xA5, bytes);   // (a scene that loaded nothing cannot match)
        scene_pass(o->rt, &o->out_surf, &low_.ds, w, h, fp, items, 1);
        SceGxmTexture ot;
        sceGxmTextureInitLinearStrided(&ot, o->out.base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, unsigned(w), unsigned(h), 4u * o->stride);
        sceGxmTextureSetMinFilter(&ot, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&ot, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetUAddrMode(&ot, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&ot, SCE_GXM_TEXTURE_ADDR_CLAMP);
        zb_chain_draw(ot, false);
        zb_draw_ = true;
        cur_w_ = kW;
        cur_h_ = kH;
        bo_select();
        bo_scene_ = true;
        scene_pass(o->rt, &o->out_surf, &low_.ds, w, h, fp, items, 3, nullptr, nullptr, fp.present_scale);
        bo_scene_ = false;
        zb_draw_ = false;
        read(got);
        pre_offscreen_done();
        zb_scenes_ = sc0;   // (the check's own scenes not counted)
        live_pass_ = lp;
        cur_w_ = kW;
        cur_h_ = kH;
        std::size_t out_n = 0, in_n = 0, all_n = 0;
        int in_max = 0, all_max = 0;
        double in_sum = 0, all_sum = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const bool ring = bo_sel_[std::min(y / kBoBs, kBoBy - 1) * kBoBx + std::min(x / kBoBs, kBoBx - 1)] != 0;
                for (int ch = 0; ch < 4; ++ch) {
                    const std::size_t i = (std::size_t(y) * w + x) * 4 + ch;
                    const int d = std::abs(int(ref[i]) - int(got[i]));
                    if (!d) continue;
                    ++all_n;
                    all_sum += d;
                    all_max = std::max(all_max, d);
                    if (ring) { ++in_n; in_sum += d; in_max = std::max(in_max, d); }
                    else ++out_n;
                }
            }
        ++bo_checks_;
        const bool bad = out_n > 0 || in_max > bo_maxd_;
        bo_bad_ += bad;
        const bool off = bad && !bo_keep_;
        if (off) bo_state_ = 2;
        else if (bo_state_ == 0) bo_state_ = 1;
        std::printf("[b3gfx] GPU-16 BLURONE check (B3VITA_GPU_BLURONE_VERIFY %d) frame %llu (%s, amount %.3f, FOLD %d, SPLIT %d): ring %d of %d blocks%s; "
                    "outside the ring %zu bytes differ; inside %zu bytes differ (max %d, mean over them %.2f); whole %zu bytes (max %d, mean abs %.5f); "
                    "bound %d: %s%s\n",
                    bo_verify_n_, (unsigned long long)frames_, zb_.radial ? "radial" : "directional", double(zb_.amount), int(zb_fold_), int(zb_split_),
                    bo_nsel_, kBoBlocks, bo_all_ ? " (every block)" : "", out_n, in_n, in_max, in_n ? in_sum / double(in_n) : 0.0, all_n, all_max,
                    all_sum / double(std::size_t(w) * h * 4), bo_maxd_, bad ? "DIFFERS" : out_n + in_n ? "equal (to the bound)" : "identical",
                    off ? ": off for the run" : bad ? " (B3VITA_GPU_BLURONE_KEEP 1: kept)" : "");
        std::fflush(stdout);
    }
    void gpu16_line() {   // every 300 frames
        if (cvenv_env_) {
            std::printf("[b3gfx] GPU-16 CARVENV (B3VITA_GPU_CARVENV 1%s%s): car parts through it %.1f a frame (selections; plain while not ready %.1f "
                        "a frame); checks %llu (%llu past the bound %d, largest step %d)\n",
                        cvenv_dead_ ? ", OFF for the run" : "", cvenv_refused_ ? ", refused" : "", double(cvenv_n_) / 300.0, double(cvenv_plain_n_) / 300.0,
                        (unsigned long long)cvenv_checks_, (unsigned long long)cvenv_bad_, cvenv_maxd_, cvenv_big_);
            cvenv_n_ = cvenv_plain_n_ = 0;
        }
        if (bo_env_ == 1 && bo_blurred_) {
            const double f = double(std::max<std::uint64_t>(bo_frames_, 1));
            std::printf("[b3gfx] GPU-16 BLURONE (B3VITA_GPU_BLURONE 1%s): %llu of %llu blurred frames as the 3D into the display buffer + the ring "
                        "scene (%llu radial); ring blocks mean %.1f of %d (%.2f screens); mask reads %llu; checks %llu (%llu differed)\n",
                        bo_state_ == 2 ? ", OFF for the run" : "", (unsigned long long)bo_frames_, (unsigned long long)bo_blurred_,
                        (unsigned long long)bo_radial_, double(bo_blocks_) / f, kBoBlocks, double(bo_blocks_) / f / kBoBlocks,
                        (unsigned long long)bo_mask_reads_, (unsigned long long)bo_checks_, (unsigned long long)bo_bad_);
            bo_frames_ = bo_blurred_ = bo_blocks_ = bo_radial_ = 0;
        }
    }
