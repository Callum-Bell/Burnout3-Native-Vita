    // ==== The blurred frame's present copy as centre + ring (B3VITA_GPU_BLURRING=1, default 0) ====
    // (included in the GXM backend's class body; reuses BLURONE's block selection)
    // copy_blur_f's t = blur.a x amount, and the blur buffer's alpha is the radial mask, so where every mask texel the
    // composite can reach is 0 the fold returns the copy's own bytes. On: a radial blur's present draws, in the same scene with
    // no blend, copy_f.cg over the 32 x 32 blocks where the mask is provably 0 and copy_blur_f only over the rest (the ring);
    // every pixel is written once. The directional blur (no mask) keeps the full-screen fold.
    // B3VITA_GPU_BLURRING_VERIFY=<n> (default 1): the fold whole against the split, offscreen at 960; any differing byte turns
    // it off.
    const int br_env_ = hv_env_i("B3VITA_GPU_BLURRING", 0);
    const int br_verify_n_ = std::max(0, hv_env_i("B3VITA_GPU_BLURRING_VERIFY", 1));
    int br_state_ = 0;   // 0 not checked yet, 1 checked, 2 off
    bool br_go_ = false;   // this frame's present: split
    std::uint16_t* br_idx_[kBoRing] = {};   // the centre's blocks (a ring of index lists)
    unsigned br_nidx_ = 0;
    const std::uint16_t* br_cur_idx_ = nullptr;
    int br_ncentre_ = 0;
    std::uint64_t br_seen_ = 0, br_folds_ = 0, br_split_ = 0, br_centre_ = 0, br_checks_ = 0, br_bad_ = 0;

    // zb_chain, after the chain's scenes (between scenes: a mask read-back is its own scene): this frame's split
    void br_prepare() {
        br_go_ = false;
        if (br_env_ != 1 || br_state_ == 2 || !zb_.on || !zb_.radial || !zb_fold_ || !copy_f_.prog || !copy_blur_f_.prog || bl_draw_) return;   // (FX-1: not with the bloom)
        bo_select();   // (bo_sel_: 1 = a block the composite may change)
        if (bo_all_ || !bo_grid_ || bo_nsel_ >= kBoBlocks) return;
        if (!br_idx_[0])
            for (int k = 0; k < kBoRing; ++k) br_idx_[k] = static_cast<std::uint16_t*>(pool_fixed(unsigned(2 * 6 * kBoBlocks)));
        std::uint16_t* idx = br_idx_[frames_ % kBoRing];
        if (!idx) return;
        unsigned n = 0;
        br_ncentre_ = 0;
        for (int by = 0; by < kBoBy; ++by)
            for (int bx = 0; bx < kBoBx; ++bx) {
                if (bo_sel_[by * kBoBx + bx]) continue;
                ++br_ncentre_;
                const std::uint16_t c0 = std::uint16_t(by * (kBoBx + 1) + bx), c1 = std::uint16_t(c0 + 1), c2 = std::uint16_t(c0 + kBoBx + 1),
                                    c3 = std::uint16_t(c2 + 1);
                idx[n++] = c0; idx[n++] = c1; idx[n++] = c2;
                idx[n++] = c1; idx[n++] = c3; idx[n++] = c2;
            }
        br_nidx_ = n;
        br_cur_idx_ = idx;
        br_go_ = true;
        if (br_verify_n_ > 0 && (br_state_ == 0 || (br_verify_n_ > 1 && br_seen_ % std::uint64_t(br_verify_n_) == 0))) br_verify();
        else if (br_state_ == 0) br_state_ = 1;
        ++br_seen_;
        if (br_state_ == 2) br_go_ = false;
    }
    // the centre (copy_f x 1) and the ring (copy_blur_f, zb_fold_draw's uniforms) over their blocks
    void br_draw(const SceGxmTexture& scene) {
        const float one[4] = {1, 0, 0, 0};
        set_vp(fsq_vp_);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        if (br_nidx_) {
            SceGxmFragmentProgram* f = fragment_program(copy_f_, fsq_v_, BlendKey{});
            if (f) {
                set_fp(f);
                bind_tex(copy_f_, "scene", scene);
                void* fb = nullptr;
                reserve_f(&fb);
                fu_ok_ = false;
                set(fb, copy_f_, "scale", one, 4);
                set_stream(bo_grid_);
                sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, br_cur_idx_, br_nidx_);
            }
        }
        if (bo_nidx_ && bo_cur_idx_) {
            SceGxmFragmentProgram* f = fragment_program(copy_blur_f_, fsq_v_, BlendKey{});
            if (f) {
                const float a[4] = {0, zb_.amount, zb_.colour, 0};
                set_fp(f);
                bind_tex(copy_blur_f_, "scene", scene);
                bind_tex(copy_blur_f_, "blur", zb_tex_[1]);
                void* fb = nullptr;
                reserve_f(&fb);
                fu_ok_ = false;
                set(fb, copy_blur_f_, "a", a, 4);
                set_stream(bo_grid_);
                sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, bo_cur_idx_, bo_nidx_);
            }
        }
    }
    // zb_fold_copy: the fold as centre + ring when this frame's selection allows (the present at the screen's size)
    void br_fold(const SceGxmTexture& scene) {
        ++br_folds_;
        if (br_go_ && cur_w_ == kW && cur_h_ == kH) {
            br_draw(scene);
            ++br_split_;
            br_centre_ += unsigned(br_ncentre_);
        } else zb_fold_draw(scene);
        br_go_ = false;
    }
    // the check: offscreen at 960, the whole fold against the split, from this frame's 3D and blur buffer
    void br_verify() {
        Off* o = offscreen_target(kW, kH);
        if (!o) {
            if (br_state_ == 0) {
                br_state_ = 2;
                std::printf("[b3gfx] BLUR-RING check frame %llu: NOT CHECKED (no offscreen target): off\n", (unsigned long long)frames_);
                std::fflush(stdout);
            }
            return;
        }
        const int w = kW, h = kH;
        const std::size_t bytes = std::size_t(o->stride) * std::size_t(h) * 4;
        std::vector<std::uint8_t> ref, got;
        const bool lp = live_pass_;
        live_pass_ = false;
        auto pass = [&](bool split, std::uint8_t fill, std::vector<std::uint8_t>& out) {
            std::memset(o->out.base, fill, bytes);   // (a pass that wrote nothing cannot match)
            sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->out_surf, nullptr);
            state_forget();
            cur_w_ = w;
            cur_h_ = h;
            set_full_viewport();
            if (split) br_draw(low_.tex);
            else zb_fold_draw(low_.tex);
            sceGxmEndScene(ctx_, nullptr, nullptr);
            sceGxmFinish(ctx_);
            out.resize(std::size_t(w) * h * 4);
            const std::uint8_t* src = static_cast<const std::uint8_t*>(o->out.base);
            for (int y = 0; y < h; ++y) std::memcpy(out.data() + std::size_t(y) * w * 4, src + std::size_t(y) * o->stride * 4, std::size_t(w) * 4);
        };
        pass(false, 0x5A, ref);
        pass(true, 0xA5, got);
        pre_offscreen_done();
        live_pass_ = lp;
        cur_w_ = kW;
        cur_h_ = kH;
        std::size_t cn = 0, rn = 0;
        int maxd = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const bool ring = bo_sel_[std::min(y / kBoBs, kBoBy - 1) * kBoBx + std::min(x / kBoBs, kBoBx - 1)] != 0;
                for (int ch = 0; ch < 4; ++ch) {
                    const std::size_t i = (std::size_t(y) * w + x) * 4 + ch;
                    const int d = std::abs(int(ref[i]) - int(got[i]));
                    if (!d) continue;
                    maxd = std::max(maxd, d);
                    if (ring) ++rn;
                    else ++cn;
                }
            }
        ++br_checks_;
        const bool bad = cn + rn > 0;
        br_bad_ += bad;
        br_state_ = bad ? 2 : 1;
        std::printf("[b3gfx] BLUR-RING check (B3VITA_GPU_BLURRING_VERIFY %d) frame %llu (amount %.3f, centre (%.3f, %.3f), radius (%.3f, %.3f)): "
                    "centre %d of %d blocks; centre %zu bytes differ, ring %zu bytes differ (max %d): %s\n",
                    br_verify_n_, (unsigned long long)frames_, double(zb_.amount), double(zb_.centre[0]), double(zb_.centre[1]), double(zb_.radius[0]),
                    double(zb_.radius[1]), br_ncentre_, kBoBlocks, cn, rn, maxd, bad ? "DIFFERS: off for the run" : "identical");
        std::fflush(stdout);
    }
    void br_line() {   // every 300 frames
        if (br_env_ != 1 || !br_folds_) return;
        const double s = double(std::max<std::uint64_t>(br_split_, 1));
        std::printf("[b3gfx] BLUR-RING (B3VITA_GPU_BLURRING 1%s): %llu of %llu folded presents split; centre blocks mean %.1f of %d (%.2f of the "
                    "screen); mask reads %llu; checks %llu (%llu differed)\n",
                    br_state_ == 2 ? ", OFF for the run" : "", (unsigned long long)br_split_, (unsigned long long)br_folds_, double(br_centre_) / s,
                    kBoBlocks, double(br_centre_) / s / kBoBlocks, (unsigned long long)bo_mask_reads_, (unsigned long long)br_checks_,
                    (unsigned long long)br_bad_);
        std::fflush(stdout);
        br_folds_ = br_split_ = br_centre_ = 0;
    }
