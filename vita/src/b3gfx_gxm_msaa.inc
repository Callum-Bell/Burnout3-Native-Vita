    // ==== MSAA on the race frame (B3VITA_MSAA=0|2|4, default 0; not exact) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: init (the patcher's fragment USSE heap x2; ms_make), fragment_program
    // (fp_msaa_ in the key), msaa(), draw_frame (ms_frame); b3gfx_gxm_full.inc full_draw; b3gfx_gxm_carpal.inc cs_key bit 22.
    // With the switch 0 nothing is allocated or drawn differently.
    // Only the ordinary 960 one-scene frame is multisampled: ms_rt_ (960 x 544, 2X or 4X, driver memory in CDRAM) writes the
    // display buffer through a second colour descriptor with SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE (samples resolved as
    // tiles are stored), with a tiled DF32 depth surface sized in samples (ms_ds_: 4 / 8 MiB CDRAM, allocated in full: a
    // partial render stores depth at sample resolution). The scene uses the patcher's MSAA program forms. Every other frame
    // (blur, two-scene fallback, reprojection, 720 paths, offscreen passes) is drawn without MSAA.
    // Off for the run with: 3D not at 960, B3NATIVE_DYNRES, B3NATIVE_FX_HALFRES, the PUNCH3 stencil, the replay / PRE / PKT
    // records, B3VITA_GPU_FULLONE 0, a CDRAM / surface / target refusal, or the start probe failing (one MSAA scene with a
    // diagonal edge on an unshown display buffer: interior and outside exact, the edge blended).
    // With dynamic quality (B3VITA_DYNQ with B3VITA_MSAA 4): a 2X target ms_rt2_ over the same depth block; fragment_program
    // makes each program's NONE / 2X / 4X forms together (USSE x3); cs_key bit 23 keeps car_select's memo apart.
    const int ms_env_ = [] {
        const char* e = std::getenv("B3VITA_MSAA");
        const int v = e && *e ? std::atoi(e) : 0;
        return v == 2 || v == 4 ? v : 0;
    }();
    // B3VITA_MSAA_CRASH=<2|0> (not exact: edges only): while the player's crash flag is up, the one-scene frame is drawn at
    // 2X (ms_rt2_, over the 4X depth block) or without MSAA; never above B3VITA_MSAA's mode. Every fragment program is made in
    // all three forms at first use, so the crash edge meets no unmade program. The 2X target must pass ms_probe.
    const int mcr_env_ = [] {
        const char* e = std::getenv("B3VITA_MSAA_CRASH");
        if (!(e && *e)) return -1;
        const int v = std::atoi(e);
        return v == 0 || v == 2 ? v : -1;
    }();
    bool mcr_on_ = false;   // made at init (mcr_init: MSAA on, the switch below B3VITA_MSAA's mode, the 2X target for =2)
    // BLUR-4 B3VITA_MSAA_BLUR=1 (default 0): a blurred 960 frame (the game's radial / directional zoom blur) keeps MSAA: its
    // 3D scene goes on the multisampled target with a second colour descriptor over the GS frame (MSAA_DOWNSCALE: resolved
    // as tiles are stored), so the blur chain and the present scene read the anti-aliased 3D as before. Without it every
    // blurred frame is drawn without MSAA. The 2D stage (the present scene) stays as it was. Its own start probe (the MSAA
    // scene into the GS frame, copied 1:1 to a display buffer and checked as ms_probe does).
    const bool msb_env_ = [] { const char* e = std::getenv("B3VITA_MSAA_BLUR"); return e && *e == '1'; }();
    bool msb_ok_ = false;
    SceGxmColorSurface ms_scene_surf_{};
    std::uint64_t msb_frames_ = 0;
    std::uint64_t mcr_seen_ = 0, mcr_low_ = 0, mcr_kept_ = 0;
    SceGxmMultisampleMode fp_msaa_ = SCE_GXM_MULTISAMPLE_NONE;   // fragment_program's mode (only inside the MSAA scene)
    int ms_state_ = 0;   // 0 not made, 1 on, 2 off for the run
    int ms_opt_ = 0;     // the settings' value as given to init (logged only)
    SceGxmRenderTarget* ms_rt_ = nullptr;
    SceGxmRenderTarget* ms_rt2_ = nullptr;   // the 2X target (L1), made at init with B3VITA_DYNQ only
    SceGxmDepthStencilSurface ms_ds2_{};     // the 2X depth over ms_depth_
    unsigned ms_rt2drv_kb_ = 0;
    bool ms_twin_ = false;                   // fragment_program makes the other modes' forms too
    std::uint64_t ms_fr2_ = 0, ms_fr0_ = 0, ms_twins_ = 0, ms_twin_bad_ = 0;   // one-scene frames at 2X / without MSAA (the level's), twins made / refused
    SceGxmColorSurface ms_disp_surf_[kMaxBufs];
    SceGxmDepthStencilSurface ms_ds_{};
    Block ms_depth_;
    unsigned ms_rtdrv_kb_ = 0;
    unsigned ms_skip_logged_ = 0;   // the reasons already logged (bits)
    bool ms_other_logged_ = false;
    std::uint64_t ms_frames_ = 0, ms_other_ = 0, ms_skip_ = 0, ms_seen_ = 0;
    SceGxmMultisampleMode ms_gxm() const { return ms_env_ == 4 ? SCE_GXM_MULTISAMPLE_4X : ms_env_ == 2 ? SCE_GXM_MULTISAMPLE_2X : SCE_GXM_MULTISAMPLE_NONE; }
    int ms_active() const { return ms_state_ == 1 ? ms_env_ : 1; }
    // the fragment programs' mode for the scene it guards (restored to NONE when it ends)
    struct MsFp {
        GxmDevice* d;
        MsFp(GxmDevice* dv, SceGxmMultisampleMode m) : d(dv) { d->fp_msaa_ = m; }
        ~MsFp() { d->fp_msaa_ = SCE_GXM_MULTISAMPLE_NONE; }
        MsFp(const MsFp&) = delete;
        MsFp& operator=(const MsFp&) = delete;
    };
    void ms_off(const char* why) {
        ms_state_ = 2;
        std::printf("[b3gfx] MSAA (B3VITA_MSAA %d, owner option, NOT exact): off: %s\n", ms_env_, why);
        std::fflush(stdout);
    }
    // init, after make_full / hr_make (the shaders, the clear and the display buffers exist): everything made once
    void ms_make() {
        if (ms_env_ <= 0) return;
        if (!full3d_ || !full60_) return ms_off("not the 60 mode's 3D at 960 (MSAA is on the 960 one-scene frame only)");
        if (dyn_on_) return ms_off("B3NATIVE_DYNRES on");
        if (hr_env_ > 0) return ms_off("B3NATIVE_FX_HALFRES on (its depth is sampled)");
        if (st_want_) return ms_off("the PUNCH3 exact stencil on");
        if (rr_on_) return ms_off("B3NATIVE_SIXTY_REPLAY on (records hold no-MSAA programs)");
        if (pre_on_ || pkt_on_) return ms_off("B3VITA_GXM_PRE / PKT on (records hold no-MSAA programs)");
        if (fullone_ <= 0) return ms_off("B3VITA_GPU_FULLONE 0 (no one-scene frame)");
        const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        const unsigned dw = align_up(unsigned(kW), unsigned(SCE_GXM_TILE_SIZEX)), dh = align_up(unsigned(kH), unsigned(SCE_GXM_TILE_SIZEY));
        // samples: 2X = 2 a pixel (stride dw samples, 2 x dh rows), 4X = 4 (stride 2 x dw, 2 x dh rows); either layout fits
        // in samples x 4 bytes, the block allocated in full
        const unsigned stride = ms_env_ == 4 ? 2u * dw : dw;
        const unsigned bytes = 4u * dw * dh * unsigned(ms_env_);
        {
            GpuTag gt_mem1_depth(kGpuTagDepth);   // the census's tag
            if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, bytes, RW, ms_depth_)) return ms_off("no CDRAM for the multisampled depth");
        }
        if (sceGxmDepthStencilSurfaceInit(&ms_ds_, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, stride, ms_depth_.base,
                                          nullptr) < 0) {
            gpu_free(ms_depth_);
            return ms_off("the multisampled depth surface refused");
        }
        sceGxmDepthStencilSurfaceSetBackgroundDepth(&ms_ds_, 0.0f);
        for (int i = 0; i < nbufs_; ++i)
            if (sceGxmColorSurfaceInit(&ms_disp_surf_[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                                       SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, kW, kH, kStride,
                                       disp_[i].base) < 0) {
                gpu_free(ms_depth_);
                return ms_off("the display buffer's MSAA_DOWNSCALE colour surface refused");
            }
        SceGxmRenderTargetParams rp{};
        rp.width = kW;
        rp.height = kH;
        rp.scenesPerFrame = 2;   // (as rt_)
        rp.multisampleMode = std::uint16_t(ms_gxm());
        rp.driverMemBlock = -1;
        {
            unsigned sz = 0;
            if (sceGxmGetRenderTargetMemSize(&rp, &sz) >= 0) ms_rtdrv_kb_ = sz >> 10;
        }
        if (create_rt(rp, &ms_rt_, "960x544 MSAA", true) < 0 || !ms_rt_) {
            ms_rt_ = nullptr;
            gpu_free(ms_depth_);
            return ms_off("the multisampled render target refused");
        }
        int edge = 0;
        char why[160] = {};
        if (!ms_probe(edge, why, sizeof why, ms_rt_, &ms_ds_, ms_gxm())) {
            sceGxmFinish(ctx_);
            gpu_free(ms_depth_);   // (the target's driver block stays: a few hundred KB)
            char line[224];
            std::snprintf(line, sizeof line, "the start probe FAILED (%s)", why);
            return ms_off(line);
        }
        ms_state_ = 1;
        std::printf("[b3gfx] MSAA (B3VITA_MSAA %d, owner option, NOT exact): on: the 960x544 one-scene frame %dX; colour resolved on store into the "
                    "display buffers (MSAA_DOWNSCALE, no colour memory); depth DF32 tiled stride %u samples, %u KB CDRAM; target driver memory "
                    "%u KB CDRAM; patcher fragment USSE %u KB; probe ok (interior exact, %d edge pixels blended); the settings' MSAA %d not "
                    "followed (env only); crash blur / zoom blur / fallback frames without MSAA\n",
                    ms_env_, ms_env_, stride, ms_depth_.size >> 10, ms_rtdrv_kb_, pfusse_.size >> 10, edge, ms_opt_);
        std::fflush(stdout);
        ms_make2x();   // the 2X target for the level L1 (B3VITA_DYNQ, or B3VITA_MSAA_CRASH 2)
        mcr_init();    // B3VITA_MSAA_CRASH
        msb_make();    // B3VITA_MSAA_BLUR
    }
    // BLUR-4 B3VITA_MSAA_BLUR: the GS frame's MSAA_DOWNSCALE descriptor and its probe (init, MSAA on)
    void msb_make() {
        if (!msb_env_) return;
        const char* why = nullptr;
        char line[200] = {};
        if (!full3d_ || low_.rt != rt_) why = "not the 960 3D in the GS frame";
        else if (sceGxmColorSurfaceInit(&ms_scene_surf_, SCE_GXM_COLOR_FORMAT_A8B8G8R8,
                                        scene_tiled_ ? SCE_GXM_COLOR_SURFACE_TILED : SCE_GXM_COLOR_SURFACE_LINEAR,
                                        SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, kW, kH, kStride,
                                        scene_.base) < 0)
            why = "the GS frame's MSAA_DOWNSCALE colour surface refused";
        else {
            int edge = 0;
            char pw[160] = {};
            if (!ms_probe(edge, pw, sizeof pw, ms_rt_, &ms_ds_, ms_gxm(), true)) {
                std::snprintf(line, sizeof line, "the start probe FAILED (%s)", pw);
                why = line;
            } else msb_ok_ = true;
            if (msb_ok_)
                std::snprintf(line, sizeof line, "on: a blurred frame's 3D scene %dX, resolved into the GS frame (%s); probe ok (%d edge pixels "
                              "blended)", ms_env_, scene_tiled_ ? "tiled" : "linear", edge);
        }
        std::printf("[b3gfx] BLUR-4 MSAA_BLUR (B3VITA_MSAA_BLUR 1, B3VITA_MSAA %d): %s%s\n", ms_env_, msb_ok_ ? "" : "off: ", msb_ok_ ? line : why);
        std::fflush(stdout);
    }
    // draw_frame: a blurred frame's 3D scene (in place of scene_pass mode 1 into low_); false: not this frame (drawn as before)
    bool msb_scene(bool zbf, int rk, const FrameParams& fp, const Items& items) {
        if (!msb_ok_ || ms_state_ != 1 || !zbf || rk != 0 || !full3d_ || res_cur_ != 1 || low_.rt != rt_ || pre_on_ || pkt_on_ || ub_mode_ != 0)
            return false;
        const int m = mcr_mode(dq_ms_mode());   // (the dynamic quality level; B3VITA_MSAA_CRASH)
        if (m == 0) return false;
        mc_run();   // (the movie conversions' own scenes first, with their usual programs)
        const bool two = m == 2 && ms_env_ == 4 && ms_rt2_;
        MsFp msfp(this, two ? SCE_GXM_MULTISAMPLE_2X : ms_gxm());
        scene_pass(two ? ms_rt2_ : ms_rt_, &ms_scene_surf_, two ? &ms_ds2_ : &ms_ds_, kW, kH, fp, items, 1);
        ++msb_frames_;
        return true;
    }
    // B3VITA_MSAA_CRASH: on when MSAA is on and the switch asks for less than B3VITA_MSAA's mode
    void mcr_init() {
        if (mcr_env_ < 0) return;
        const char* off = nullptr;
        if (ms_state_ != 1) off = "MSAA not on (B3VITA_MSAA 0 or refused at init)";
        else if (mcr_env_ >= ms_env_) off = "not below B3VITA_MSAA's mode";
        else if (mcr_env_ == 2 && !ms_rt2_) off = "the 2X target not made (see the DYN-3 MSAA 2X target line)";
        if (off) {
            std::printf("[b3gfx] CRASH60 MSAA_CRASH (B3VITA_MSAA_CRASH %d, owner option, NOT exact): off: %s\n", mcr_env_, off);
            std::fflush(stdout);
            return;
        }
        mcr_on_ = true;
        ms_twin_ = true;   // every program in all three forms at its first use (the crash edge meets none not made)
        std::printf("[b3gfx] CRASH60 MSAA_CRASH (B3VITA_MSAA_CRASH %d, owner option, NOT exact): on: while the player's crash flag is up "
                    "the 960 one-scene frame %s (else %dX); fragment programs made in all three forms; patcher fragment USSE %u KB\n",
                    mcr_env_, mcr_env_ == 2 ? "at 2X (the 2X target)" : "without MSAA (rt_)", ms_env_, unsigned(pfusse_.size >> 10));
        std::fflush(stdout);
    }
    // ms_go: the frame's mode m (B3VITA_MSAA's or the dynamic quality level) lowered while crashed
    int mcr_mode(int m) {
        if (!mcr_on_ || !b3live::audio_scene::crash().load(std::memory_order_relaxed)) return m;
        ++mcr_seen_;
        if (mcr_env_ >= m) return m;   // (already at or below: the dynamic quality level)
        if (mcr_env_ == 2 && !(ms_env_ == 4 && ms_rt2_)) {
            ++mcr_kept_;
            return m;
        }
        ++mcr_low_;
        return mcr_env_;
    }
    // The 2X target beside the 4X one (init only; refused = no L1, never made later)
    void ms_make2x() {
        if (!((dq_env_ > 0 && dq_aa_ != 0) || mcr_env_ == 2) || ms_env_ != 4 || ms_state_ != 1) return;   // (B3VITA_MSAA_CRASH 2 too)
        const unsigned dw = align_up(unsigned(kW), unsigned(SCE_GXM_TILE_SIZEX)), dh = align_up(unsigned(kH), unsigned(SCE_GXM_TILE_SIZEY));
        const char* why = nullptr;
        if (ms_depth_.size < 4u * dw * dh * 2u) why = "the depth block too small for the 2X layout";
        else if (sceGxmDepthStencilSurfaceInit(&ms_ds2_, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, dw, ms_depth_.base,
                                               nullptr) < 0)
            why = "the 2X depth surface refused";
        if (!why) {
            sceGxmDepthStencilSurfaceSetBackgroundDepth(&ms_ds2_, 0.0f);
            SceGxmRenderTargetParams rp{};
            rp.width = kW;
            rp.height = kH;
            rp.scenesPerFrame = 2;   // (as ms_rt_)
            rp.multisampleMode = std::uint16_t(SCE_GXM_MULTISAMPLE_2X);
            rp.driverMemBlock = -1;
            unsigned sz = 0;
            if (sceGxmGetRenderTargetMemSize(&rp, &sz) >= 0) ms_rt2drv_kb_ = sz >> 10;
            if (create_rt(rp, &ms_rt2_, "960x544 MSAA 2X (DYN-3 L1)", true) < 0 || !ms_rt2_) {
                ms_rt2_ = nullptr;
                why = "the 2X render target refused";
            }
        }
        int edge = 0;
        char pw[160] = {};
        if (!why && !ms_probe(edge, pw, sizeof pw, ms_rt2_, &ms_ds2_, SCE_GXM_MULTISAMPLE_2X)) {
            sceGxmFinish(ctx_);
            ms_rt2_ = nullptr;   // (its driver block stays, as the 4X target's after a failed probe)
            why = pw;
        }
        if (why) {
            std::printf("[b3gfx] DYN-3 MSAA 2X target (B3VITA_DYNQ %d): NOT made (%s): no level L1 (4X / no MSAA only)\n", dq_env_, why);
            std::fflush(stdout);
            return;
        }
        ms_twin_ = true;
        std::printf("[b3gfx] DYN-3 MSAA 2X target (B3VITA_DYNQ %d): made: 960x544 2X, depth stride %u samples over the 4X block (%u KB, no new "
                    "depth memory), target driver memory %u KB CDRAM; probe ok (%d edge pixels blended); fragment programs made in all three "
                    "forms (twins); patcher fragment USSE %u KB\n",
                    dq_env_, dw, ms_depth_.size >> 10, ms_rt2drv_kb_, edge, pfusse_.size >> 10);
        std::fflush(stdout);
    }
    // The start probe: one MSAA scene into the display buffer never shown yet, read back after Finish (prt / pds / pmode:
    // the target, its depth and its mode; the 2X target is probed too)
    // into_scene (BLUR-4): the MSAA scene into the GS frame (ms_scene_surf_), then copied 1:1 into the display buffer checked
    bool ms_probe(int& edge, char* why, std::size_t wn, SceGxmRenderTarget* prt, SceGxmDepthStencilSurface* pds, SceGxmMultisampleMode pmode,
                  bool into_scene = false) {
        const int k = nbufs_ - 1;
        std::uint8_t* px = static_cast<std::uint8_t*>(disp_[k].base);
        const std::size_t bytes = std::size_t(4) * kStride * kH;
        Corner* c = static_cast<Corner*>(pool_fixed(4 * sizeof(Corner)));
        if (!c) {
            std::snprintf(why, wn, "no pool memory for the triangle");
            return false;
        }
        c[0] = {0.f, 0.f};   // clear_v: (0, 0) top left, (1, 0) top right, (0, 1) bottom left: the edge is the diagonal
        c[1] = {1.f, 0.f};
        c[2] = {0.f, 1.f};
        c[3] = {0.f, 0.f};
        std::memset(px, 0x5A, bytes);
        int r = 0, e = 0;
        {
            MsFp msfp(this, pmode);
            cur_w_ = kW;
            cur_h_ = kH;
            r = sceGxmBeginScene(ctx_, 0, prt, nullptr, nullptr, nullptr, into_scene ? &ms_scene_surf_ : &ms_disp_surf_[k], pds);
            if (r >= 0) {
                state_forget();
                set_full_viewport();
                const float black[4] = {0.f, 0.f, 0.f, 1.f};
                clear(black);
                const float red[4] = {1.f, 0.f, 0.f, 1.f};
                set_vp(clear_vp_);
                SceGxmFragmentProgram* f = fragment_program(clear_f_, clear_v_, BlendKey{});
                if (f) {
                    set_fp(f);
                    set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_ENABLED);   // (the multisampled depth written too)
                    void* fb = nullptr;
                    reserve_f(&fb);
                    fu_ok_ = false;
                    set(fb, clear_f_, "colour", red, 4);
                    set_stream(c);
                    sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
                }
                e = sceGxmEndScene(ctx_, nullptr, nullptr);
                sceGxmFinish(ctx_);
                state_forget();
                if (!f) {
                    std::memset(px, 0, bytes);
                    std::snprintf(why, wn, "the MSAA clear program refused by the patcher");
                    return false;
                }
            }
        }
        cur_w_ = kW;
        cur_h_ = kH;
        if (into_scene && r >= 0 && e >= 0) {   // the GS frame (its own texture view: tiled or linear) copied x 1, point-sampled
            r = sceGxmBeginScene(ctx_, 0, rt_, nullptr, nullptr, nullptr, &disp_surf_[k], &ds_);
            if (r >= 0) {
                state_forget();
                set_full_viewport();
                const float one[4] = {1.f, 0.f, 0.f, 0.f};
                fullscreen(copy_f_, BlendKey{}, "scale", one, &scene_tex_, false);
                e = sceGxmEndScene(ctx_, nullptr, nullptr);
                sceGxmFinish(ctx_);
                state_forget();
            }
        }
        if (r < 0 || e < 0) {
            std::memset(px, 0, bytes);
            std::snprintf(why, wn, "BeginScene 0x%08X, EndScene 0x%08X", unsigned(r), unsigned(e));
            return false;
        }
        unsigned in_bad = 0, out_bad = 0, unwritten = 0, alpha_bad = 0;
        edge = 0;
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                const std::uint8_t* p = px + (std::size_t(y) * kStride + std::size_t(x)) * 4;
                const float t = float(x) / float(kW) + float(y) / float(kH);   // < 1: inside the triangle
                if (p[0] == 0x5A && p[1] == 0x5A && p[2] == 0x5A && p[3] == 0x5A) ++unwritten;
                if (p[3] != 255) ++alpha_bad;
                if (t < 0.97f) in_bad += !(p[0] == 255 && p[1] == 0 && p[2] == 0);
                else if (t > 1.03f) out_bad += !(p[0] == 0 && p[1] == 0 && p[2] == 0);
                else if (p[0] != 0 && p[0] != 255 && p[1] == 0 && p[2] == 0) ++edge;
            }
        std::memset(px, 0, bytes);   // (as made at init)
        if (unwritten || alpha_bad || in_bad || out_bad || edge == 0) {
            std::snprintf(why, wn, "%u unwritten, %u alpha, %u inside, %u outside pixels wrong; %d edge pixels blended", unwritten, alpha_bad, in_bad,
                          out_bad, edge);
            return false;
        }
        return true;
    }
    // full_draw: this frame's one scene multisampled?
    int ms_go() {
        if (ms_state_ != 1) return 0;
        int why = -1;
        if (res_cur_ != 1) why = 0;
        else if (pre_on_ || pkt_on_) why = 1;
        else if (ub_mode_ != 0) why = 2;
        if (why < 0) {
            const int m = mcr_mode(dq_ms_mode());   // (b3gfx_gxm_dynres.inc; ms_env_ without it); B3VITA_MSAA_CRASH
            if (m == 0) {   // (L2: the ordinary one scene)
                ++ms_fr0_;
                return 0;
            }
            ++ms_frames_;
            if (m != ms_env_) ++ms_fr2_;
            return m;
        }
        ++ms_skip_;
        if (!(ms_skip_logged_ & (1u << why))) {
            ms_skip_logged_ |= 1u << why;
            static const char* const kWhy[] = {"the 3D not at 960", "precomputed records live", "gxmub"};
            std::printf("[b3gfx] MSAA (B3VITA_MSAA %d) frame %llu: a one-scene frame drawn without MSAA (%s)\n", ms_env_, (unsigned long long)frames_,
                        kWhy[why]);
            std::fflush(stdout);
        }
        return 0;
    }
    // draw_frame, after the frame's scenes (fdone: it went as full_draw)
    void ms_frame(bool fdone, bool msb = false) {
        if (ms_state_ != 1) return;
        ++ms_seen_;
        if (msb) ++ms_frames_;   // (B3VITA_MSAA_BLUR: a blurred frame's 3D with MSAA)
        else if (!fdone) {
            ++ms_other_;
            if (!ms_other_logged_) {
                ms_other_logged_ = true;
                std::printf("[b3gfx] MSAA (B3VITA_MSAA %d) frame %llu: a frame not drawn as the 960 one scene (crash blur / zoom blur / two-scene "
                            "fallback / reprojection): drawn without MSAA (phase 1)\n", ms_env_, (unsigned long long)frames_);
                std::fflush(stdout);
            }
        }
        if (ms_seen_ % 1800 == 0)
            std::printf("[b3gfx] MSAA (B3VITA_MSAA %d): %llu of %llu frames drawn with MSAA (blurred 3D with MSAA, B3VITA_MSAA_BLUR: %llu); other "
                        "paths without: %llu; one-scene frames skipped: %llu\n",
                        ms_env_, (unsigned long long)ms_frames_, (unsigned long long)ms_seen_, (unsigned long long)msb_frames_,
                        (unsigned long long)ms_other_, (unsigned long long)ms_skip_);
        if (ms_seen_ % 1800 == 0 && mcr_env_ >= 0)
            std::printf("[b3gfx] CRASH60 MSAA_CRASH (B3VITA_MSAA_CRASH %d%s): %llu crashed one-scene frames, %llu drawn at %dX (lowered from "
                        "%dX), %llu kept (no 2X target)\n",
                        mcr_env_, mcr_on_ ? "" : ", off", (unsigned long long)mcr_seen_, (unsigned long long)mcr_low_, mcr_env_, ms_env_,
                        (unsigned long long)mcr_kept_);
        if (ms_seen_ % 1800 == 0 && dq_on_)
            std::printf("[b3gfx] DYN-3 MSAA (B3VITA_MSAA %d, B3VITA_DYNQ %d): of the %llu frames with MSAA %llu at 2X (L1); one-scene frames "
                        "without MSAA by level (L2): %llu; fragment program twins made %llu, refused %llu\n",
                        ms_env_, dq_env_, (unsigned long long)ms_frames_, (unsigned long long)ms_fr2_, (unsigned long long)ms_fr0_,
                        (unsigned long long)ms_twins_, (unsigned long long)ms_twin_bad_);
    }
