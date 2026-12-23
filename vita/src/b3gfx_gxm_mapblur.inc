    // ==== FX-1: the World Tour map's zoom blur (CB3RadialBlur2dObject, B3VITA_GXM_MAPBLUR, default 0) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). The view marks the blur's place in the 2D stage with an overlay item
    // (b3gfx.h kHudBlur2dTest; src/b3replay/hud.h HudBlur2d): the PS2 runs CB3RadialBlur::Render over everything drawn
    // before it (the zooming region map), then draws the rest of the 2D sharp. Here: the frame's 3D and the 2D before the
    // marker into the stored picture (scene_pass mode 1 with low2d_n_ = the marker's place among the overlay items), the
    // zoom blur's chain from it with the marker's params (zb_), then the present scene (mode 3: the copy with the blur
    // folded in, the rest of the 2D, the present).
    const bool md_env_ = [] { const char* e = std::getenv("B3VITA_GXM_MAPBLUR"); return e && *e == '1'; }();
    std::uint64_t md_frames_ = 0, md_seen_ = 0, md_skipped_ = 0;
    double md_amount_sum_ = 0;
    // the frame's marker: its place among the overlay items (-1: none) and the item
    int md_find(const Items& items, const DrawItem** out) const {
        int ord = 0;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const DrawItem& it = items[i];
            if (!it.overlay) continue;
            if (it.gs_test == b3gfx::kHudBlur2dTest && it.index_count == 0) {
                *out = &it;
                return ord;
            }
            ++ord;
        }
        return -1;
    }
    // draw_frame, before the path's choice: true = this frame drawn here (stored picture, blur, present)
    bool md_draw(const FrameParams& fp, const Items& items, int rk) {
        if (!md_env_ || rk != 0) return false;
        const DrawItem* m = nullptr;
        const int ord = md_find(items, &m);
        if (ord < 0 || !m) return false;
        ++md_seen_;
        if (zb_on_ && !zb_made_ && low_.ok) zb_make();
        const float amount = std::min(m->tint[1], 1.0f);
        if (!(m->tint[3] > 0.5f) || !(amount > 0.0f) || !zb_ok_ || !low_.ok || !merge_ok(fp) || o5_on() || ub_mode_ != 0 || m->texture >= textures_.size()) {
            ++md_skipped_;
            return false;
        }
        zb_ = ZbFrame{};   // CB3RadialBlur::Render with the object's params (zb_frame's radial branch)
        float zx = m->model[2], zy = m->model[3];
        for (int k = 0; k < 3; ++k) { zb_.zoom[k][0] = zx; zb_.zoom[k][1] = zy; zx *= zx; zy *= zy; }
        zb_.radial = true;
        zb_.centre[0] = m->model[4];
        zb_.centre[1] = m->model[5];
        zb_.radius[0] = m->model[0];
        zb_.radius[1] = m->model[1];
        zb_.gain = 136.0f / 128.0f;
        zb_.colour = m->tint[0];
        zb_.amount = amount;
        zb_.flip = m->tint[2] > 0.5f;
        zb_.mask = m->texture;
        zb_.on = true;
        // (1) the 3D and the 2D before the marker into the stored picture
        low2d_n_ = std::size_t(ord);
        prep2d_ = true;
        o2d_.clear();
        under_hidden_ = false;
        scene_pass(low_.rt, &low_.surf, &low_.ds, low_.w, low_.h, fp, items, 1);
        // (2) the blur's chain from it
        zb_chain();
        cur_w_ = kW;
        cur_h_ = kH;
        // (3) the present scene: the copy (the blur folded in), the rest of the 2D, the present's x k
        {
            B3PERF_SCOPE(kCmdPresent);
            b3perf::count(b3perf::kPasses);
            scene_pass(rt_, &disp_surf_[back_], &ds_, kW, kH, fp, items, 3, &low_.tex, sync_[back_], fp.present_scale);
            sceGxmPadHeartbeat(&disp_surf_[back_], sync_[back_]);
        }
        zb_draw_ = false;
        low2d_n_ = 0;
        prep2d_ = false;
        ++merged_frames_;
        ++low_frames_;
        ++md_frames_;
        md_amount_sum_ += amount;
        return true;
    }
    void md_line() {   // every 300 frames
        if (!md_env_ || !(md_seen_ || md_frames_)) return;
        std::printf("[b3gfx] FX-1 map blur (B3VITA_GXM_MAPBLUR 1): %llu frames with the marker, %llu drawn (amount mean %.3f), %llu not (off / amount 0 / "
                    "no buffers / path)\n", (unsigned long long)md_seen_, (unsigned long long)md_frames_, md_frames_ ? md_amount_sum_ / double(md_frames_) : 0.0,
                    (unsigned long long)md_skipped_);
        md_seen_ = md_frames_ = md_skipped_ = 0;
        md_amount_sum_ = 0;
    }
