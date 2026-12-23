    // ==== The full-screen specular: a census and a depth-tested form ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: scene_pass phase 2 (cen_stop_; sd_spec_z), fullscreen (its depth
    // parameter), draw_frame_items (dtrg_frame), the 300-frame lines (sd_line). Every switch default 0.
    // B3VITA_GPU_SPEC_CENSUS=<n> (a measurement): every n-th 3D frame, before the live scenes, phases 0 and 1 drawn offscreen
    //   at 960 x 544 with a force-stored linear depth, then read back: pixels with depth 0 (no draw wrote depth) and among
    //   them destination alpha 0. The depth block and target are given back after each census.
    // B3VITA_GPU_SPEC_DEPTH=1: the specular drawn as a z = 0 quad with DEPTH_FUNC_LESS and no depth write, so it is rejected
    //   before shading where only the sky / nothing was drawn. Exact only where those pixels have Ad = 0.
    //   B3VITA_GPU_SPEC_DEPTH_VERIFY=<n> (as B3VITA_GPU_FULLONE_VERIFY): the switch stays off until the first check (the
    //   frame offscreen with the test off and on, picture and GS frame alpha compared) is identical; any difference turns it
    //   off. The live MSAA frame tests per sample; the 1x check samples pixel centres only.

    // ---- 0c: the census ----
    const int cen_n_ = [] { const char* e = std::getenv("B3VITA_GPU_SPEC_CENSUS"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    bool cen_stop_ = false;           // scene_pass: the census pass ends at phase 2 (phases 0 and 1 drawn)
    bool cen_said_ = false;           // the MSAA note, once
    Block cen_depth_{};               // the census's linear DF32 depth (made per census, given back after it)
    SceGxmDepthStencilSurface cen_ds_{};
    unsigned cen_dstride_ = 0;
    std::uint64_t cen_runs_ = 0;
    double cen_sum_ = 0, cen_lo_ = 101, cen_hi_ = -1;
    // the kW x kH offscreen target already there (another check's, kept): not given back after a census / a check
    bool dtrg_had_off() const {
        for (const auto& o : offs_)
            if (o->w == kW && o->h == kH) return true;
        return false;
    }
    void cen_free() {
        if (cen_depth_.uid >= 0) gpu_free(cen_depth_);
        cen_depth_ = Block{};
    }
    void cen_frame(const FrameParams& fp, const Items& items) {
        if (cen_n_ <= 0 || fp.reproj.kind == 2) return;
        if (frames_ % std::uint64_t(cen_n_) != std::uint64_t(cen_n_ / 2)) return;
        bool any3d = false;
        for (const DrawItem& it : items)
            if (!it.overlay) {
                any3d = true;
                break;
            }
        if (!any3d) return;   // (a 2D-only frame: nothing to count)
        const unsigned long long fr = (unsigned long long)frames_, vb = (unsigned long long)b3vita_vblank();
        auto fail = [&](const char* why) {
            std::printf("[b3gfx] DT-RG 0c spec census (B3VITA_GPU_SPEC_CENSUS %d) frame %llu VBlank %llu: NOT DONE (%s)\n", cen_n_, fr, vb, why);
            std::fflush(stdout);
        };
        if (!cen_said_) {
            cen_said_ = true;
            std::printf("[b3gfx] DT-RG 0c spec census (B3VITA_GPU_SPEC_CENSUS %d): offscreen at %dx%d 1x, phases 0-1, linear DF32 depth read "
                        "back%s\n",
                        cen_n_, kW, kH, ms_env_ > 0 ? "; the live frame is multisampled (B3VITA_MSAA): its samples are not counted, the "
                                                      "shares are the 1x frame's pixels" : "");
        }
        upq_run();
        const bool had = dtrg_had_off();
        Off* o = offscreen_target(kW, kH);
        if (!o || !o->scene.base) return fail("no offscreen target");
        const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        cen_dstride_ = align_up(unsigned(kW), 32u);
        const unsigned drows = align_up(unsigned(kH), 32u);
        {
            GpuTag gt_mem1_cen(kGpuTagOffscreen);   // the census's tag
            if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4u * cen_dstride_ * drows, RW, cen_depth_)) {
                cen_depth_ = Block{};
                if (!had) release_offscreen(kW, kH);
                return fail("no memory for the linear depth");
            }
        }
        if (sceGxmDepthStencilSurfaceInit(&cen_ds_, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR, cen_dstride_,
                                          cen_depth_.base, nullptr) < 0) {
            cen_free();
            if (!had) release_offscreen(kW, kH);
            return fail("the linear depth surface refused");
        }
        sceGxmDepthStencilSurfaceSetBackgroundDepth(&cen_ds_, 0.0f);
        sceGxmDepthStencilSurfaceSetForceStoreMode(&cen_ds_, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
        const bool lp = live_pass_;
        live_pass_ = false;
        cen_stop_ = true;
        scene_pass(o->rt, &o->scene_surf, &cen_ds_, kW, kH, fp, items);
        cen_stop_ = false;
        live_pass_ = lp;
        sceGxmFinish(ctx_);
        pre_offscreen_done();
        cur_w_ = kW;
        cur_h_ = kH;
        std::uint64_t d0 = 0, d0a0 = 0, a0 = 0;
        const float* dz = static_cast<const float*>(cen_depth_.base);
        const std::uint8_t* col = static_cast<const std::uint8_t*>(o->scene.base);
        for (int y = 0; y < kH; ++y) {
            const float* dr = dz + std::size_t(y) * cen_dstride_;
            const std::uint8_t* cr = col + std::size_t(y) * o->stride * 4;
            for (int x = 0; x < kW; ++x) {
                const bool az = cr[std::size_t(x) * 4 + 3] == 0;   // A8B8G8R8: the alpha byte last
                a0 += az;
                if (dr[x] == 0.0f) {   // (+0 and -0: the clear)
                    ++d0;
                    d0a0 += az;
                }
            }
        }
        cen_free();
        if (!had) release_offscreen(kW, kH);   // the census's own target back (not with the stencil; another check's kept)
        const double px = double(kW) * double(kH), sh = 100.0 * double(d0) / px;
        ++cen_runs_;
        cen_sum_ += sh;
        cen_lo_ = std::min(cen_lo_, sh);
        cen_hi_ = std::max(cen_hi_, sh);
        const bool spec = fp.specular[0] > 0 || fp.specular[1] > 0 || fp.specular[2] > 0;
        std::printf("[b3gfx] DT-RG 0c spec census (B3VITA_GPU_SPEC_CENSUS %d) frame %llu VBlank %llu: %dx%d 1x offscreen, phases 0-1: depth 0 "
                    "%llu px (%.2f%%), of them Ad 0 %llu (%.2f%% of depth 0), Ad not 0 %llu; Ad 0 anywhere %llu (%.2f%%); specular "
                    "%.4f,%.4f,%.4f (%s); run: %llu censuses, depth 0 avg %.2f%%, min %.2f%%, max %.2f%%\n",
                    cen_n_, fr, vb, kW, kH, (unsigned long long)d0, sh, (unsigned long long)d0a0, d0 ? 100.0 * double(d0a0) / double(d0) : 0.0,
                    (unsigned long long)(d0 - d0a0), (unsigned long long)a0, 100.0 * double(a0) / px, fp.specular[0], fp.specular[1],
                    fp.specular[2], spec ? "drawn" : "none", (unsigned long long)cen_runs_, cen_sum_ / double(cen_runs_), cen_lo_, cen_hi_);
        std::fflush(stdout);
    }

    // ---- the specular's depth test ----
    const bool sd_on_ = [] { const char* e = std::getenv("B3VITA_GPU_SPEC_DEPTH"); return e && *e == '1'; }();
    const int sd_verify_ = [] { const char* e = std::getenv("B3VITA_GPU_SPEC_DEPTH_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    int sd_state_ = 0;    // 0 pending (VERIFY > 0: off until the first check), 1 on, 2 off for the run
    int sd_force_ = 0;    // the check's passes: 1 forced off (the reference), 2 forced on
    int sd_tries_ = 0;    // checks that could not draw (3: off for the run)
    std::uint64_t sd_all_ = 0, sd_n_ = 0, sd_seen_ = 0, sd_checks_ = 0, sd_bad_ = 0, sd_bad_frame_ = 0;
    std::uint64_t sd_last_[2] = {};
    // scene_pass phase 2 (called only when the pass is drawn): the specular quad depth-tested? (fullscreen's depth)
    bool sd_spec_z() {
        if (!sd_on_) return false;
        const bool z = sd_force_ ? sd_force_ == 2 : (sd_state_ == 1 || (sd_state_ == 0 && sd_verify_ == 0));
        if (live_pass_ || sd_force_) {   // (the live scenes and the check's own passes; not the env maps / other checks)
            ++sd_all_;
            sd_n_ += z;
        }
        return z;
    }
    void sd_frame(const FrameParams& fp, const Items& items) {
        if (!sd_on_ || sd_verify_ <= 0 || sd_state_ == 2 || fp.reproj.kind == 2) return;
        if (!(fp.specular[0] > 0 || fp.specular[1] > 0 || fp.specular[2] > 0)) return;
        if (sd_state_ == 0) {
            std::size_t n3d = 0;
            for (const DrawItem& it : items)
                if (!it.overlay && ++n3d >= 64) break;
            if (n3d < 64) return;   // (not a frame worth the one check: the loading band, a 2D frame)
        } else if (sd_verify_ <= 1 || ++sd_seen_ % std::uint64_t(sd_verify_) != 0) return;
        const unsigned long long fr = (unsigned long long)frames_, vb = (unsigned long long)b3vita_vblank();
        const std::uint64_t keep[2] = {sd_all_, sd_n_};
        const bool had = dtrg_had_off();
        std::vector<std::uint8_t> p0, f0, unused;   // the reference only; the forced-on draw is read in place
        sd_force_ = 1;
        const bool ref = draw_offscreen(kW, kH, fp, items, p0) && rl5_frame_bytes(f0);
        sd_force_ = 2;
        const std::uint64_t n0 = sd_n_;
        Rl5Diff d;
        d.ok = ref && draw_offscreen(kW, kH, fp, items, unused, false);
        const std::uint64_t used = sd_n_ - n0;
        sd_force_ = 0;
        sd_all_ = keep[0];
        sd_n_ = keep[1];
        Off* o = d.ok ? offscreen_target(kW, kH) : nullptr;
        d.ok = o && o->out.base && o->scene.base && p0.size() == std::size_t(kW) * kH * 4 && f0.size() == p0.size();
        if (d.ok) {
            rl5_cmp(p0, o->out.base, o->stride, d.pic, nullptr, d.mx);
            rl5_cmp(f0, o->scene.base, o->stride, d.frame, &d.alpha, d.mx);
        }
        const char* why = !ref ? "the reference not drawn" : !d.ok ? "the depth-tested side not drawn / read" : used == 0 ? "no specular pass drawn" : nullptr;
        if (why) {
            if (++sd_tries_ >= 3 && sd_state_ == 0) sd_state_ = 2;
        } else {
            ++sd_checks_;
            if (d.pic || d.frame) {
                ++sd_bad_;
                if (!sd_bad_frame_) sd_bad_frame_ = frames_;
                sd_state_ = 2;
            } else if (sd_state_ == 0) sd_state_ = 1;
        }
        if (sd_verify_ == 1 && !had) release_offscreen(kW, kH);   // the start check alone: its own target back
        char res[160];
        if (why) std::snprintf(res, sizeof res, "NOT CHECKED (%s)", why);
        else if (d.pic || d.frame)
            std::snprintf(res, sizeof res, "DIFFER (%zu picture bytes, %zu frame bytes, %zu alpha, max %d)", d.pic, d.frame, d.alpha, d.mx);
        else std::snprintf(res, sizeof res, "identical");
        std::printf("[b3gfx] DT-RG E4 SPEC-DEPTH check (B3VITA_GPU_SPEC_DEPTH_VERIFY %d) frame %llu VBlank %llu: %llu passes depth-tested: %s "
                    "(1x offscreen%s); checks %llu, bad %llu%s\n",
                    sd_verify_, fr, vb, (unsigned long long)used, res, ms_env_ > 0 ? ", the live MSAA samples not checked" : "",
                    (unsigned long long)sd_checks_, (unsigned long long)sd_bad_, sd_state_ == 2 ? ": SPEC_DEPTH off for the run" : "");
        std::fflush(stdout);
    }
    // draw_frame_items, before the live scenes (next to rl5_frame)
    void dtrg_frame(const FrameParams& fp, const Items& items) {
        if (cen_n_ > 0) cen_frame(fp, items);
        if (sd_on_) sd_frame(fp, items);
    }
    void sd_line() {   // every 300 frames
        if (!sd_on_) return;
        double d[2];
        const std::uint64_t now[2] = {sd_all_, sd_n_};
        for (int i = 0; i < 2; ++i) {
            d[i] = double(now[i] - sd_last_[i]) / 300.0;
            sd_last_[i] = now[i];
        }
        char v[96];
        if (sd_verify_ <= 0) std::snprintf(v, sizeof v, "not asked (on unchecked)");
        else if (sd_bad_) std::snprintf(v, sizeof v, "%llu checks, DIFFER at frame %llu, fallback", (unsigned long long)sd_checks_,
                                        (unsigned long long)sd_bad_frame_);
        else if (sd_state_ == 2) std::snprintf(v, sizeof v, "%llu checks, NOT CHECKED %d times, fallback", (unsigned long long)sd_checks_, sd_tries_);
        else if (sd_state_ == 0) std::snprintf(v, sizeof v, "pending (off until the first check)");
        else std::snprintf(v, sizeof v, "%llu checks, identical", (unsigned long long)sd_checks_);
        std::printf("[b3gfx] DT-RG E4 SPEC-DEPTH (B3VITA_GPU_SPEC_DEPTH 1, VERIFY %d): specular passes a frame %.2f (depth-tested %.2f); "
                    "verify: %s\n",
                    sd_verify_, d[0], d[1], v);
    }
