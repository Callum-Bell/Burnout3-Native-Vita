    // ==== FX-1: the game's bloom (CB3Bloom::Render 0x2659C0) on GXM (B3VITA_GXM_BLOOM, default 0) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). The PS2 draws it on every race frame (GS dumps s05 / s07 / s09: targets
    // FBP 210 / 211 (the 128-wide scratch), 238 (H, 320 x 224), 350 (P, 192 wide) each frame; D_00665F28 set in every race
    // tick) and the Vita never drew it. The math (the PC port's post.frag, docs/native-renderer.md 25.4): Q = the frame's
    // bright part (threshold c, gains k1 k2 k3 from the threshold) at a quarter of the PS2 frame (160 x 112), Blur's four
    // passes, P = min(1, Q + P x int(118 feedback) / 128) kept from render to render, frame += P x int(128 intensity) / 128.
    // Here: Q (bloomq_f.cg) and P (bloomp_f.cg) at 160 x 112 from the stored 3D, after the 3D scene; the add inside the
    // present scene's copy of the 3D (copy_bloom_f.cg, or copy_blur_bloom_f.cg in the zoom blur's fold): no extra
    // full-screen pass. A frame with the bloom goes as the two-scene frame (the 3D stored), as a blurred frame does.
    // B3VITA_GXM_BLOOM=1: Q and P as two scenes (exact order: this frame's Q in this frame's P); =2: ONE scene a frame (Q
    // and P in two halves of one 160 x 224 buffer, ping-ponged: P takes the previous update's Q, the glow one frame late).
    // B3VITA_GXM_BLOOM_STATS=<n>: every n-th update, P read back (sceGxmFinish; a measurement): its largest value, the
    // share of texels > 8/255 and the mean, and the frame's parameters.
    const int bl_env_ = [] { const char* e = std::getenv("B3VITA_GXM_BLOOM"); return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0; }();
    const int bl_stats_ = [] { const char* e = std::getenv("B3VITA_GXM_BLOOM_STATS"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    // measurements: B3VITA_GXM_BLOOM_TAPS=4: Q from one bilinear tap per H texel (bloomq4_f.cg: the 2 x 2 mean before the
    // bright pass, not the PS2's order); B3VITA_GXM_BLOOM_PRESENT=0: P made but not added (the present's plain copy).
    // With B3VITA_GPU_SCENETIME=1 the bloom's scenes are timed as "blur pass 2" (Q, or mode 2's one scene) / "blur pass 3" (P).
    const bool bl_q4_ = [] { const char* e = std::getenv("B3VITA_GXM_BLOOM_TAPS"); return e && std::atoi(e) == 4; }();
    const bool bl_present_ = [] { const char* e = std::getenv("B3VITA_GXM_BLOOM_PRESENT"); return !(e && *e == '0'); }();
    // B3VITA_GXM_BLOOM_VARY=1 (with BLOOM 1 or 2): the fast chain, every read at a coordinate the vertex shader interpolates
    // (non-dependent: bloomq_f's 16 computed taps measured 3.6 ms of GPU): A (half the 3D's size: each texel the mean
    // of its 2 x 2 pixels' bright part x k3, x k2, bloomav), Q (four bilinear taps of A, x 135/128, bloomqv), P (bloompv:
    // bloomp_f's 9 taps + the kept P), three scenes, this frame's Q in this frame's P. The A buffer in CDRAM when it fits.
    const bool bl_vary_ = [] { const char* e = std::getenv("B3VITA_GXM_BLOOM_VARY"); return e && *e == '1'; }();
    bool bl_fast_ = false;   // (made)
    Prog bloomav_v_, bloomav_f_, bloomqv_v_, bloomqv_f_, bloompv_v_, bloompv_f_;
    SceGxmVertexProgram *bloomav_vp_ = nullptr, *bloomqv_vp_ = nullptr, *bloompv_vp_ = nullptr;
    SceGxmRenderTarget* bla_rt_ = nullptr;
    Block bla_mem_;
    SceGxmColorSurface bla_surf_{};
    SceGxmTexture bla_tex_{};
    int bla_w_ = 0, bla_h_ = 0;
    void bl_make_fast() {
        auto vprog = [&](Prog& v, const char* vn, const char* vs, SceGxmVertexProgram** vp, Prog& f, const char* fn, const char* fs) {
            v.prog = compile(vn, vs, true);
            f.prog = compile(fn, fs, false);
            if (!v.prog || !f.prog || sceGxmShaderPatcherRegisterProgram(patcher_, v.prog, &v.id) < 0 ||
                sceGxmShaderPatcherRegisterProgram(patcher_, f.prog, &f.id) < 0 || !(*vp = vertex_program(v, true)) ||
                !fragment_program(f, v, BlendKey{})) {
                std::printf("[b3gfx] FX-1 bloom fast chain: %s / %s not made\n", vn, fn);
                return false;
            }
            return true;
        };
        if (!vprog(bloomav_v_, "bloomav_v.cg", kCg_bloomav_v, &bloomav_vp_, bloomav_f_, "bloomav_f.cg", kCg_bloomav_f) ||
            !vprog(bloomqv_v_, "bloomqv_v.cg", kCg_bloomqv_v, &bloomqv_vp_, bloomqv_f_, "bloomqv_f.cg", kCg_bloomqv_f) ||
            !vprog(bloompv_v_, "bloompv_v.cg", kCg_bloompv_v, &bloompv_vp_, bloompv_f_, "bloompv_f.cg", kCg_bloompv_f))
            return;
        const int w = std::max(16, res_tgt_w() / 2), h = std::max(16, res_tgt_h() / 2);
        const unsigned stride = align_up(unsigned(w), 8u), bytes = align_up(4u * stride * unsigned(h), 4096u);
        SceGxmRenderTargetParams rp{};
        rp.width = std::uint16_t(w);
        rp.height = std::uint16_t(h);
        rp.scenesPerFrame = 1;
        rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rp.driverMemBlock = -1;
        const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        GpuTag gt_mem1_zoomblur(kGpuTagZoomblur);
        const bool cd = gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, bytes, RW, bla_mem_);
        if ((!cd && !gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, RW, bla_mem_)) || sceGxmCreateRenderTarget(&rp, &bla_rt_) < 0) {
            std::printf("[b3gfx] FX-1 bloom fast chain: no %dx%d buffer / target\n", w, h);
            return;
        }
        sceGxmColorSurfaceInit(&bla_surf_, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                               SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(w), unsigned(h), stride, bla_mem_.base);
        sceGxmTextureInitLinearStrided(&bla_tex_, bla_mem_.base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, unsigned(w), unsigned(h), 4u * stride);
        sceGxmTextureSetMinFilter(&bla_tex_, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&bla_tex_, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetUAddrMode(&bla_tex_, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&bla_tex_, SCE_GXM_TEXTURE_ADDR_CLAMP);
        bla_w_ = w;
        bla_h_ = h;
        bl_fast_ = true;
        std::printf("[b3gfx] FX-1 bloom fast chain (B3VITA_GXM_BLOOM_VARY 1): on: A %dx%d (%s), Q / P %dx%d, three scenes\n", w, h, cd ? "CDRAM" : "main memory",
                    kBlW, kBlH);
    }
    // one pass of the fast chain into the current scene: vertex uniform vd (the offsets), fragment uniform fb4 ("b")
    void bl_vpass(Prog& v, SceGxmVertexProgram* vp, Prog& f, const char* t0n, const SceGxmTexture& t0, const char* t1n, const SceGxmTexture* t1,
                  const char* vname, const float vd[4], const float* fb4) {
        SceGxmFragmentProgram* fp = fragment_program(f, v, BlendKey{});
        if (!fp) return;
        set_vp(vp);
        set_fp(fp);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        bind_tex(f, t0n, t0);
        if (t1) bind_tex(f, t1n, *t1);
        void* vb = nullptr;
        reserve_v(&vb);
        vu_ok_ = false;
        bl_set(vb, v, vname, vd);
        if (fb4) {
            void* fb = nullptr;
            reserve_f(&fb);
            fu_ok_ = false;
            bl_set(fb, f, "b", fb4);
        }
        set_stream(corners_);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
    }
    static constexpr int kBlW = 160, kBlH = 112;   // the PS2's Q / P (w >> 2, h >> 2 of 640 x 448)
    bool bl_made_ = false, bl_ok_ = false;
    Prog bloomq_f_, bloomp_f_, copy_bloom_f_, copy_blur_bloom_f_;
    SceGxmRenderTarget* bl_rt_ = nullptr;
    Block bl_mem_[3];                 // mode 1: Q, P0, P1; mode 2: two 160 x 224 halves-buffers (Q top, P bottom)
    SceGxmColorSurface bl_surf_[3] = {};
    SceGxmTexture bl_q_[2] = {}, bl_p_[2] = {};   // mode 1: Q in [0]; P ping-pong. Mode 2: buffer k's halves
    int bl_cur_ = 0;                  // the P (mode 1) / buffer (mode 2) last written
    bool bl_valid_ = false;           // P holds a picture
    bool bl_draw_ = false;            // this frame's present adds P (bl_frame decided)
    bool bl_run_ = false;             // this frame updates P (renders > 0, reset or restart)
    float bl_int_ = 0;
    FrameParams::Bloom bl_{};         // this frame's parameters
    std::uint64_t bl_frames_ = 0, bl_updates_ = 0, bl_scenes_ = 0, bl_restarts_ = 0, bl_ns_ = 0, bl_seen_ = 0, bl_copy_ = 0, bl_fold_ = 0;
    std::uint64_t bl_stat_n_ = 0;
    double bl_keep_sum_ = 0, bl_int_sum_ = 0, bl_c_sum_ = 0;

    void bl_make() {
        bl_made_ = true;
        auto prog = [&](Prog& p, const char* name, const char* src) {
            p.prog = compile(name, src, false);
            if (!p.prog || sceGxmShaderPatcherRegisterProgram(patcher_, p.prog, &p.id) < 0) {
                p.prog = nullptr;
                std::printf("[b3gfx] FX-1 bloom: %s not compiled\n", name);
                return false;
            }
            return fragment_program(p, fsq_v_, BlendKey{}) != nullptr;
        };
        if (!(bl_q4_ ? prog(bloomq_f_, "bloomq4_f.cg", kCg_bloomq4_f) : prog(bloomq_f_, "bloomq_f.cg", kCg_bloomq_f)) || !prog(bloomp_f_, "bloomp_f.cg", kCg_bloomp_f) ||
            !prog(copy_bloom_f_, "copy_bloom_f.cg", kCg_copy_bloom_f) || !prog(copy_blur_bloom_f_, "copy_blur_bloom_f.cg", kCg_copy_blur_bloom_f)) {
            std::printf("[b3gfx] FX-1 bloom (B3VITA_GXM_BLOOM %d): off (a program not made)\n", bl_env_);
            std::fflush(stdout);
            return;
        }
        const bool two = bl_env_ == 2;
        const int w = kBlW, h = two ? 2 * kBlH : kBlH;
        const unsigned stride = align_up(unsigned(w), 8u), bytes = 4u * stride * unsigned(h);
        SceGxmRenderTargetParams rp{};
        rp.width = std::uint16_t(w);
        rp.height = std::uint16_t(h);
        rp.scenesPerFrame = 2;
        rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rp.driverMemBlock = -1;
        const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        GpuTag gt_mem1_zoomblur(kGpuTagZoomblur);   // (the census counts it with the blur buffers)
        const int nbuf = two ? 2 : 3;
        bool ok = sceGxmCreateRenderTarget(&rp, &bl_rt_) >= 0;
        for (int k = 0; k < nbuf && ok; ++k) {
            // B3VITA_GXM_BLOOM_CD (default 1): Q / P in CDRAM when it fits (measured: the P pass 0.6 ms in uncached main memory)
            static const bool cd = [] { const char* e = std::getenv("B3VITA_GXM_BLOOM_CD"); return !(e && *e == '0'); }();
            ok = (cd && gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, align_up(bytes, 4096u), RW, bl_mem_[k])) ||
                 gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, RW, bl_mem_[k]);
            if (ok) std::memset(bl_mem_[k].base, 0, bytes);   // (P starts black)
        }
        if (!ok) {
            std::printf("[b3gfx] FX-1 bloom: no %dx%d target / memory: off\n", w, h);
            std::fflush(stdout);
            return;
        }
        auto tex = [&](SceGxmTexture& t, void* base) {
            sceGxmTextureInitLinearStrided(&t, base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, unsigned(kBlW), unsigned(kBlH), 4u * stride);
            sceGxmTextureSetMinFilter(&t, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(&t, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetUAddrMode(&t, SCE_GXM_TEXTURE_ADDR_CLAMP);
            sceGxmTextureSetVAddrMode(&t, SCE_GXM_TEXTURE_ADDR_CLAMP);
        };
        for (int k = 0; k < nbuf; ++k)
            sceGxmColorSurfaceInit(&bl_surf_[k], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                   SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(w), unsigned(h), stride, bl_mem_[k].base);
        if (two)
            for (int k = 0; k < 2; ++k) {
                tex(bl_q_[k], bl_mem_[k].base);
                tex(bl_p_[k], static_cast<std::uint8_t*>(bl_mem_[k].base) + std::size_t(4u * stride * unsigned(kBlH)));
            }
        else {
            tex(bl_q_[0], bl_mem_[0].base);
            tex(bl_p_[0], bl_mem_[1].base);
            tex(bl_p_[1], bl_mem_[2].base);
        }
        if (bl_vary_) bl_make_fast();
        bl_ok_ = true;
        std::printf("[b3gfx] FX-1 bloom (B3VITA_GXM_BLOOM %d): on: the PS2's CB3Bloom at %dx%d (%s), the add in the present's copy\n", bl_env_,
                    kBlW, kBlH, two ? "Q + P as one scene, P one update late" : "Q and P as two scenes");
        std::fflush(stdout);
    }
    // a uniform with at most the floats its parameter holds (as zb_set)
    void bl_set(void* fb, Prog& p, const char* name, const float* v) {
        const SceGxmProgramParameter* prm = p.param(name);
        if (!prm) return;
        const unsigned cap = sceGxmProgramParameterGetComponentCount(prm) * std::max(1u, unsigned(sceGxmProgramParameterGetArraySize(prm)));
        set(fb, p, name, v, std::min(4u, std::max(1u, cap)));
    }
    // draw_frame (after zb_frame, before the path's choice): this frame's bloom; true = the frame needs the stored 3D
    bool bl_frame(const FrameParams& fp, int rk) {
        bl_draw_ = bl_run_ = false;
        if (bl_env_ <= 0) return false;
        if (!bl_made_ && low_.ok) bl_make();   // at the first frame (never mid-race)
        if (!bl_ok_ || rk != 0 || !low_.ok || !fp.bloom.on || !(fp.bloom.intensity > 0)) {
            if (!(bl_ok_ && rk != 0)) bl_valid_ = false;   // (a frame without the bloom: P starts again; an in-between frame keeps it)
            return false;
        }
        bl_ = fp.bloom;
        bl_int_ = fp.bloom.intensity;
        if (bl_.restart) {
            bl_valid_ = false;
            ++bl_restarts_;
        }
        bl_run_ = !bl_valid_ || bl_.renders > 0 || bl_.mode != 0;
        bl_draw_ = true;
        ++bl_frames_;
        bl_keep_sum_ += bl_.keep;
        bl_int_sum_ += bl_int_;
        bl_c_sum_ += bl_.c;
        return true;
    }
    // one pass of the bloom into the current scene (the target's viewport and clip set by the caller)
    void bl_pass(Prog& p, const SceGxmTexture& t0, const SceGxmTexture* t1, const float b[4], const float c[4]) {
        SceGxmFragmentProgram* f = fragment_program(p, fsq_v_, BlendKey{});
        if (!f) return;
        set_vp(fsq_vp_);
        set_fp(f);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        bind_tex(p, &p == &bloomq_f_ ? "src" : "q", t0);
        if (t1) bind_tex(p, "p", *t1);
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;
        bl_set(fb, p, "b", b);
        bl_set(fb, p, "c", c);
        set_stream(corners_);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
    }
    // a region of the bloom target: viewport and clip (rows y0 .. y0 + kBlH - 1)
    void bl_region(int y0) {
        sceGxmSetViewportEnable(ctx_, SCE_GXM_VIEWPORT_ENABLED);
        sceGxmSetViewport(ctx_, kBlW * 0.5f, kBlW * 0.5f, float(y0) + kBlH * 0.5f, -kBlH * 0.5f, 0.0f, 1.0f);
        set_clip(0, unsigned(y0), unsigned(kBlW - 1), unsigned(y0 + kBlH - 1));
        set_cull(SCE_GXM_CULL_NONE);
    }
    // draw_frame, after the 3D scene (and the zoom blur's chain), before the 2D + present scene
    void bl_chain() {
        if (!bl_draw_ || !bl_run_) return;
        const std::uint64_t t0 = now_ns();
        SceGxmTexture src = low_.tex;   // the stored 3D, bilinear
        sceGxmTextureSetMinFilter(&src, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&src, SCE_GXM_TEXTURE_FILTER_LINEAR);
        const float bq[4] = {bl_.c, bl_.k1, bl_.k2, bl_.k3};
        const float cq[4] = {1.0f / float(kBlW), 1.0f / float(kBlH), 0, 0};
        // Blend over n renders: P keep^n and Q (1 - keep^n) / (1 - keep) (as b3gfx_sdl bloom_chain); none yet: P = blur(Q)
        const float n = std::max(0.0f, bl_.renders);
        const float keep = std::clamp(bl_.keep, 0.0f, 0.9999f);
        const float kn = std::pow(keep, n > 0 ? n : 1.0f);
        const float wq = keep < 0.9999f ? (1.0f - kn) / (1.0f - keep) : n;
        const bool reset = bl_.mode == 1 || !bl_valid_, freeze = bl_.mode == 2 && bl_valid_;
        const float bp[4] = {bl_valid_ ? wq : 1.0f, bl_valid_ ? kn : 0.0f, reset ? 1.0f : 0.0f, freeze ? 1.0f : 0.0f};
        const bool lp = live_pass_;
        if (bl_fast_) {   // the fast chain: A, then Q and P (mode 2: one scene, P from the previous update's Q)
            SceGxmTexture pt = low_.tex;   // the stored 3D, point taps at its pixels' centres
            sceGxmTextureSetMinFilter(&pt, SCE_GXM_TEXTURE_FILTER_POINT);
            sceGxmTextureSetMagFilter(&pt, SCE_GXM_TEXTURE_FILTER_POINT);
            const float da[4] = {0.5f / float(std::max(1, low_.w)), 0.5f / float(std::max(1, low_.h)), 0, 0};
            sceGxmBeginScene(ctx_, 0, bla_rt_, nullptr, nullptr, nullptr, &bla_surf_, nullptr);
            state_forget();
            cur_w_ = bla_w_;
            cur_h_ = bla_h_;
            set_full_viewport();
            bl_vpass(bloomav_v_, bloomav_vp_, bloomav_f_, "src", pt, nullptr, nullptr, "d", da, bq);
            gt_kick(false);
            bl_end_scene(kScBlur0, &bla_surf_, bla_h_);   // ("blur pass 0": unused by the ONE chain)
            const float dq[4] = {0.25f / float(kBlW), 0.25f / float(kBlH), 0, 0};
            const float dp[4] = {1.330130f / float(kBlW), 1.330130f / float(kBlH), 0, 0};
            if (bl_env_ == 2) {   // buffer k: Q (top) from this A, P (bottom) from buffer j's Q and P
                const int j = bl_cur_, k = 1 - j;
                sceGxmBeginScene(ctx_, 0, bl_rt_, nullptr, nullptr, nullptr, &bl_surf_[k], nullptr);
                state_forget();
                cur_w_ = kBlW;
                cur_h_ = 2 * kBlH;
                bl_region(0);
                bl_vpass(bloomqv_v_, bloomqv_vp_, bloomqv_f_, "src", bla_tex_, nullptr, nullptr, "d", dq, nullptr);
                bl_region(kBlH);
                bl_vpass(bloompv_v_, bloompv_vp_, bloompv_f_, "q", bl_q_[j], "p", &bl_p_[j], "c", dp, bp);
                gt_kick(false);
                bl_end_scene(kScBlur2, &bl_surf_[k], 2 * kBlH);
                bl_cur_ = k;
                bl_scenes_ += 2;
            } else {
            sceGxmBeginScene(ctx_, 0, bl_rt_, nullptr, nullptr, nullptr, &bl_surf_[0], nullptr);
            state_forget();
            cur_w_ = kBlW;
            cur_h_ = kBlH;
            set_full_viewport();
            bl_vpass(bloomqv_v_, bloomqv_vp_, bloomqv_f_, "src", bla_tex_, nullptr, nullptr, "d", dq, nullptr);
            gt_kick(false);
            bl_end_scene(kScBlur2, &bl_surf_[0], kBlH);
            const int j = bl_cur_, k = 1 - j;
            sceGxmBeginScene(ctx_, 0, bl_rt_, nullptr, nullptr, nullptr, &bl_surf_[1 + k], nullptr);
            state_forget();
            set_full_viewport();
            bl_vpass(bloompv_v_, bloompv_vp_, bloompv_f_, "q", bl_q_[0], "p", &bl_p_[j], "c", dp, bp);
            gt_kick(false);
            bl_end_scene(kScBlur3, &bl_surf_[1 + k], kBlH);
            bl_cur_ = k;
            bl_scenes_ += 3;
            }
        } else if (bl_env_ == 2) {   // one scene into buffer k: Q (top) from this frame, P (bottom) from buffer j's Q and P
            const int j = bl_cur_, k = 1 - j;
            sceGxmBeginScene(ctx_, 0, bl_rt_, nullptr, nullptr, nullptr, &bl_surf_[k], nullptr);
            state_forget();
            cur_w_ = kBlW;
            cur_h_ = 2 * kBlH;
            bl_region(0);
            bl_pass(bloomq_f_, src, nullptr, bq, cq);
            bl_region(kBlH);
            // (the first update: buffer j's Q is not this run's; P = blur of it is black or stale for one frame)
            bl_pass(bloomp_f_, bl_q_[j], &bl_p_[j], bp, cq);
            gt_kick(false);
            bl_end_scene(kScBlur2, &bl_surf_[k], 2 * kBlH);
            bl_cur_ = k;
            bl_scenes_ += 1;
        } else {
            sceGxmBeginScene(ctx_, 0, bl_rt_, nullptr, nullptr, nullptr, &bl_surf_[0], nullptr);   // Q
            state_forget();
            cur_w_ = kBlW;
            cur_h_ = kBlH;
            set_full_viewport();
            bl_pass(bloomq_f_, src, nullptr, bq, cq);
            gt_kick(false);
            bl_end_scene(kScBlur2, &bl_surf_[0], kBlH);
            const int j = bl_cur_, k = 1 - j;   // P: from P j into P k
            sceGxmBeginScene(ctx_, 0, bl_rt_, nullptr, nullptr, nullptr, &bl_surf_[1 + k], nullptr);
            state_forget();
            set_full_viewport();
            bl_pass(bloomp_f_, bl_q_[0], &bl_p_[j], bp, cq);
            gt_kick(false);
            bl_end_scene(kScBlur3, &bl_surf_[1 + k], kBlH);
            bl_cur_ = k;
            bl_scenes_ += 2;
        }
        live_pass_ = lp;
        cur_w_ = kW;
        cur_h_ = kH;
        bl_valid_ = true;
        ++bl_updates_;
        bl_ns_ += now_ns() - t0;
        if (bl_stats_ > 0 && bl_seen_++ % std::uint64_t(bl_stats_) == 0) bl_stat();
    }
    // a bloom scene's end: notified and timed with B3VITA_GPU_SCENETIME (the blur chain's labels), else plain
    void bl_end_scene(int label, const SceGxmColorSurface* cs, int h) {
        if (sc_on_) sc_meta(label, bl_rt_, cs, nullptr, kBlW, h);
        const bool was = sc_chain_live_;
        sc_chain_live_ = true;
        sc_end_blur(label);
        sc_chain_live_ = was;
    }
    const SceGxmTexture& bl_glow() const { return bl_p_[bl_cur_]; }
    bool bl_drawn() const { return bl_draw_ && bl_valid_ && bl_present_; }
    // scene_pass's copy of the 3D with the glow in it (in place of copy_f); false: not this frame
    bool bl_copy(const SceGxmTexture* scene) {
        if (!bl_drawn() || !scene) return false;
        SceGxmFragmentProgram* f = fragment_program(copy_bloom_f_, fsq_v_, BlendKey{});
        if (!f) return false;
        const float g[4] = {bl_int_, 0, 0, 0};
        set_vp(fsq_vp_);
        set_fp(f);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        bind_tex(copy_bloom_f_, "scene", *scene);
        bind_tex(copy_bloom_f_, "glow", bl_glow());
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;
        bl_set(fb, copy_bloom_f_, "g", g);
        set_stream(corners_);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
        ++bl_copy_;
        return true;
    }
    // zb_fold_draw with the glow (copy_blur_bloom_f); false: not this frame
    bool bl_fold(const SceGxmTexture& scene) {
        if (!bl_drawn()) return false;
        SceGxmFragmentProgram* f = fragment_program(copy_blur_bloom_f_, fsq_v_, BlendKey{});
        if (!f) return false;
        const float a[4] = {0, zb_.amount, zb_.colour, bl_int_};
        set_vp(fsq_vp_);
        set_fp(f);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        bind_tex(copy_blur_bloom_f_, "scene", scene);
        bind_tex(copy_blur_bloom_f_, "blur", zb_tex_[1]);
        bind_tex(copy_blur_bloom_f_, "glow", bl_glow());
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;
        bl_set(fb, copy_blur_bloom_f_, "a", a);
        set_stream(corners_);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
        ++bl_fold_;
        return true;
    }
    // B3VITA_GXM_BLOOM_STATS: P read back after the GPU is done (a measurement)
    void bl_stat() {
        sceGxmFinish(ctx_);
        const unsigned stride = align_up(unsigned(kBlW), 8u);
        const std::uint8_t* p = static_cast<const std::uint8_t*>(bl_mem_[bl_env_ == 2 ? bl_cur_ : 1 + bl_cur_].base);
        if (bl_env_ == 2) p += std::size_t(4u * stride * unsigned(kBlH));
        int mx = 0;
        std::size_t lit = 0, hi = 0;
        double sum = 0;
        for (int y = 0; y < kBlH; ++y)
            for (int x = 0; x < kBlW; ++x) {
                const std::uint8_t* q = p + (std::size_t(y) * stride + std::size_t(x)) * 4;
                const int m = std::max({int(q[0]), int(q[1]), int(q[2])});
                mx = std::max(mx, m);
                lit += m > 8;
                hi += m > 128;
                sum += (int(q[0]) + int(q[1]) + int(q[2])) / 3.0;
            }
        const double n = double(kBlW) * kBlH;
        ++bl_stat_n_;
        std::printf("[b3gfx] FX-1 bloom P (update %llu, VBlank %lu): max %d, texels > 8: %.1f %%, > 128: %.1f %%, mean %.2f (of 255); c %.3f k "
                    "%.3f %.3f %.3f intensity %.3f keep %.3f renders %.2f mode %d\n", (unsigned long long)bl_updates_,
                    static_cast<unsigned long>(b3vita_vblank()), mx, 100.0 * double(lit) / n, 100.0 * double(hi) / n, sum / n, double(bl_.c),
                    double(bl_.k1), double(bl_.k2), double(bl_.k3), double(bl_int_), double(bl_.keep), double(bl_.renders), bl_.mode);
        std::fflush(stdout);
    }
    void bl_line() {   // every 300 frames
        if (bl_env_ <= 0 || !bl_seen_any()) return;
        const double f = double(std::max<std::uint64_t>(1, bl_frames_));
        std::printf("[b3gfx] FX-1 bloom (B3VITA_GXM_BLOOM %d): %llu frames with the glow (%llu copies, %llu folds), %llu updates (%llu scenes, "
                    "%llu restarts), CPU %.3f ms an update; mean c %.3f intensity %.3f keep %.3f\n", bl_env_, (unsigned long long)bl_frames_,
                    (unsigned long long)bl_copy_, (unsigned long long)bl_fold_, (unsigned long long)bl_updates_, (unsigned long long)bl_scenes_,
                    (unsigned long long)bl_restarts_, bl_updates_ ? double(bl_ns_) / 1e6 / double(bl_updates_) : 0.0, bl_c_sum_ / f,
                    bl_int_sum_ / f, bl_keep_sum_ / f);
        bl_frames_ = bl_updates_ = bl_scenes_ = bl_restarts_ = bl_ns_ = bl_copy_ = bl_fold_ = 0;
        bl_keep_sum_ = bl_int_sum_ = bl_c_sum_ = 0;
    }
    bool bl_seen_any() const { return bl_frames_ || bl_updates_; }
