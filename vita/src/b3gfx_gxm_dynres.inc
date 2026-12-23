    // ==== Dynamic 3D size (B3NATIVE_DYNRES=1; not exact): 960 x 544 or 720 x 408 per frame from the GPU's measured time ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: make_full, res3d_set, res3d_frame, full_line (b3gfx_gxm_full.inc);
    // make_low's width, gpu_watch (dyn_note) and draw_frame after the scenes (dyn_after) in b3gfx_gxm.cpp.
    // Both targets are made at start (the run starts at 960); the kept reprojection depth gets a second 720 surface over the
    // same memory. Controller (top of each frame's scenes, from the GPU busy time by the size each frame was drawn at):
    //   - at 960: p90 of the last B3NATIVE_DYNRES_WIN (20) frames over B3NATIVE_DYNRES_HI (15 ms) -> 720;
    //   - at 720: p90 under B3NATIVE_DYNRES_LO (12.5 ms) for B3NATIVE_DYNRES_UP (60) frames in a row -> 960;
    //   - after a switch none for B3NATIVE_DYNRES_HOLD (60) frames and 1 s; switches only at tick boundaries (an in-between
    //     frame warps / replays a tick frame of its own size);
    //   - B3NATIVE_DYNRES_FORCE=<n>: a switch every n frames regardless (tests).
    // B3NATIVE_DYNRES_CHECK=<n> (default 2): after each of the first n switches the first new-size frame is read back and
    // compared with the same frame drawn fresh offscreen by the same path; more than B3NATIVE_DYNRES_CHECK_TOL (2) a channel
    // keeps 960 for the run.
    static int dyn_env_i(const char* k, int d) { const char* e = std::getenv(k); return e && *e ? std::atoi(e) : d; }
    static float dyn_env_f(const char* k, float d) { const char* e = std::getenv(k); return e && *e ? float(std::atof(e)) : d; }
    const int dyn_on_ = dyn_env_i("B3NATIVE_DYNRES", 0);
    const float dyn_hi_ = dyn_env_f("B3NATIVE_DYNRES_HI", 15.0f);
    const float dyn_lo_ = dyn_env_f("B3NATIVE_DYNRES_LO", 12.5f);
    const int dyn_win_ = std::min(64, std::max(4, dyn_env_i("B3NATIVE_DYNRES_WIN", 20)));
    const int dyn_up_ = std::max(1, dyn_env_i("B3NATIVE_DYNRES_UP", 60));
    const int dyn_hold_ = std::max(60, dyn_env_i("B3NATIVE_DYNRES_HOLD", 60));
    const int dyn_force_ = std::max(0, dyn_env_i("B3NATIVE_DYNRES_FORCE", 0));
    const int dyn_check_ = std::max(0, dyn_env_i("B3NATIVE_DYNRES_CHECK", 2));
    // B3NATIVE_DYNRES_CRASH (needs B3NATIVE_DYNRES=1): 1 = the 3D at 720 while the player's car is crashed and for
    // B3NATIVE_DYNRES_CRASH_HOLD ms (default 1000) after, 960 otherwise; 2 = 720 in crashes, the GPU controller outside them.
    // The switch into a crash is not held; back to 960 only at a tick boundary after the hold.
    const int dyn_crash_ = std::max(0, dyn_env_i("B3NATIVE_DYNRES_CRASH", 0));
    const int dyn_crash_hold_ms_ = std::max(0, dyn_env_i("B3NATIVE_DYNRES_CRASH_HOLD", 1000));
    std::uint64_t dyn_crash_ns_ = 0, dyn_crash_fr_ = 0, dyn_crash_fr720_ = 0;
    int dyn_make_w_ = 0;        // make_low's width while dyn_make720 runs (0: low_w_)
    bool dyn_ready_ = false;    // both targets made: switching allowed
    bool dyn_o5_ = false;       // the 720 target's O5 present surfaces made
    bool dyn_prepped_ = false;  // the kept depth's 720 surface made (or no reprojection)
    bool dyn_locked_ = false;   // a check differed: 960 for the run
    SceGxmDepthStencilSurface dyn_rpds_[2] = {};
    SceGxmTexture dyn_rpdtex_[2] = {};
    unsigned dyn_rpstride_[2] = {};
    // the watch thread's busy times (single producer: gpu_watch; single consumer: dyn_frame)
    struct DynRing {
        std::uint64_t k[128] = {}, ns[128] = {};
        std::uint8_t fl[128] = {};   // 1 measured (true GPU time), 2 GPU-bound
        std::atomic<unsigned> head{0}, tail{0};
        void push(std::uint64_t kk, std::uint64_t v, std::uint8_t f = 0) {
            const unsigned h = head.load(std::memory_order_relaxed);
            if (h - tail.load(std::memory_order_acquire) >= 128) return;   // full: dropped
            k[h % 128] = kk;
            ns[h % 128] = v;
            fl[h % 128] = f;
            head.store(h + 1, std::memory_order_release);
        }
        bool pop(std::uint64_t& kk, std::uint64_t& v, std::uint8_t* f = nullptr) {
            const unsigned t = tail.load(std::memory_order_relaxed);
            if (t == head.load(std::memory_order_acquire)) return false;
            kk = k[t % 128];
            v = ns[t % 128];
            if (f) *f = fl[t % 128];
            tail.store(t + 1, std::memory_order_release);
            return true;
        }
    } dyn_ring_;
    // controller state (render thread)
    float dyn_w_[64] = {};          // the window: the last dyn_win_ busy times (ms) at the current size
    int dyn_wn_ = 0, dyn_wi_ = 0;
    int dyn_under_ = 0;             // at 720: frames in a row with the window's p90 under LO
    int dyn_wish_ = -1;             // the size wanted at the next boundary (-1 none)
    std::uint64_t dyn_at_frames_ = 0, dyn_at_ns_ = 0;   // frames / the time since the last switch (or the start)
    std::uint64_t dyn_switch_k_ = 0;   // frames submitted from this notification number on are at res_cur_
    int dyn_prev_ = 1;              // ... and before it at this size
    int dyn_check_left_ = 0;
    bool dyn_check_due_ = false;
    std::uint64_t dyn_switches_ = 0, dyn_to_[2] = {}, dyn_waited_ = 0;   // all switches, by target size, wishes held by in-between frames
    // the 300-frame line's window
    std::uint64_t dyn_fr_[2] = {}, dyn_sized_[2] = {}, dyn_sw_win_[2] = {};
    std::vector<float> dyn_ms_[2];
    // the controller's p90 every WIN frames (non-overlapping), for the 300-frame line
    std::vector<std::pair<float, int>> dyn_trace_;
    int dyn_trace_n_ = 0;
    unsigned dyn_check_runs_ = 0, dyn_check_bad_ = 0;

    // make_full (b3gfx_gxm_full.inc), before it makes the full-size alias: the 720 target first (as make_low / make_o5
    // make it for B3VITA_3D_SCALE=720), kept in res_tgt_[0]
    void dyn_make720() {
        if ((dyn_on_ <= 0 && dq_env_ < 2) || !full60_ || low_.ok) return;   // (B3VITA_DYNQ 2's level L3)
        dyn_make_w_ = 720;
        make_low();
        dyn_make_w_ = 0;
        if (!low_.ok || low_.w != 720 || low_.h != 408) {
            std::printf("[b3gfx] DYN-1 3D size (B3NATIVE_DYNRES %d): no 720x408 target: off (960 only)\n", dyn_on_);
            std::fflush(stdout);
            low_ = Low{};
            return;
        }
        make_o5();
        dyn_o5_ = o5_ready_;
        o5_ready_ = false;   // (the run starts at 960: O5 only at 720)
        res_tgt_[0] = low_;
        low_ = Low{};
        dyn_ready_ = true;
        dyn_check_left_ = dyn_check_;
        std::printf("[b3gfx] DYN-1 3D size (B3NATIVE_DYNRES %d): 960x544 and 720x408 targets made (720: colour %u KB %s, depth %u KB%s); "
                    "starts at 960; to 720 when the GPU's p90 of %d frames > %.1f ms, back after %d frames under %.1f ms, hold %d frames "
                    "and 1 s; switches at tick boundaries only%s; check after the first %d switches\n",
                    dyn_on_, res_tgt_[0].col.size >> 10, res_tgt_[0].tiled ? "tiled" : "linear", res_tgt_[0].depth.size >> 10,
                    dyn_o5_ ? ", O5ONE present 720x408" : ", O5 off: the 720 3D upscaled into the 960 present", dyn_win_, double(dyn_hi_), dyn_up_,
                    double(dyn_lo_), dyn_hold_, dyn_force_ > 0 ? " (B3NATIVE_DYNRES_FORCE: a switch every n frames)" : "", dyn_check_);
        std::fflush(stdout);
    }
    // The kept depth (made by make_reproj at 960 x 544) as a 720 x 408 surface over the same memory; once, at the first
    // frame (make_reproj has run). If it cannot be made with the reprojection on, no switching (the 720 kept tick frame
    // would have no depth surface of its size).
    void dyn_prep() {
        dyn_prepped_ = true;
        if (!rp_.ok) return;
        const Low& s = res_tgt_[0];
        const unsigned w = unsigned(s.w), h = unsigned(s.h), stride = align_up(w, 32u);
        const unsigned need = 4u * stride * align_up(h, 32u), have = rp_.depth.size;
        dyn_rpds_[1] = rp_.ds;
        dyn_rpdtex_[1] = rp_.dtex;
        dyn_rpstride_[1] = rp_.dstride;
        bool ok = need <= have && rp_.dstride == align_up(unsigned(kW), 32u);
        if (ok)
            ok = sceGxmDepthStencilSurfaceInit(&dyn_rpds_[0], SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR, stride,
                                               rp_.depth.base, nullptr) >= 0 &&
                 sceGxmTextureInitLinearStrided(&dyn_rpdtex_[0], rp_.depth.base, SCE_GXM_TEXTURE_FORMAT_F32_R, w, h, 4u * stride) >= 0;
        if (ok) {
            sceGxmDepthStencilSurfaceSetBackgroundDepth(&dyn_rpds_[0], 0.0f);
            sceGxmDepthStencilSurfaceSetForceStoreMode(&dyn_rpds_[0], SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
            sceGxmTextureSetMinFilter(&dyn_rpdtex_[0], SCE_GXM_TEXTURE_FILTER_POINT);
            sceGxmTextureSetMagFilter(&dyn_rpdtex_[0], SCE_GXM_TEXTURE_FILTER_POINT);
            sceGxmTextureSetUAddrMode(&dyn_rpdtex_[0], SCE_GXM_TEXTURE_ADDR_CLAMP);
            sceGxmTextureSetVAddrMode(&dyn_rpdtex_[0], SCE_GXM_TEXTURE_ADDR_CLAMP);
            dyn_rpstride_[0] = stride;
        } else
            dyn_ready_ = false;
        std::printf("[b3gfx] DYN-1 the reprojection's kept depth at 720x408 (rows of %u, %u KB of the 960 surface's %u KB): %s\n", stride,
                    need >> 10, have >> 10, ok ? "made" : "REFUSED: off (960 only)");
        std::fflush(stdout);
    }
    // res3d_set (b3gfx_gxm_full.inc), after low_ / full3d_ moved: the rest of the size's state
    void dyn_size_set(bool full) {
        if (!dyn_ready_) return;
        o5_ready_ = !full && dyn_o5_;
        if (rp_.ok && dyn_rpstride_[0]) {
            const int i = full ? 1 : 0;
            rp_.ds = dyn_rpds_[i];
            rp_.dtex = dyn_rpdtex_[i];
            rp_.dstride = dyn_rpstride_[i];
        }
    }
    // gpu_watch: a frame's busy time (the watch thread)
    void dyn_note(std::uint64_t k, int kind, std::uint64_t busy_ns, std::uint64_t true_ns, unsigned fl) {
        if (dq_on_) {   // the true GPU time and the GPU-bound flag
            if (kind != 7 && (fl & 1u)) dyn_ring_.push(k, true_ns, std::uint8_t(fl));
            return;
        }
        if (dyn_on_ > 0 && full60_ && kind != 7) dyn_ring_.push(k, busy_ns);   // (7: a reprojected in-between frame; constants only here)
    }
    float dyn_p(const float* v, int n, int pct) const {   // nearest rank
        if (n <= 0) return 0.0f;
        float s[64];
        std::copy(v, v + n, s);
        std::sort(s, s + n);
        const int r = (pct * n + 99) / 100;
        return s[std::max(1, std::min(n, r)) - 1];
    }
    // res3d_frame: the top of a frame's scenes (before anything reads low_ / full3d_)
    void dyn_frame(const FrameParams& fp) {
        if (dq_env_ > 0) {   // B3VITA_DYNQ: its own controller; DYN-1's never runs beside it
            if (dq_on_) dq_frame(fp);
            return;
        }
        if (!dyn_ready_) return;
        if (!dyn_prepped_) {
            dyn_prep();
            if (!dyn_ready_) return;
        }
        const int cur = res_cur_;
        for (std::uint64_t k, ns; dyn_ring_.pop(k, ns);) {
            const int at = k >= dyn_switch_k_ ? cur : dyn_prev_;
            const float ms = float(double(ns) / 1e6);
            if (dyn_ms_[at].size() < 4096) dyn_ms_[at].push_back(ms);
            if (at != cur) continue;   // (a frame drawn before the switch: not the new size's)
            dyn_w_[dyn_wi_] = ms;
            dyn_wi_ = (dyn_wi_ + 1) % dyn_win_;
            dyn_wn_ = std::min(dyn_wn_ + 1, dyn_win_);
            if (dyn_wn_ == dyn_win_ && ++dyn_trace_n_ % dyn_win_ == 0 && dyn_trace_.size() < 48)
                dyn_trace_.emplace_back(dyn_p(dyn_w_, dyn_wn_, 90), cur);
            if (dyn_force_ > 0 || dyn_locked_ || dyn_wn_ < dyn_win_) continue;
            const float p90 = dyn_p(dyn_w_, dyn_wn_, 90);
            if (cur == 1) dyn_wish_ = p90 > dyn_hi_ ? 0 : -1;   // (the latest window decides)
            else {
                dyn_under_ = p90 < dyn_lo_ ? dyn_under_ + 1 : 0;
                dyn_wish_ = dyn_under_ >= dyn_up_ ? 1 : -1;
            }
        }
        ++dyn_fr_[cur];
        ++dyn_at_frames_;
        const std::uint64_t now = now_ns();
        if (!dyn_at_ns_) dyn_at_ns_ = now;
        bool crash_go = false;   // the crash rule wants 720 now (not held)
        if (dyn_crash_ > 0 && dyn_force_ == 0) {
            if (fp.player_crashed) dyn_crash_ns_ = now;
            const bool crash = fp.player_crashed || (dyn_crash_ns_ && now - dyn_crash_ns_ < std::uint64_t(dyn_crash_hold_ms_) * 1000000ull);
            if (crash) {
                ++dyn_crash_fr_;
                if (cur == 0) ++dyn_crash_fr720_;
                dyn_wish_ = cur == 1 ? 0 : -1;
                crash_go = cur == 1;
            } else if (dyn_crash_ == 1)
                dyn_wish_ = cur == 0 ? 1 : -1;
        }
        if (dyn_locked_) dyn_wish_ = cur == 1 ? -1 : 1;
        else if (dyn_force_ > 0 && dyn_at_frames_ >= std::uint64_t(dyn_force_)) dyn_wish_ = 1 - cur;
        if (dyn_wish_ < 0 || dyn_wish_ == cur) {
            dyn_wish_ = -1;
            return;
        }
        const bool held = !dyn_locked_ && dyn_force_ == 0 && !crash_go && (dyn_at_frames_ < std::uint64_t(dyn_hold_) || now - dyn_at_ns_ < 1000000000ull);
        if (held) return;
        if (fp.reproj.kind == 2 || fp.replay.kind == 2) {   // an in-between frame: at the next tick frame
            ++dyn_waited_;
            return;
        }
        const int to = dyn_wish_;
        if (!res3d_set(to == 1)) {
            dyn_wish_ = -1;
            return;
        }
        dyn_prev_ = cur;
        dyn_switch_k_ = g_submitted_n_ + 1;
        ++dyn_switches_;
        ++dyn_to_[to];
        ++dyn_sw_win_[to];
        dyn_wish_ = -1;
        dyn_wn_ = dyn_wi_ = dyn_under_ = dyn_trace_n_ = 0;
        dyn_at_frames_ = 0;
        dyn_at_ns_ = now;
        if (dyn_check_left_ > 0) {
            --dyn_check_left_;
            dyn_check_due_ = true;
        }
    }
    // draw_frame, after the frame's scenes were submitted: the count of frames whose 3D size mattered, and the check. `path`:
    // 1 the 960 one scene (mode 4), 2 the 720 one scene (mode 4), 3 the 3D stored then the 2D + present scene (mode 3;
    // `merged` false: mode 2 + present, not checked), 0 the GS frame's two scenes
    void dyn_after(const FrameParams& fp, const Items& items, int rk, bool sized, int path, bool merged) {
        if (!dyn_ready_ && !dq_on_) return;   // (dynamic quality's checks at 960 too)
        if (sized) ++dyn_sized_[res_cur_];
        if (!dyn_check_due_ || !sized || rk == 2 || fp.replay.kind == 2) return;
        if (path == 3 && !merged) return;   // (the next frame)
        dyn_check_due_ = false;
        dyn_check(fp, items, path);
    }
    // The fresh draw takes the live frame's own path (one-scene and two-scene paths are not byte-equal), so a difference is
    // state the switch carried. Up to B3NATIVE_DYNRES_CHECK_TOL a channel is logged "WITHIN TOLERANCE" and does not lock;
    // on any difference the other path is drawn too and compared (logged).
    const int dyn_tol_ = std::max(0, dyn_env_i("B3NATIVE_DYNRES_CHECK_TOL", 2));
    unsigned dyn_check_tol_ = 0;
    struct DynCmp { std::size_t differ = 0, rgb = 0; int maxd = 0, x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1; };
    static DynCmp dyn_cmp(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, int w) {
        DynCmp c;
        for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
            const int d = std::abs(int(a[i]) - int(b[i]));
            if (!d) continue;
            ++c.differ;
            c.rgb += (i & 3) != 3;
            c.maxd = std::max(c.maxd, d);
            const int px = int(i / 4), x = px % w, y = px / w;
            c.x0 = std::min(c.x0, x); c.x1 = std::max(c.x1, x); c.y0 = std::min(c.y0, y); c.y1 = std::max(c.y1, y);
        }
        return c;
    }
    void dyn_check(const FrameParams& fp, const Items& items, int path) {
        const bool small = disp_small_[back_];
        const int w = small ? low_.w : int(kW), h = small ? low_.h : int(kH);
        const unsigned pitch = small ? kO5Pitch : unsigned(kStride);
        const char* what = res_cur_ == 1 ? "960x544" : small ? "720x408 (O5 present)" : "720x408 (upscaled into the 960 present)";
        static const char* const pname[4] = {"two scenes (GS frame + present)", "RES-G1 one scene", "O5ONE one scene", "3D stored + 2D/present scene"};
        Off* o = offscreen_target(w, h);
        Off* o3 = low_.w != w ? offscreen_target(low_.w, low_.h) : o;   // (720 with the 960 present: the 3D at 720)
        if (!o || !o3) {
            std::printf("[b3gfx] DYN-1 check frame %llu: NOT CHECKED (no offscreen target)\n", (unsigned long long)frames_);
            std::fflush(stdout);
            return;
        }
        sceGxmFinish(ctx_);   // (the live frame done: its display buffer is read before it is queued)
        std::vector<std::uint8_t> live(std::size_t(w) * h * 4), ref, two;
        {
            const std::uint8_t* src = static_cast<const std::uint8_t*>(disp_[back_].base);
            for (int y = 0; y < h; ++y) std::memcpy(live.data() + std::size_t(y) * w * 4, src + std::size_t(y) * pitch * 4, std::size_t(w) * 4);
        }
        const bool lp = live_pass_, prep = prep2d_;
        const std::size_t ln = low2d_n_;
        const std::vector<std::uint8_t> k_o2d = o2d_;
        const std::vector<float> k_area = o2d_area_, k_cover = o2d_cover_;
        const std::vector<std::array<float, 4>> k_box = o2d_box_;
        const bool k_uh = under_hidden_;
        auto restore = [&] {   // draw_frame's classify, as the live frame had it
            o2d_ = k_o2d;
            o2d_area_ = k_area;
            o2d_cover_ = k_cover;
            o2d_box_ = k_box;
            under_hidden_ = k_uh;
            prep2d_ = prep;
            low2d_n_ = ln;
            cur_w_ = kW;
            cur_h_ = kH;
        };
        auto draw = [&](int pth, std::vector<std::uint8_t>& out) {
            restore();
            std::memset(o->out.base, 0x5A, std::size_t(o->stride) * std::size_t(h) * 4);   // (a scene that wrote nothing cannot match)
            if (pth == 1 || pth == 2) {   // the one scene (mode 4) with the frame's classify
                scene_pass(o->rt, &o->out_surf, &o->ds, w, h, fp, items, 4, nullptr, nullptr, fp.present_scale);
            } else if (pth == 3) {   // the 3D into a surface of its own, then the 2D + present scene reading it 1:1 / upscaled
                scene_pass(o3->rt, &o3->scene_surf, &o3->ds, low_.w, low_.h, fp, items, 1);
                cur_w_ = kW;
                cur_h_ = kH;
                SceGxmTexture under = o3->scene_tex;   // (sampled as the live frame samples low_.tex: its filters)
                sceGxmTextureSetMinFilter(&under, sceGxmTextureGetMinFilter(&low_.tex));
                sceGxmTextureSetMagFilter(&under, sceGxmTextureGetMagFilter(&low_.tex));
                scene_pass(o->rt, &o->out_surf, &o->ds, w, h, fp, items, 3, &under, nullptr, fp.present_scale);
            } else {   // the whole frame into a GS frame (its own 2D classify), then the present scene
                prep2d_ = false;
                low2d_n_ = 0;
                scene_pass(o->rt, &o->scene_surf, &o->ds, w, h, fp, items);
                sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->out_surf, &o->ds);
                state_forget();
                cur_w_ = kW;
                cur_h_ = kH;
                set_full_viewport();
                const float sc[4] = {fp.present_scale, 0, 0, 0};
                fullscreen(present_f_, BlendKey{}, "scale", sc, &o->scene_tex, false);
                sceGxmEndScene(ctx_, nullptr, nullptr);
            }
            sceGxmFinish(ctx_);
            out.resize(std::size_t(w) * h * 4);
            const std::uint8_t* src = static_cast<const std::uint8_t*>(o->out.base);
            for (int y = 0; y < h; ++y) std::memcpy(out.data() + std::size_t(y) * w * 4, src + std::size_t(y) * o->stride * 4, std::size_t(w) * 4);
        };
        live_pass_ = false;
        draw(path, ref);
        const DynCmp c = dyn_cmp(live, ref, w);
        // the other path (on a difference): two scenes for a one-scene frame (720: O5's), else the one scene
        const int alt = path == 1 ? 0 : path == 2 ? 3 : path == 3 && w == low_.w ? (res_cur_ == 1 ? 1 : 2) : -1;
        DynCmp ca;
        if (c.differ && alt >= 0) {
            draw(alt, two);
            ca = dyn_cmp(live, two, w);
        }
        restore();
        live_pass_ = lp;
        ++dyn_check_runs_;
        const bool tol = c.differ && c.maxd <= dyn_tol_;
        if (c.differ && !tol) {
            ++dyn_check_bad_;
            dyn_locked_ = true;
        }
        dyn_check_tol_ += tol;
        char box[64] = "", alt_txt[192] = "";
        if (c.differ) std::snprintf(box, sizeof box, ", box %d,%d-%d,%d", c.x0, c.y0, c.x1, c.y1);
        if (c.differ && alt >= 0)
            std::snprintf(alt_txt, sizeof alt_txt, "; live vs the %s path: %zu bytes, max %d, box %d,%d-%d,%d", pname[alt], ca.differ, ca.maxd, ca.x0,
                          ca.y0, ca.x1, ca.y1);
        std::printf("[b3gfx] DYN-1 check (B3NATIVE_DYNRES_CHECK %d, TOL %d) frame %llu, the first at %s after switch %llu (%s frame, %s): live vs "
                    "fresh: %s (%zu bytes differ, %zu of them RGB, max %d%s)%s; %u of %u checks over the tolerance, %u within%s\n",
                    dyn_check_, dyn_tol_, (unsigned long long)frames_, what, (unsigned long long)dyn_switches_,
                    fp.reproj.kind == 1 ? "a kept tick" : fp.replay.kind == 1 ? "a recorded tick" : "a plain", pname[path],
                    !c.differ ? "identical" : tol ? "WITHIN TOLERANCE" : "DIFFER", c.differ, c.rgb, c.maxd, box, alt_txt, dyn_check_bad_,
                    dyn_check_runs_, dyn_check_tol_, c.differ && !tol ? ": 960 for the rest of the run" : "");
        std::fflush(stdout);
    }
    void dyn_line() {   // every 300 frames (full_line)
        if (dq_env_ > 0) {   // its own lines
            dq_line();
            return;
        }
        if (!dyn_ready_ && !dyn_switches_) return;
        char part[2][96];
        for (int s = 0; s < 2; ++s) {
            std::vector<float>& v = dyn_ms_[s];
            if (v.empty()) {
                std::snprintf(part[s], sizeof part[s], "none");
                continue;
            }
            std::sort(v.begin(), v.end());
            const std::size_t n = v.size();
            auto rank = [&](int pct) { return v[std::min(n, std::max<std::size_t>(1, (std::size_t(pct) * n + 99) / 100)) - 1]; };
            std::snprintf(part[s], sizeof part[s], "p50 %.2f p90 %.2f max %.1f ms (%zu)", double(rank(50)), double(rank(90)), double(v.back()), n);
            v.clear();
        }
        const std::uint64_t fr = dyn_fr_[0] + dyn_fr_[1];
        std::printf("[b3gfx] DYN-1 3D size (B3NATIVE_DYNRES %d, HI %.1f LO %.1f ms, p90 of %d, up after %d, hold %d%s): %llu frames, at 960 "
                    "%.1f%% (%llu at 960, %llu at 720; size-drawn %llu / %llu); switches this window %llu to 720, %llu to 960 (run: %llu, "
                    "%llu to 720, %llu to 960; held for a tick boundary %llu frames); GPU busy at 960 %s, at 720 %s; now %s%s\n",
                    dyn_on_, double(dyn_hi_), double(dyn_lo_), dyn_win_, dyn_up_, dyn_hold_, dyn_force_ > 0 ? ", FORCE" : "",
                    (unsigned long long)fr, fr ? 100.0 * double(dyn_fr_[1]) / double(fr) : 0.0, (unsigned long long)dyn_fr_[1],
                    (unsigned long long)dyn_fr_[0], (unsigned long long)dyn_sized_[1], (unsigned long long)dyn_sized_[0],
                    (unsigned long long)dyn_sw_win_[0], (unsigned long long)dyn_sw_win_[1], (unsigned long long)dyn_switches_,
                    (unsigned long long)dyn_to_[0], (unsigned long long)dyn_to_[1], (unsigned long long)dyn_waited_, part[1], part[0],
                    res_cur_ == 1 ? "960" : "720", dyn_locked_ ? " (locked at 960: a check over the tolerance)" : dyn_ready_ ? "" : " (off)");
        if (dyn_crash_ > 0)
            std::printf("[b3gfx] PLAY-2 DYN crash rule (B3NATIVE_DYNRES_CRASH %d, hold %d ms): crash frames this window %llu, at 720 %llu\n", dyn_crash_,
                        dyn_crash_hold_ms_, (unsigned long long)dyn_crash_fr_, (unsigned long long)dyn_crash_fr720_);
        dyn_crash_fr_ = dyn_crash_fr720_ = 0;
        dyn_fr_[0] = dyn_fr_[1] = dyn_sized_[0] = dyn_sized_[1] = dyn_sw_win_[0] = dyn_sw_win_[1] = 0;
        if (!dyn_trace_.empty()) {   // what the controller saw ("*": measured at 720)
            std::string t;
            char b[16];
            for (const auto& v : dyn_trace_) {
                std::snprintf(b, sizeof b, " %.1f%s", double(v.first), v.second == 0 ? "*" : "");
                t += b;
            }
            std::printf("[b3gfx] DYN-1 p90 of each %d frames (ms; * at 720; HI %.1f, LO %.1f):%s\n", dyn_win_, double(dyn_hi_), double(dyn_lo_), t.c_str());
            dyn_trace_.clear();
        }
    }

    // ==== Dynamic quality (B3VITA_DYNQ=0|1|2; not exact: the picture changes on GPU-heavy frames, never the game state) ====
    // PLAY takes it from GRAPHICS > VITA > DYNAMIC QUALITY. A ladder of levels:
    //   L0 960x544 one scene, MSAA at B3VITA_MSAA (the normal state)
    //   L1 960x544, MSAA 2X (only with B3VITA_MSAA 4)
    //   L2 960x544, no MSAA (only with MSAA on)
    //   L3 720x408 one scene, no MSAA, the HUD at 720 (B3VITA_DYNQ 2 only; only while the player is crashed)
    // B3VITA_DYNQ_AA=0 leaves L1 / L2 out. Every target is made at init; a refused one removes its level. Not with DYN-1.
    // Signal: the true GPU time a frame and a GPU-bound flag (the first kick came before the previous frame was done and the
    // idle between scenes < B3VITA_DYNQ_IDLE, 0.5 ms). Controller (dyn_frame):
    //   - drop: p75 of the last B3VITA_DYNQ_DROPN (6) GPU-bound frames > B3VITA_DYNQ_TGT (15.0 ms) -> the best lower level
    //     predicted <= B3VITA_DYNQ_DROP (14.5 ms);
    //   - climb: one level after B3VITA_DYNQ_UPN (30) frames with the level above predicted <= B3VITA_DYNQ_UP (13.0 ms) and
    //     B3VITA_DYNQ_UPMS (500) ms since the last switch;
    //   - prediction: the level's EWMA x a cost ratio (prior 4X 1.20, 2X 1.07, none 1.00, 720 0.65, refined by learned EWMAs);
    //   - B3VITA_DYNQ_LEVEL=<n> holds level n; B3VITA_DYNQ_FORCE=<n> steps every n frames.
    // B3VITA_DYNQ_CHECK=<n> (default 2; PLAY 0): dyn_check after the first n switches to a level without MSAA; over the
    // tolerance that level is removed. B3VITA_DYNQ_SHOT_SWITCH=<n>: shots after the first n switches.
    const int dq_env_ = std::min(2, std::max(0, dyn_env_i("B3VITA_DYNQ", 0)));
    const int dq_aa_ = dyn_env_i("B3VITA_DYNQ_AA", 1);
    const float dq_tgt_ = dyn_env_f("B3VITA_DYNQ_TGT", 15.0f);
    const float dq_drop_ = dyn_env_f("B3VITA_DYNQ_DROP", 14.5f);
    const float dq_up_ = dyn_env_f("B3VITA_DYNQ_UP", 13.0f);
    const int dq_upn_ = std::max(1, dyn_env_i("B3VITA_DYNQ_UPN", 30));
    const int dq_upms_ = std::max(0, dyn_env_i("B3VITA_DYNQ_UPMS", 500));
    const int dq_dropn_ = std::min(16, std::max(2, dyn_env_i("B3VITA_DYNQ_DROPN", 6)));
    const std::uint64_t dq_idle_ns_ = std::uint64_t(double(std::max(0.0f, dyn_env_f("B3VITA_DYNQ_IDLE", 0.5f))) * 1e6);
    const int dq_crash_hold_ms_ = std::max(0, dyn_env_i("B3VITA_DYNQ_CRASH_HOLD", 0));
    const int dq_force_ = std::max(0, dyn_env_i("B3VITA_DYNQ_FORCE", 0));
    const int dq_fix_ = dyn_env_i("B3VITA_DYNQ_LEVEL", -1);
    const int dq_check_ = std::max(0, dyn_env_i("B3VITA_DYNQ_CHECK", 2));
    const int dq_shot_sw_ = std::max(0, dyn_env_i("B3VITA_DYNQ_SHOT_SWITCH", 0));
    const int dq_log_n_ = std::max(0, dyn_env_i("B3VITA_DYNQ_LOG", 64));
    // Zoom-blur frames (no MSAA, six scenes) are kept out of the controller: no level can lower a blur's cost.
    // B3VITA_DYNQ_ZBF_SKIP=0: blurred frames filed under their level.
    const int dq_zbf_skip_ = dyn_env_i("B3VITA_DYNQ_ZBF_SKIP", 1);
    bool dq_on_ = false;            // (set at init, before the GPU watch thread starts; never changed after)
    bool dq_ok_[4] = {};            // the levels made
    int dq_lvms_[4] = {};           // each level's MSAA mode (0 none)
    int dq_lv_ = 0;                 // the level frames are drawn at now
    std::uint64_t dq_hk_[8] = {};   // switch history: frames from notification dq_hk_ on are at dq_hl_
    int dq_hl_[8] = {};
    unsigned dq_hn_ = 0;
    float dq_bw_[16] = {};          // the current level's last GPU-bound frames (true GPU ms)
    int dq_bn_ = 0, dq_bi_ = 0;
    float dq_sh_ = 0.0f;            // the current level's recent true GPU ms (EWMA 0.25)
    int dq_shn_ = 0;
    float dq_ew_[4] = {};           // each level's learned true GPU ms (EWMA 0.05)
    std::uint64_t dq_en_[4] = {};
    int dq_upok_ = 0;
    int dq_wish_ = -1;
    char dq_why_[112] = "";
    std::uint64_t dq_sw_ns_ = 0, dq_fr_since_ = 0;
    int dq_check_left_ = 0, dq_check_lv_ = -1, dq_shots_left_ = 0;
    bool dq_crashed_ = false;
    std::uint64_t dq_crash_ns_ = 0, dq_c0_ns_ = 0, dq_cfr_[4] = {}, dq_csw_ = 0;
    unsigned dq_crash_n_ = 0;
    std::uint64_t dq_wfr_[2][4] = {}, dq_rfr_[2][4] = {}, dq_wns_[2][4] = {}, dq_rns_[2][4] = {};   // [driving / crashed][level]
    std::uint64_t dq_last_ns_ = 0;
    int dq_last_ph_ = 0, dq_last_lv_ = 0;
    std::uint64_t dq_sw_ = 0, dq_sw_w_ = 0, dq_swto_[4] = {}, dq_waited_ = 0, dq_meas_w_ = 0, dq_bound_w_ = 0, dq_removed_ = 0, dq_zbf_w_ = 0;
    std::vector<float> dq_gv_[4];   // the window's true GPU ms by level

    // b3gfx_gxm_msaa.inc ms_go: the frame's MSAA mode
    int dq_ms_mode() const { return dq_on_ ? dq_lvms_[dq_lv_] : ms_env_; }
    float dq_cost(int L) const {   // the prior: a frame's GPU cost at each level, relative to 960 without MSAA
        if (L == 3) return 0.65f;
        return dq_lvms_[L] == 4 ? 1.20f : dq_lvms_[L] == 2 ? 1.07f : 1.0f;
    }
    float dq_ratio(int a, int b) const {   // predicted time at level a / time at level b
        const float prior = dq_cost(a) / dq_cost(b);
        if (dq_en_[a] >= 30 && dq_en_[b] >= 30 && dq_ew_[b] > 0.5f)
            return std::min(prior * 1.33f, std::max(prior * 0.75f, dq_ew_[a] / dq_ew_[b]));
        return prior;
    }
    int dq_level_of(std::uint64_t k) const {   // the level a frame (its notification number) was drawn at; -1: too old
        for (unsigned i = 0; i < 8 && i < dq_hn_; ++i) {
            const unsigned j = (dq_hn_ - 1 - i) % 8;
            if (k >= dq_hk_[j]) return dq_hl_[j];
        }
        return -1;
    }
    void dq_name(int L, char* b, std::size_t n) const {
        if (!dq_ok_[L]) std::snprintf(b, n, "L%d none", L);
        else if (L == 3) std::snprintf(b, n, "L3 720x408 O5ONE no MSAA");
        else if (dq_lvms_[L]) std::snprintf(b, n, "L%d 960x544 %dX", L, dq_lvms_[L]);
        else std::snprintf(b, n, "L%d 960x544 no MSAA", L);
    }
    // init, after ms_make (b3gfx_gxm.cpp): the ladder from what init made
    void dq_init() {
        if (dq_env_ <= 0) return;
        const char* off = nullptr;
        if (!full60_ || !full3d_ || !res_tgt_[1].ok) off = "not the 60 mode's 3D at 960";
        else if (dyn_on_ > 0) off = "B3NATIVE_DYNRES (DYN-1) on";
        const bool ms = ms_state_ == 1;
        if (!off) {
            dq_ok_[0] = true;
            dq_lvms_[0] = ms ? ms_env_ : 0;
            dq_ok_[1] = ms && ms_env_ == 4 && ms_rt2_ && dq_aa_ != 0;
            dq_lvms_[1] = 2;
            dq_ok_[2] = ms && dq_aa_ != 0;
            dq_lvms_[2] = 0;
            dq_ok_[3] = dq_env_ >= 2 && dyn_ready_;
            dq_lvms_[3] = 0;
            if (!dq_ok_[1] && !dq_ok_[2] && !dq_ok_[3])
                off = dq_env_ >= 2 ? "no lower level (no MSAA to lower and no 720x408 target)" : "no lower level (B3VITA_MSAA off or B3VITA_DYNQ_AA 0)";
        }
        if (off) {
            dyn_ready_ = false;   // (a 720 target made for it stays unused)
            std::printf("[b3gfx] DYN-3 dynamic quality (B3VITA_DYNQ %d): off: %s\n", dq_env_, off);
            std::fflush(stdout);
            return;
        }
        dq_on_ = true;
        dq_lv_ = 0;
        dq_hk_[0] = 0;
        dq_hl_[0] = 0;
        dq_hn_ = 1;
        dq_check_left_ = dq_check_;
        dq_shots_left_ = dq_shot_sw_;
        SceKernelFreeMemorySizeInfo fi{};
        fi.size = sizeof fi;
        const bool mi = sceKernelGetFreeMemorySize(&fi) >= 0;
        char n[4][40];
        for (int L = 0; L < 4; ++L) dq_name(L, n[L], sizeof n[L]);
        std::printf("[b3gfx] DYN-3 dynamic quality (B3VITA_DYNQ %d, owner option, NOT exact): %s, %s, %s, %s; signal WP-0 true GPU time "
                    "(B3VITA_GPU_TRUE on), GPU-bound = first kick before the frame before's done and idle < %.2f ms; drop: p75 of %d GPU-bound "
                    "frames > %.1f ms -> the best level predicted <= %.1f ms; up one level after %d frames predicted <= %.1f ms and %d ms; L3 "
                    "only while crashed (+%d ms)%s%s; check after %d switches (no-MSAA levels)\n",
                    dq_env_, n[0], n[1], n[2], n[3], double(dq_idle_ns_) / 1e6, dq_dropn_, double(dq_tgt_), double(dq_drop_), dq_upn_,
                    double(dq_up_), dq_upms_, dq_crash_hold_ms_, dq_fix_ >= 0 ? "; B3VITA_DYNQ_LEVEL holds a level" : "",
                    dq_force_ > 0 ? "; B3VITA_DYNQ_FORCE steps the levels" : "", dq_check_);
        std::printf("[b3gfx] DYN-3 memory at init: CDRAM free %u KB, user %u KB, phycont %u KB%s; MSAA depth %u KB (4X; 2X over it), 2X target "
                    "driver %u KB, 720 target colour %u KB + depth %u KB%s\n",
                    mi ? unsigned(fi.size_cdram >> 10) : 0u, mi ? unsigned(fi.size_user >> 10) : 0u, mi ? unsigned(fi.size_phycont >> 10) : 0u,
                    mi ? "" : " (not read)", ms ? unsigned(ms_depth_.size >> 10) : 0u, ms_rt2_ ? ms_rt2drv_kb_ : 0u,
                    dq_ok_[3] ? unsigned(res_tgt_[0].col.size >> 10) : 0u, dq_ok_[3] ? unsigned(res_tgt_[0].depth.size >> 10) : 0u,
                    dq_ok_[3] ? (dyn_o5_ ? ", O5ONE present surfaces over the display buffers" : ", O5 off: the 720 3D upscaled into the 960 present")
                              : "");
        std::fflush(stdout);
    }
    void dq_remove(int L, const char* why) {
        if (L <= 0 || L > 3 || !dq_ok_[L]) return;
        dq_ok_[L] = false;
        ++dq_removed_;
        std::printf("[b3gfx] DYN-3 frame %llu: level L%d removed for the run (%s)\n", (unsigned long long)frames_, L, why);
        std::fflush(stdout);
    }
    bool dq_set(int to, std::uint64_t now, const char* why) {
        const int from = dq_lv_;
        if ((from == 3) != (to == 3) && !res3d_set(to != 3)) {
            if (to == 3) dq_remove(3, "res3d_set refused the 720 target");
            return false;
        }
        dq_lv_ = to;
        dq_hk_[dq_hn_ % 8] = g_submitted_n_ + 1;   // (the frames submitted from now on)
        dq_hl_[dq_hn_ % 8] = to;
        ++dq_hn_;
        ++dq_sw_;
        ++dq_sw_w_;
        ++dq_swto_[to];
        if (dq_crashed_) ++dq_csw_;
        dq_bn_ = dq_bi_ = dq_shn_ = dq_upok_ = 0;
        dq_sw_ns_ = now;
        dq_fr_since_ = 0;
        dyn_check_due_ = false;
        if (dq_check_left_ > 0 && dq_lvms_[to] == 0) {   // (an MSAA frame cannot equal the offscreen fresh draw)
            --dq_check_left_;
            dyn_check_due_ = true;
            dq_check_lv_ = to;
        }
        const unsigned long vb = (unsigned long)b3vita_vblank();
        bool shot = false;
        if (dq_shots_left_ > 0) {   // the first frame at the new level (this frame; draw_frame's shot code takes it at its end)
            --dq_shots_left_;
            shots_.insert(std::upper_bound(shots_.begin(), shots_.end(), vb), vb);
            shot = true;
        }
        if (dq_sw_ <= std::uint64_t(dq_log_n_)) {
            std::printf("[b3gfx] DYN-3 switch %llu frame %llu (VBlank %lu%s): L%d -> L%d (%s); %s\n", (unsigned long long)dq_sw_,
                        (unsigned long long)frames_, vb, shot ? ", shot" : "", from, to, why, dq_crashed_ ? "crashed" : "driving");
            std::fflush(stdout);
        }
        return true;
    }
    // dyn_frame (res3d_frame): the top of a frame's scenes
    void dq_frame(const FrameParams& fp) {
        if (!dyn_prepped_ && dyn_ready_) {   // (L3: the kept depth's 720 surface)
            dyn_prep();
            if (!dyn_ready_) dq_remove(3, "the reprojection's kept depth at 720 refused");
        }
        const std::uint64_t now = now_ns();
        const bool cr = fp.player_crashed;
        if (cr) dq_crash_ns_ = now;
        if (cr && !dq_crashed_) {
            dq_crashed_ = true;
            ++dq_crash_n_;
            std::fill(dq_cfr_, dq_cfr_ + 4, 0ull);
            dq_csw_ = 0;
            dq_c0_ns_ = now;
        } else if (!cr && dq_crashed_) {
            dq_crashed_ = false;
            std::printf("[b3gfx] DYN-3 crash %u: %.2f s, %llu frames: L0 %llu, L1 %llu, L2 %llu, L3 %llu; switches %llu\n", dq_crash_n_,
                        double(now - dq_c0_ns_) / 1e9, (unsigned long long)(dq_cfr_[0] + dq_cfr_[1] + dq_cfr_[2] + dq_cfr_[3]),
                        (unsigned long long)dq_cfr_[0], (unsigned long long)dq_cfr_[1], (unsigned long long)dq_cfr_[2],
                        (unsigned long long)dq_cfr_[3], (unsigned long long)dq_csw_);
        }
        const bool gate = cr || (dq_crash_hold_ms_ > 0 && dq_crash_ns_ && now - dq_crash_ns_ < std::uint64_t(dq_crash_hold_ms_) * 1000000ull);
        if (dq_last_ns_ && now > dq_last_ns_) {   // the frame before's time to its level and phase
            dq_wns_[dq_last_ph_][dq_last_lv_] += now - dq_last_ns_;
            dq_rns_[dq_last_ph_][dq_last_lv_] += now - dq_last_ns_;
        }
        if (dyn_locked_) {   // a check over the tolerance (dyn_check): that level out
            dyn_locked_ = false;
            dq_remove(dq_check_lv_, "the check after its switch DIFFERED over the tolerance");
        }
        // the measured frames (the GPU watch thread's ring)
        std::uint64_t k = 0, ns = 0;
        std::uint8_t fl = 0;
        while (dyn_ring_.pop(k, ns, &fl)) {
            const int at = dq_level_of(k);
            if (at < 0) continue;
            if (fl & 4u) {   // a zoom-blur frame
                ++dq_zbf_w_;
                if (dq_zbf_skip_ > 0) continue;
            }
            const float ms = float(double(ns) / 1e6);
            if (dq_gv_[at].size() < 4096) dq_gv_[at].push_back(ms);
            dq_ew_[at] = dq_en_[at] ? dq_ew_[at] + 0.05f * (ms - dq_ew_[at]) : ms;
            ++dq_en_[at];
            ++dq_meas_w_;
            const bool bound = (fl & 2u) != 0;
            dq_bound_w_ += bound;
            if (at != dq_lv_) continue;   // (a frame submitted before the switch)
            dq_sh_ = dq_shn_++ ? dq_sh_ + 0.25f * (ms - dq_sh_) : ms;
            if (bound) {
                dq_bw_[dq_bi_] = ms;
                dq_bi_ = (dq_bi_ + 1) % dq_dropn_;
                dq_bn_ = std::min(dq_bn_ + 1, dq_dropn_);
            }
            if (dq_fix_ >= 0 || dq_force_ > 0) continue;
            if (dq_bn_ >= dq_dropn_) {   // drop?
                const float p75 = dyn_p(dq_bw_, dq_bn_, 75);
                if (p75 > dq_tgt_) {
                    int pick = -1;
                    for (int L = dq_lv_ + 1; L < 4; ++L) {
                        if (!dq_ok_[L] || (L == 3 && !gate)) continue;
                        pick = L;
                        if (p75 * dq_ratio(L, dq_lv_) <= dq_drop_) break;
                    }
                    if (pick > dq_lv_) {
                        dq_wish_ = pick;
                        std::snprintf(dq_why_, sizeof dq_why_, "p75 %.2f ms of %d GPU-bound > %.1f; predicted %.2f", double(p75), dq_bn_,
                                      double(dq_tgt_), double(p75 * dq_ratio(pick, dq_lv_)));
                        dq_upok_ = 0;
                        continue;
                    }
                }
            }
            int up = -1;   // climb: the next better level
            for (int L = dq_lv_ - 1; L >= 0; --L)
                if (dq_ok_[L]) {
                    up = L;
                    break;
                }
            if (up < 0) continue;
            const float pred = dq_sh_ * dq_ratio(up, dq_lv_);
            dq_upok_ = pred <= dq_up_ ? dq_upok_ + 1 : 0;
            if (dq_upok_ >= dq_upn_ && now - dq_sw_ns_ >= std::uint64_t(dq_upms_) * 1000000ull && dq_wish_ < 0) {
                dq_wish_ = up;
                std::snprintf(dq_why_, sizeof dq_why_, "%d frames with L%d predicted <= %.1f (now %.2f)", dq_upok_, up, double(dq_up_), double(pred));
            }
        }
        // the decision
        int wish = -1;
        const char* why = dq_why_;
        if (dq_fix_ >= 0) {
            if (dq_fix_ < 4 && dq_ok_[dq_fix_]) wish = dq_fix_;   // (L3 too outside crashes: the shots)
            why = "B3VITA_DYNQ_LEVEL";
        } else if (dq_force_ > 0) {
            if (dq_fr_since_ >= std::uint64_t(dq_force_))
                for (int i = 1; i <= 4; ++i) {
                    const int L = (dq_lv_ + i) % 4;
                    if (dq_ok_[L]) {
                        wish = L;
                        break;
                    }
                }
            why = "B3VITA_DYNQ_FORCE";
        } else if (dq_lv_ == 3 && (!gate || !dq_ok_[3])) {   // the crash over (or L3 removed): back to 960 at once
            for (int L = 2; L >= 0; --L)
                if (dq_ok_[L]) {
                    wish = L;
                    break;
                }
            why = dq_ok_[3] ? "the crash over" : "L3 removed";
        } else if (dq_lv_ > 0 && !dq_ok_[dq_lv_]) {   // (a removed level)
            wish = 0;
            why = "its level removed";
        } else if (dq_wish_ >= 0) {
            wish = dq_wish_;
            if (wish == 3 && !gate) wish = -1;   // (the crash ended before it was applied)
        }
        if (wish >= 0 && wish != dq_lv_) {
            const bool sized = (wish == 3) != (dq_lv_ == 3);
            if (sized && (fp.reproj.kind == 2 || fp.replay.kind == 2)) ++dq_waited_;   // (an in-between frame: at the next tick frame)
            else {
                dq_set(wish, now, why);
                dq_wish_ = -1;
            }
        } else if (wish == dq_lv_)
            dq_wish_ = -1;
        const int ph = cr ? 1 : 0;
        ++dq_wfr_[ph][dq_lv_];
        ++dq_rfr_[ph][dq_lv_];
        if (cr) ++dq_cfr_[dq_lv_];
        dq_last_ns_ = now;
        dq_last_ph_ = ph;
        dq_last_lv_ = dq_lv_;
        ++dq_fr_since_;
    }
    void dq_line() {   // every 300 frames (dyn_line)
        if (!dq_on_) return;
        auto row = [](const std::uint64_t (&f)[4], const std::uint64_t (&t)[4], char* b, std::size_t n) {
            std::snprintf(b, n, "L0 %llu (%.1f s), L1 %llu (%.1f s), L2 %llu (%.1f s), L3 %llu (%.1f s)", (unsigned long long)f[0], double(t[0]) / 1e9,
                          (unsigned long long)f[1], double(t[1]) / 1e9, (unsigned long long)f[2], double(t[2]) / 1e9, (unsigned long long)f[3],
                          double(t[3]) / 1e9);
        };
        char wd[160], wc[160], rd[160], rc[160];
        row(dq_wfr_[0], dq_wns_[0], wd, sizeof wd);
        row(dq_wfr_[1], dq_wns_[1], wc, sizeof wc);
        row(dq_rfr_[0], dq_rns_[0], rd, sizeof rd);
        row(dq_rfr_[1], dq_rns_[1], rc, sizeof rc);
        std::printf("[b3gfx] DYN-3 levels (B3VITA_DYNQ %d; TGT %.1f DROP %.1f UP %.1f ms, UPN %d, UPMS %d%s): this window driving %s; crashed %s; "
                    "run driving %s; crashed %s; switches this window %llu, run %llu (to L0 %llu, L1 %llu, L2 %llu, L3 %llu; held for a tick "
                    "boundary %llu frames; levels removed %llu); crashes %u; now L%d\n",
                    dq_env_, double(dq_tgt_), double(dq_drop_), double(dq_up_), dq_upn_, dq_upms_,
                    dq_fix_ >= 0 ? ", LEVEL" : dq_force_ > 0 ? ", FORCE" : "", wd, wc, rd, rc, (unsigned long long)dq_sw_w_,
                    (unsigned long long)dq_sw_, (unsigned long long)dq_swto_[0], (unsigned long long)dq_swto_[1], (unsigned long long)dq_swto_[2],
                    (unsigned long long)dq_swto_[3], (unsigned long long)dq_waited_, (unsigned long long)dq_removed_, dq_crash_n_, dq_lv_);
        char part[4][96];
        for (int L = 0; L < 4; ++L) {
            std::vector<float>& v = dq_gv_[L];
            if (v.empty()) {
                std::snprintf(part[L], sizeof part[L], "none");
                continue;
            }
            std::sort(v.begin(), v.end());
            const std::size_t n = v.size();
            auto rank = [&](int pct) { return v[std::min(n, std::max<std::size_t>(1, (std::size_t(pct) * n + 99) / 100)) - 1]; };
            std::snprintf(part[L], sizeof part[L], "p50 %.2f p90 %.2f max %.1f (%zu)", double(rank(50)), double(rank(90)), double(v.back()), n);
            v.clear();
        }
        std::printf("[b3gfx] DYN-3 GPU true ms by level this window: L0 %s; L1 %s; L2 %s; L3 %s; GPU-bound %llu of %llu measured; learned L0 %.2f "
                    "L1 %.2f L2 %.2f L3 %.2f ms; recent %.2f ms at L%d; zoom-blur frames %llu (%s)\n",
                    part[0], part[1], part[2], part[3], (unsigned long long)dq_bound_w_, (unsigned long long)dq_meas_w_, double(dq_ew_[0]),
                    double(dq_ew_[1]), double(dq_ew_[2]), double(dq_ew_[3]), double(dq_sh_), dq_lv_, (unsigned long long)dq_zbf_w_,
                    dq_zbf_skip_ > 0 ? "not measured, CM-E1" : "measured, B3VITA_DYNQ_ZBF_SKIP 0");
        for (int p = 0; p < 2; ++p)
            for (int L = 0; L < 4; ++L) dq_wfr_[p][L] = dq_wns_[p][L] = 0;
        dq_sw_w_ = dq_meas_w_ = dq_bound_w_ = dq_zbf_w_ = 0;
    }
