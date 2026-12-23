    // ==== Post-fog effects at reduced size (B3NATIVE_FX_HALFRES; optional, not exact; 0: nothing compiled or allocated) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: init (hr_compile before the variant worker, hr_make), scene_pass
    // (hr_pick after the bucket walk; phase 5: hr_phase5).
    // B3NATIVE_FX_HALFRES=<bits> (1 particles, 2 popcorn, 4 sparks): on a crash frame (B3NATIVE_FX_HALFRES_ALL=1: every race
    // frame) drawn as the 960 one scene, the post-fog run of those effect draws goes into a layer of 1/div size
    // (B3NATIVE_FX_HALFRES_DIV, 2..4, default 2) composited at the run's place:
    //   scene A  the frame into the display buffer up to the run, with its own force-stored linear DF32 depth;
    //   scene P  the layer cleared to (0, 0, 0, 1); each draw with its colour blend and the same destination factor on alpha,
    //            so the layer holds C (premultiplied colour) and T (what is left of the frame); depth tested in fxhalf_f.cg
    //            against scene A's stored depth;
    //   scene B  the display buffer again (colour loaded; depth only if needed): Cd = C + T x Cd, then the rest as normal.
    // Pays only for frames with much smoke (the reload is costly): B3NATIVE_FX_HALFRES_MINTRI=<n>. The run ends at a post-fog
    // draw that is not such an effect. B3NATIVE_FX_HALFRES_WPOSY=1: fxhalf_f.cg's WPOS read bottom-up.
    // Memory once at init, CDRAM only (refused: off): the linear depth 2040 KB, the layer 510 KB and its target. The CPU never
    // writes it; A, P, B run in order in one frame. Not with the PUNCH 3 stencil, FRAMEUB, replay / reprojection, probes,
    // CRASHSPLIT slots, B3VITA_GXM_FAST=0. Start check: the first stored depth read back (every sample in [0, 1], some non-zero).
    const int hr_env_ = [] { const char* e = std::getenv("B3NATIVE_FX_HALFRES"); return e && *e ? std::clamp(std::atoi(e), 0, 7) : 0; }();
    const int hr_div_ = [] { const char* e = std::getenv("B3NATIVE_FX_HALFRES_DIV"); return e && *e ? std::clamp(std::atoi(e), 2, 4) : 2; }();
    const bool hr_all_ = [] { const char* e = std::getenv("B3NATIVE_FX_HALFRES_ALL"); return e && *e == '1'; }();
    const bool hr_flip_ = [] { const char* e = std::getenv("B3NATIVE_FX_HALFRES_WPOSY"); return e && *e == '1'; }();
    const unsigned hr_mintri_ = [] { const char* e = std::getenv("B3NATIVE_FX_HALFRES_MINTRI"); return e && *e ? unsigned(std::max(0, std::atoi(e))) : 0u; }();
    int hr_state_ = 0;   // 0 not made, 1 ready, 2 off
    bool hr_check_due_ = false, hr_checked_ = false;
    Prog hr_f_[4];   // fxhalf_f.cg: [FX_ATEST * 2 + FX_TEX]
    Block hr_depth_, hr_col_;
    unsigned hr_dstride_ = 0, hr_stride_ = 0;
    SceGxmDepthStencilSurface hr_ds_st_{}, hr_ds_ld_{};   // the same memory: scene A's (force store), scene B's (force load)
    SceGxmTexture hr_ztex_{}, hr_tex_{};
    SceGxmColorSurface hr_surf_{};
    SceGxmRenderTarget* hr_rt_ = nullptr;
    int hr_w_ = 0, hr_h_ = 0;
    std::size_t hr_r0_ = 0, hr_r1_ = 0;   // this frame's run: positions in bucket_[5], inclusive
    float hr_zt_[4] = {}, hr_zt2_[4] = {};
    std::uint64_t hr_seen_ = 0, hr_want_ = 0, hr_split_ = 0, hr_draws_ = 0, hr_carried_ = 0, hr_tris_ = 0;
    std::uint64_t hr_zload_ = 0, hr_znone_ = 0;   // scene B with / without the depth loaded
    std::uint64_t hr_no_run_ = 0, hr_no_state_ = 0, hr_no_proj_ = 0, hr_no_min_ = 0, hr_cut_ = 0, hr_cut_draws_ = 0, hr_bad_ = 0;

    // init, before the variant worker starts (compile's g_source is not shared then)
    void hr_compile() {
        if (hr_env_ <= 0) return;
        for (int k = 0; k < 4; ++k) {
            char defs[64];
            std::snprintf(defs, sizeof defs, "#define FX_ATEST %d\n#define FX_TEX %d\n", k >> 1, k & 1);
            const std::string src = std::string(defs) + kCg_fxhalf_f;
            char name[32];
            std::snprintf(name, sizeof name, "fxhalf_f_%d.cg", k);
            hr_f_[k].prog = compile(name, src.c_str(), false);
            if (!hr_f_[k].prog || sceGxmShaderPatcherRegisterProgram(patcher_, hr_f_[k].prog, &hr_f_[k].id) < 0) {
                hr_state_ = 2;
                std::printf("[b3gfx] RACE-LIMIT WP-8 fx half-res (B3NATIVE_FX_HALFRES %d): %s not compiled / not registered: off\n", hr_env_, name);
                std::fflush(stdout);
                return;
            }
        }
    }
    // init, after make_full / make_reproj: the layer's target and the frame's linear depth, once
    void hr_make() {
        if (hr_env_ <= 0 || hr_state_ == 2) return;
        auto off = [this](const char* why) {
            hr_state_ = 2;
            std::printf("[b3gfx] RACE-LIMIT WP-8 fx half-res (B3NATIVE_FX_HALFRES %d): %s: off\n", hr_env_, why);
            std::fflush(stdout);
        };
        if (!full3d_ || low_.rt != rt_) return off("not the 60 mode's 960 one-scene frame (B3VITA_3D_SCALE / B3NATIVE_PRESENT)");
        if (!fast_) return off("B3VITA_GXM_FAST=0");
        const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        hr_dstride_ = align_up(unsigned(kW), 32u);
        const unsigned drows = align_up(unsigned(kH), 32u);
        GpuTag gt_mem1_fxhalf(kGpuTagOffscreen);   // the census's tag
        if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 4u * hr_dstride_ * drows, RW, hr_depth_))
            return off("no CDRAM for the linear depth");
        if (sceGxmDepthStencilSurfaceInit(&hr_ds_st_, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR, hr_dstride_,
                                          hr_depth_.base, nullptr) < 0 ||
            sceGxmTextureInitLinearStrided(&hr_ztex_, hr_depth_.base, SCE_GXM_TEXTURE_FORMAT_F32_R, unsigned(kW), unsigned(kH), 4u * hr_dstride_) < 0)
            return off("the linear depth surface / its texture refused");
        sceGxmDepthStencilSurfaceSetBackgroundDepth(&hr_ds_st_, 0.0f);
        hr_ds_ld_ = hr_ds_st_;
        sceGxmDepthStencilSurfaceSetForceStoreMode(&hr_ds_st_, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
        sceGxmDepthStencilSurfaceSetForceLoadMode(&hr_ds_ld_, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
        sceGxmTextureSetMinFilter(&hr_ztex_, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&hr_ztex_, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetUAddrMode(&hr_ztex_, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&hr_ztex_, SCE_GXM_TEXTURE_ADDR_CLAMP);
        hr_w_ = int(kW) / hr_div_;
        hr_h_ = int(kH) / hr_div_;
        hr_stride_ = align_up(unsigned(hr_w_), 8u);
        if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 4u * hr_stride_ * unsigned(hr_h_), RW, hr_col_)) return off("no CDRAM for the layer");
        if (sceGxmColorSurfaceInit(&hr_surf_, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                   SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(hr_w_), unsigned(hr_h_), hr_stride_, hr_col_.base) < 0 ||
            sceGxmTextureInitLinearStrided(&hr_tex_, hr_col_.base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, unsigned(hr_w_), unsigned(hr_h_), 4u * hr_stride_) < 0)
            return off("the layer's surface / texture refused");
        sceGxmTextureSetMinFilter(&hr_tex_, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&hr_tex_, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetUAddrMode(&hr_tex_, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&hr_tex_, SCE_GXM_TEXTURE_ADDR_CLAMP);
        SceGxmRenderTargetParams rp{};
        rp.width = std::uint16_t(hr_w_);
        rp.height = std::uint16_t(hr_h_);
        rp.scenesPerFrame = 1;
        rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rp.driverMemBlock = -1;
        if (create_rt(rp, &hr_rt_, "fxhalf", true) < 0 || !hr_rt_) {
            hr_rt_ = nullptr;
            return off("the layer's render target refused");
        }
        hr_state_ = 1;
        std::printf("[b3gfx] RACE-LIMIT WP-8 fx half-res (B3NATIVE_FX_HALFRES %d: %s%s%s; NOT exact, owner option): on: the layer %dx%d (1/%d), "
                    "%s frames, MINTRI %u, WPOS y %s; CDRAM: depth %u KB + layer %u KB\n",
                    hr_env_, (hr_env_ & 1) ? "particles " : "", (hr_env_ & 2) ? "popcorn " : "", (hr_env_ & 4) ? "sparks" : "", hr_w_, hr_h_,
                    hr_div_, hr_all_ ? "every race" : "crash", hr_mintri_, hr_flip_ ? "bottom-up" : "top-down", hr_depth_.size >> 10,
                    hr_col_.size >> 10);
        std::fflush(stdout);
    }
    // 1: a draw of the chosen classes; 0: another post-fog effect drawn as the track model (rides in the layer); -1: ends the run
    int hr_class(const DrawItem& it) const {
        if (!it.effect || !it.post_fog || it.overlay || it.shading != Shading::kTrack || it.night_light || is_line(it)) return -1;
        const BufferId v = it.vertices;
        if (v == kNone) return 0;
        const auto fx = [](int k) { return BufferId(b3live::g_fx_vb[k].load(std::memory_order_relaxed)); };
        if ((hr_env_ & 1) && v == fx(b3live::kFxVbParticles)) return 1;
        if ((hr_env_ & 2) && v == fx(b3live::kFxVbPopcorn)) return 1;
        if ((hr_env_ & 4) && (v == fx(b3live::kFxVbSparks) || v == fx(b3live::kFxVbSparksHalf))) return 1;
        return 0;
    }
    // the start check: the first split frame's stored depth, read once (its scenes finished)
    void hr_depth_check() {
        hr_check_due_ = false;
        hr_checked_ = true;
        sceGxmFinish(ctx_);
        const float* d = static_cast<const float*>(hr_depth_.base);
        unsigned n = 0, nz = 0, bad = 0;
        float lo = 2.0f, hi = -1.0f;
        for (unsigned y = 0; y < unsigned(kH); y += 4)
            for (unsigned x = 0; x < unsigned(kW); x += 4) {
                const float v = d[std::size_t(y) * hr_dstride_ + x];
                ++n;
                if (!(v >= 0.0f && v <= 1.0f)) {
                    ++bad;
                    continue;
                }
                nz += v > 0.0f;
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
        const bool ok = bad == 0 && nz > 0;
        std::printf("[b3gfx] RACE-LIMIT WP-8 fx half-res: kept depth check: %u samples, %u non-zero, %u outside [0, 1], range %.6f .. %.6f: %s\n", n, nz,
                    bad, double(lo), double(hi), ok ? "ok" : "UNREADABLE: off");
        std::fflush(stdout);
        if (!ok) hr_state_ = 2;
    }
    void hr_log() {
        if (hr_seen_ % 300 != 0) return;
        const double s = hr_split_ ? double(hr_split_) : 1.0;
        std::printf("[b3gfx] RACE-LIMIT WP-8 fx half-res (B3NATIVE_FX_HALFRES %d, 1/%d, cumulative): %llu of %llu one-scene frames split (%llu "
                    "wanted); a split frame %.1f layer draws (%.1f riding along), %.0f triangles; not split: no run %llu, state %llu, "
                    "projection %llu, under MINTRI %llu; runs ended early %llu (%llu draws left at full size), bad draws %llu; the composite's "
                    "scene with the depth loaded %llu, without %llu\n",
                    hr_env_, hr_div_, (unsigned long long)hr_split_, (unsigned long long)hr_seen_, (unsigned long long)hr_want_,
                    double(hr_draws_) / s, double(hr_carried_) / s, double(hr_tris_) / s, (unsigned long long)hr_no_run_,
                    (unsigned long long)hr_no_state_, (unsigned long long)hr_no_proj_, (unsigned long long)hr_no_min_,
                    (unsigned long long)hr_cut_, (unsigned long long)hr_cut_draws_, (unsigned long long)hr_bad_,
                    (unsigned long long)hr_zload_, (unsigned long long)hr_znone_);
    }
    // scene_pass, after the bucket walk, before its BeginScene: does this pass split? (then scene A takes hr_ds_st_)
    bool hr_pick(const FrameParams& fp, const Items& items, SceGxmRenderTarget* rt, SceGxmDepthStencilSurface* ds, SceGxmSyncObject* sync,
                 int w, int h) {
        if (hr_state_ != 1 || !live_pass_ || rt != rt_ || !sync || w != int(kW) || h != int(kH)) return false;
        ++hr_seen_;
        hr_log();
        if (!hr_all_ && !b3live::audio_scene::crash().load(std::memory_order_relaxed)) return false;
        ++hr_want_;
        if (!fast_ || ub_mode_ != 0 || rr_on_ || reproj_draw_ || probe_mode_ != 0 || probe3_ != 0 || skip_phase_ >= 0 || p4_half_ ||
            cg_slot_ != 0 || ds_stencil(ds)) {
            ++hr_no_state_;
            return false;
        }
        if (hr_check_due_) {
            hr_depth_check();
            if (hr_state_ != 1) return false;
        }
        const std::vector<std::uint32_t>& b = bucket_[5];
        std::size_t r0 = b.size();
        for (std::size_t k = 0; k < b.size(); ++k)
            if (hr_class(items[b[k]]) == 1) {
                r0 = k;
                break;
            }
        if (r0 == b.size()) {
            ++hr_no_run_;
            return false;
        }
        std::size_t r1 = r0, stop = b.size();
        for (std::size_t k = r0; k < b.size(); ++k) {
            const int c = hr_class(items[b[k]]);
            if (c < 0) {
                stop = k;
                break;
            }
            if (c == 1) r1 = k;
        }
        unsigned tris = 0, carried = 0;
        for (std::size_t k = r0; k <= r1; ++k) {
            const DrawItem& it = items[b[k]];
            tris += it.index_count / 3;
            carried += hr_class(it) == 0;
        }
        if (tris < hr_mintri_) {
            ++hr_no_min_;
            return false;
        }
        // z_clip = a w_clip + c for the frame's projection (rows 2 and 3 of view_proj, column-major), or no split
        const float* m = fp.view_proj;
        const float r2[4] = {m[2], m[6], m[10], m[14]}, r3[4] = {m[3], m[7], m[11], m[15]};
        int j = 0;
        for (int q = 1; q < 3; ++q)
            if (std::fabs(r3[q]) > std::fabs(r3[j])) j = q;
        bool proj = std::fabs(r3[j]) > 1e-12f;
        const double a = proj ? double(r2[j]) / double(r3[j]) : 0.0;
        for (int q = 0; proj && q < 3; ++q)
            proj = std::fabs(double(r2[q]) - a * double(r3[q])) <= 1e-4 * (std::fabs(double(r2[q])) + std::fabs(a * double(r3[q]))) + 1e-7;
        if (!proj) {
            ++hr_no_proj_;
            return false;
        }
        hr_zt_[0] = float(a);
        hr_zt_[1] = float(double(r2[3]) - a * double(r3[3]));
        hr_zt_[2] = 1.0f / float(kW);
        hr_zt_[3] = 1.0f / float(kH);
        hr_zt2_[0] = float(hr_div_);
        hr_zt2_[1] = hr_flip_ ? 1.0f : 0.0f;
        hr_zt2_[2] = float(hr_h_);
        hr_zt2_[3] = 0.0f;
        for (std::size_t k = stop; k < b.size(); ++k)
            if (hr_class(items[b[k]]) == 1) {
                ++hr_cut_;
                hr_cut_draws_ += b.size() - k;
                break;
            }
        hr_r0_ = r0;
        hr_r1_ = r1;
        ++hr_split_;
        hr_draws_ += r1 - r0 + 1;
        hr_carried_ += carried;
        hr_tris_ += tris;
        return true;
    }
    // one draw of the run into the layer (scene P): the uber mesh_v.cg (the track model) and fxhalf_f.cg
    void hr_draw(const FrameParams& fp, const DrawItem& it, const float ld[3]) {
        if (!it.index_count || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) return;
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (std::size_t(it.first_index + it.index_count) * 4 > ib.cap || !vb.mem || !ib.mem) {
            ++hr_bad_;
            return;
        }
        if ((draw_check_mode() & 1) && !draw_check(it, vb, ib)) return;   // B3VITA_DRAW_CHECK
        const unsigned test = it.gs_test;
        const bool atest = (test & 1u) && ((test >> 12) & 3u) == 0 && ((test >> 1) & 7u) != 1;
        Prog& fprog = hr_f_[(atest ? 2 : 0) + (it.textured ? 1 : 0)];
        const int em = effect_mode(it.gs_alpha);
        const SceGxmBlendFactor dst = em == 0 ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : em == 1 ? SCE_GXM_BLEND_FACTOR_ONE : SCE_GXM_BLEND_FACTOR_ZERO;
        const BlendKey bk = blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_SRC_ALPHA, dst, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, dst);
        SceGxmFragmentProgram* f = fragment_program(fprog, mesh_v_, bk);
        if (!f) {
            ++hr_bad_;
            return;
        }
        set_vp(mesh_vp_);
        set_fp(f);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        Tex& tx = it.texture < textures_.size() ? textures_[it.texture] : white_;
        const bool cl = it.clamp_uv;
        bind_tex(fprog, "tex", sampled(tx, false, cl, cl));
        bind_tex(fprog, "ztex", hr_ztex_);
        void* vu = nullptr;
        reserve_v(&vu);
        const float eye[4] = {fp.eye[0], fp.eye[1], fp.eye[2], 0.0f};
        const float right[4] = {fp.right[0], fp.right[1], fp.right[2], 0.0f};
        const float sun[4] = {fp.to_sun[0], fp.to_sun[1], fp.to_sun[2], 0.0f};
        const float shade[4] = {float(int(it.shading)), float(it.track_type), it.track_param[0], it.track_param[1]};
        const float flags[4] = {fp.no_specular ? 1.0f : 0.0f, it.uv_scroll, 0.0f, 0.0f};
        const float line[4] = {float(cur_w_), float(cur_h_), line_width_, fp.line_far};
        set(vu, mesh_v_, "view_proj", fp.view_proj, 16);
        set(vu, mesh_v_, "model", it.model, 16);
        set(vu, mesh_v_, "eye", eye, 4);
        set(vu, mesh_v_, "right", right, 4);
        set(vu, mesh_v_, "sun", sun, 4);
        set(vu, mesh_v_, "shade", shade, 4);
        set(vu, mesh_v_, "inst", it.instance, 4);
        set(vu, mesh_v_, "flags", flags, 4);
        set(vu, mesh_v_, "line", line, 4);
        void* fu = nullptr;
        reserve_f(&fu);
        const float tint[4] = {it.tint[0], it.tint[1], it.tint[2], it.blend_fix};
        const float gs[4] = {float(it.gs_test), it.textured ? 1.0f : 0.0f, 1.0f, 0.0f};
        set(fu, fprog, "tint", tint, 4);
        set(fu, fprog, "gs", gs, 4);
        set(fu, fprog, "zt", hr_zt_, 4);
        set(fu, fprog, "zt2", hr_zt2_, 4);
        vu_ok_ = 0;   // the context's buffers hold none of draw_item's values now
        fu_ok_ = 0;
        (void)ld;
        set_stream(vb.mem);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, static_cast<const std::uint32_t*>(ib.mem) + it.first_index, it.index_count);
    }
    // scene_pass phase 5 of a split pass (hr_pick true): the draws before the run into scene A, scene A ended, scene P
    // (the layer), scene B begun on the same display buffer (colour loaded, depth force-loaded), the layer composited,
    // the draws after the run; scene_pass goes on with phase 6 and its present in scene B
    void hr_phase5(const FrameParams& fp, const Items& items, const float ld[3], SceGxmRenderTarget* rt, SceGxmColorSurface* cs,
                   SceGxmSyncObject* sync, int w, int h, bool ovz) {
        const std::vector<std::uint32_t>& b = bucket_[5];
        for (std::size_t k = 0; k < hr_r0_ && k < b.size(); ++k) {
            q_draw(fp, items[b[k]], ld);
            if (msf_scene_) msf_tick();
        }
        q_flush(fp, ld);
        sceGxmEndScene(ctx_, nullptr, nullptr);   // scene A: its depth force-stored into hr_depth_
        cur_w_ = hr_w_;
        cur_h_ = hr_h_;
        sceGxmBeginScene(ctx_, 0, hr_rt_, nullptr, nullptr, nullptr, &hr_surf_, nullptr);
        state_forget();
        set_full_viewport();
        const float clear_ct[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        clear(clear_ct);
        for (std::size_t k = hr_r0_; k <= hr_r1_ && k < b.size(); ++k) hr_draw(fp, items[b[k]], ld);
        sceGxmEndScene(ctx_, nullptr, nullptr);   // scene P
        cur_w_ = w;
        cur_h_ = h;
        // scene B: the depth force-loaded only when a draw after the composite tests it (post-fog draws after the run, or a
        // depth-tested 2D draw `ovz`); else no depth surface (nothing in it reads or writes depth: no 2 MB load)
        const bool zb = hr_r1_ + 1 < b.size() || ovz;
        ++(zb ? hr_zload_ : hr_znone_);
        sceGxmBeginScene(ctx_, 0, rt, nullptr, nullptr, sync, cs, zb ? &hr_ds_ld_ : nullptr);
        state_forget();
        set_full_viewport();
        msf_at_ = draws_;
        const BlendKey cb = blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_SRC_ALPHA, SCE_GXM_BLEND_FUNC_ADD,
                                  SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE,
                                  SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B);
        const float one[4] = {1.0f, 0.0f, 0.0f, 0.0f};
        fullscreen(copy_f_, cb, "scale", one, &hr_tex_, false);
        for (std::size_t k = hr_r1_ + 1; k < b.size(); ++k) {
            q_draw(fp, items[b[k]], ld);
            if (msf_scene_) msf_tick();
        }
        if (!hr_checked_) hr_check_due_ = true;
    }
