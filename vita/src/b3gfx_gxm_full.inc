    // ==== The 60 mode's 3D at native 960 x 544 ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: low_w_'s default, init (make_full / pf4_selftest), draw_frame
    // (res3d_frame, the one scene, the 300-frame line), make_pal / prep_pal / put_pal (P4), wpb_line (the texture census).
    // The full size is a "low" target of 960 x 544 that is the GS frame itself (no new memory), and:
    //   - an ordinary frame is ONE scene straight into the display buffer (scene_pass mode 4, B3VITA_GPU_FULLONE, default 1):
    //     the 3D, the 2D stage, then x present_scale in the tile; the 2D is drawn at 960 as in the 30 mode;
    //   - a frame that cannot (check failed, depth-tested 2D such as the World Tour globe, present_scale outside (0, 2],
    //     FRAMEUB) takes the two-scene path (mode 0 + the present scene);
    //   - the reprojection works at 960 (a kept tick frame on rp_.ds, then mode 3; in-between frames warp it).
    // B3VITA_GPU_FULLONE_VERIFY (default 1: the first frame; n > 1 also every n-th): offscreen the two-scene and one-scene
    // frames compared byte for byte; a difference keeps two scenes for the run. B3VITA_GPU_FULLONE_CHECK3D (1: 8; n > 1: n):
    // a frame with fewer than n 3D draws (the LOADING band, menus) always takes two scenes, so the check runs on a real 3D frame.
    static int res3d_env_w() {   // B3VITA_3D_SCALE as asked (unset: 960, the full size)
        const char* e = std::getenv("B3VITA_3D_SCALE");
        return e && *e ? std::atoi(e) : 960;
    }
    const bool full60_ = [] {
        const char* pm = std::getenv("B3NATIVE_PRESENT");
        if (!(pm && std::strcmp(pm, "60") == 0)) return false;
        const int w = res3d_env_w();
        return w == 0 || w >= int(kW);
    }();
    const int fullone_ = [] { const char* e = std::getenv("B3VITA_GPU_FULLONE"); return e && *e ? std::atoi(e) : 1; }();
    const int fullone_verify_ = [] { const char* e = std::getenv("B3VITA_GPU_FULLONE_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 1; }();
    const int fullone_chk3d_ = [] {   // the fewest 3D draws a one-scene frame has (0: no gate)
        const char* e = std::getenv("B3VITA_GPU_FULLONE_CHECK3D");
        const int v = e && *e ? std::max(0, std::atoi(e)) : 0;
        return v == 1 ? 8 : v;
    }();
    std::uint64_t chk3d_pre_ = 0, chk3d_post_ = 0;   // 2D-only frames kept two scenes before / after the check
    bool chk3d_said_ = false;
    bool full3d_ = false;     // the run's 60 mode draws its 3D at 960 x 544 (low_ is the GS frame)
    int fullone_state_ = 0;   // 0 not checked yet, 1 checked identical, 2 off (a difference / no offscreen target)
    unsigned fullone_runs_ = 0, fullone_bad_ = 0, fullone_tries_ = 0, fullkept_runs_ = 0, fullkept_bad_ = 0;
    std::uint64_t fullone_frames_ = 0, full_seen_ = 0, full_kept_ = 0;

    // init (after make_low's place, before make_o5 / make_reproj): the full-size 3D target as the GS frame
    void make_full() {
        dyn_make720();   // with B3NATIVE_DYNRES the 720 target too (res_tgt_[0])
        if (!full60_ || low_.ok) return;
        Low& l = low_;
        l.w = int(kW);
        l.h = int(kH);
        l.rt = rt_;
        l.surf = scene_surf_;
        l.ds = ds_;
        l.tex = scene_tex_;   // (the GS frame's own view; the 1:1 copies are point-sampled by o5_present, the warp filters)
        sceGxmTextureSetMinFilter(&l.tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&l.tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
        l.tiled = scene_tiled_;
        l.ok = true;
        full3d_ = true;
        res_tgt_[1] = l;
        res_cur_ = 1;
        std::printf("[b3gfx] RES-G1 3D at %dx%d in the 60 mode (B3VITA_3D_SCALE %d): the GS frame (%s) is the 3D target; one scene into the "
                    "display buffer (B3VITA_GPU_FULLONE %d, check B3VITA_GPU_FULLONE_VERIFY %d, B3VITA_GPU_FULLONE_CHECK3D %d); 2D at 960\n",
                    l.w, l.h, res3d_env_w(), scene_tiled_ ? "tiled" : "linear", fullone_, fullone_verify_, fullone_chk3d_);
        std::fflush(stdout);
    }

    // ---- The dynres hook (960 <-> 720: b3gfx_gxm_dynres.inc) ----
    // The frame's 3D size is chosen once at the top of draw_frame's scenes (res3d_frame), before anything reads low_ /
    // full3d_. res_tgt_[0] is the 720 x 408 target, res_tgt_[1] the full-size alias; res3d_set switches only on tick
    // boundaries (an in-between frame warps the kept tick frame of its own size).
    Low res_tgt_[2];
    int res_cur_ = -1;
    bool res3d_set(bool full) {
        const int want = full ? 1 : 0;
        if (want == res_cur_) return true;
        if (!res_tgt_[want].ok) return false;
        low_ = res_tgt_[want];
        full3d_ = full;
        res_cur_ = want;
        rp_.valid = false;   // (no warp across a size change)
        dyn_size_set(full);   // 720 one-scene path at 720 only, the kept depth's surface of this size
        return true;
    }
    void res3d_frame(const FrameParams& fp) { dyn_frame(fp); }   // B3NATIVE_DYNRES's controller

    // draw_frame: a full-size frame not kept for the reprojection takes no low-size scene (one scene, or the 960 two-scene path)
    bool full_plain(int rk) const { return full3d_ && rk == 0; }
    // draw_frame: this frame may go as one scene (asked before the frame's 2D classify: the classify is then made for it)
    bool full_want(bool low, bool merged, int rk, const Items& items) {
        if (!full3d_) return false;
        ++full_seen_;
        full_kept_ += rk == 1;
        const bool ok = low && merged && rk == 0 && fullone_ > 0 && fullone_state_ != 2 && ub_mode_ == 0;
        if (ok && fullone_chk3d_ > 0) {   // a 2D-only frame (the LOADING band, menus) as two scenes
            std::size_t n3d = 0;
            for (const DrawItem& it : items) n3d += !it.overlay;
            if (n3d < std::size_t(fullone_chk3d_)) {
                ++(fullone_state_ == 0 ? chk3d_pre_ : chk3d_post_);
                if (!chk3d_said_ && fullone_state_ == 0) {
                    chk3d_said_ = true;
                    std::printf("[b3gfx] RES-G1 CHECK3D (B3VITA_GPU_FULLONE_CHECK3D %d) frame %llu: %zu 3D draws (< %d): two scenes; the one-scene "
                                "check waits for a 3D frame\n", fullone_chk3d_, (unsigned long long)frames_, n3d, fullone_chk3d_);
                    std::fflush(stdout);
                }
                return false;
            }
        }
        return ok;
    }
    // draw_frame, after the 2D classify: true = draw it as one scene now (the start / periodic check first)
    bool full_go(const FrameParams& fp, const Items& items) {
        const bool st = selftest_ > 0 && fast_ && frames_ % std::uint64_t(selftest_) == std::uint64_t(selftest_ / 2);
        if (fullone_state_ == 0 || st || (fullone_verify_ > 1 && frames_ % std::uint64_t(fullone_verify_) == 0)) return full_check(fp, items);
        return fullone_state_ == 1;
    }
    void full_draw(const FrameParams& fp, const Items& items) {
        if (const int msm = ms_go()) {   // MSAA (B3VITA_MSAA, b3gfx_gxm_msaa.inc): the same scene on the multisampled target, resolved on store
            mc_run();   // (the movie conversions' own scenes first, with their usual programs: scene_pass's call then finds none)
            const bool two = msm == 2 && ms_env_ == 4 && ms_rt2_;   // the 2X target (made at init) beside the 4X one
            MsFp msfp(this, two ? SCE_GXM_MULTISAMPLE_2X : ms_gxm());
            scene_pass(two ? ms_rt2_ : ms_rt_, &ms_disp_surf_[back_], two ? &ms_ds2_ : &ms_ds_, kW, kH, fp, items, 4, nullptr, sync_[back_],
                       fp.present_scale);
        } else
            scene_pass(rt_, &disp_surf_[back_], &ds_, kW, kH, fp, items, 4, nullptr, sync_[back_], fp.present_scale);
        sceGxmPadHeartbeat(&disp_surf_[back_], sync_[back_]);
        cur_w_ = kW;
        cur_h_ = kH;
        ++fullone_frames_;
    }
    bool full_check(const FrameParams& fp, const Items& items) {
        pbx_probe(fp.present_scale);   // the x k blend's constant probed first (B3VITA_GPU_PBLEND_EXACT; 0: nothing)
        if (fullone_verify_ == 0) {   // (no check asked: on unchecked)
            if (fullone_state_ == 0) fullone_state_ = 1;
            return fullone_state_ == 1;
        }
        Off* o = offscreen_target(kW, kH);
        if (!o) {
            if (++fullone_tries_ >= 3 && fullone_state_ == 0) {
                fullone_state_ = 2;
                std::printf("[b3gfx] RES-G1 one-scene 960 check frame %llu: NOT CHECKED (no offscreen target): two scenes kept\n",
                            (unsigned long long)frames_);
                std::fflush(stdout);
            }
            return fullone_state_ == 1;
        }
        const int w = kW, h = kH;
        const std::size_t bytes = std::size_t(o->stride) * std::size_t(h) * 4;
        auto read = [&](std::vector<std::uint8_t>& out) {
            out.resize(std::size_t(w) * h * 4);
            const std::uint8_t* src = static_cast<const std::uint8_t*>(o->out.base);
            for (int y = 0; y < h; ++y) std::memcpy(out.data() + std::size_t(y) * w * 4, src + std::size_t(y) * o->stride * 4, std::size_t(w) * 4);
        };
        const bool lp = live_pass_, prep = prep2d_;
        const std::size_t ln = low2d_n_;
        // draw_frame's 2D classify kept aside (the reference classifies its own)
        const std::vector<std::uint8_t> k_o2d = o2d_;
        const std::vector<float> k_area = o2d_area_, k_cover = o2d_cover_;
        const std::vector<std::array<float, 4>> k_box = o2d_box_;
        const bool k_uh = under_hidden_;
        auto restore = [&] {
            o2d_ = k_o2d;
            o2d_area_ = k_area;
            o2d_cover_ = k_cover;
            o2d_box_ = k_box;
            under_hidden_ = k_uh;
        };
        live_pass_ = false;
        low2d_n_ = 0;
        std::vector<std::uint8_t> ref, got, kept;
        // (1) the two-scene 960 frame: the whole scene into a GS frame, then the present scene
        prep2d_ = false;
        std::memset(o->out.base, 0x5A, bytes);
        scene_pass(o->rt, &o->scene_surf, &o->ds, w, h, fp, items);
        sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->out_surf, &o->ds);
        state_forget();
        cur_w_ = kW;
        cur_h_ = kH;
        set_full_viewport();
        const float sc[4] = {fp.present_scale, 0, 0, 0};
        fullscreen(present_f_, BlendKey{}, "scale", sc, &o->scene_tex, false);
        sceGxmEndScene(ctx_, nullptr, nullptr);
        sceGxmFinish(ctx_);
        read(ref);
        // (2) the one scene (mode 4), with draw_frame's classify
        restore();
        prep2d_ = true;
        std::memset(o->out.base, 0xA5, bytes);   // (a scene that wrote nothing cannot match)
        scene_pass(o->rt, &o->out_surf, &o->ds, w, h, fp, items, 4, nullptr, nullptr, fp.present_scale);
        sceGxmFinish(ctx_);
        read(got);
        // (3) the kept tick frame at 960: the 3D on rp_.ds into the GS frame, then the present scene (mode 3)
        const bool kchk = rp_.ok;
        if (kchk) {
            prep2d_ = false;
            cur_w_ = kW;
            cur_h_ = kH;
            std::memset(o->out.base, 0x3C, bytes);
            scene_pass(low_.rt, &low_.surf, &rp_.ds, w, h, fp, items, 1);
            scene_pass(o->rt, &o->out_surf, &o->ds, w, h, fp, items, 3, &low_.tex, nullptr, fp.present_scale);
            sceGxmFinish(ctx_);
            read(kept);
        }
        restore();
        prep2d_ = prep;
        low2d_n_ = ln;
        live_pass_ = lp;
        cur_w_ = kW;
        cur_h_ = kH;
        struct Cmp { std::size_t differ = 0, rgb = 0, tol = 0; int maxd = 0, x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1; };
        // an RGB byte with ref 128 and got 127 is counted as tolerated, not as a difference (any other byte still
        // differs)
        const bool tol = fullone_tol_on(fp.present_scale);
        auto cmp = [&](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, bool t) {
            Cmp c;
            for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
                const int d = std::abs(int(a[i]) - int(b[i]));
                if (!d) continue;
                if (t && (i & 3) != 3 && a[i] == 128 && b[i] == 127) {
                    ++c.tol;
                    continue;
                }
                ++c.differ;
                c.rgb += (i & 3) != 3;
                c.maxd = std::max(c.maxd, d);
                const int px = int(i / 4), x = px % w, y = px / w;
                c.x0 = std::min(c.x0, x); c.x1 = std::max(c.x1, x); c.y0 = std::min(c.y0, y); c.y1 = std::max(c.y1, y);
            }
            return c;
        };
        const Cmp c1 = cmp(ref, got, tol);
        const Cmp c3 = kchk ? cmp(got, kept, false) : Cmp{};
        fullone_tol_bytes_ += c1.tol;
        ++fullone_runs_;
        if (c1.differ) {
            ++fullone_bad_;
            fullone_state_ = 2;
        } else if (fullone_state_ == 0) fullone_state_ = 1;
        if (kchk) {
            ++fullkept_runs_;
            fullkept_bad_ += c3.differ != 0;
        }
        char b1[48] = "", b3[48] = "", k3[160] = "", t1[96] = "";
        if (tol) std::snprintf(t1, sizeof t1, ", %zu bytes tolerated (ref 128 -> 127, B3VITA_GPU_FULLONE_TOL 1)", c1.tol);
        if (c1.differ) std::snprintf(b1, sizeof b1, ", box %d,%d-%d,%d", c1.x0, c1.y0, c1.x1, c1.y1);
        if (c3.differ) std::snprintf(b3, sizeof b3, ", box %d,%d-%d,%d", c3.x0, c3.y0, c3.x1, c3.y1);
        if (kchk)
            std::snprintf(k3, sizeof k3, "; WP-R kept tick frame at 960 vs the one scene: %s (%zu bytes, %zu RGB, max %d%s; %u of %u differed)",
                          c3.differ ? "DIFFER" : "identical", c3.differ, c3.rgb, c3.maxd, b3, fullkept_bad_, fullkept_runs_);
        std::printf("[b3gfx] RES-G1 one-scene 960 check (B3VITA_GPU_FULLONE_VERIFY %d) frame %llu: two scenes vs one: %s (%zu bytes differ, %zu "
                    "of them RGB, max %d%s%s; %zu 2D draws; %u of %u checks differed)%s%s\n",
                    fullone_verify_, (unsigned long long)frames_, c1.differ ? "DIFFER" : "identical", c1.differ, c1.rgb, c1.maxd, b1, t1,
                    o2d_.size(), fullone_bad_, fullone_runs_, k3, fullone_state_ == 2 ? ": two scenes kept for the run" : "");
        std::fflush(stdout);
        return fullone_state_ == 1;
    }
    void full_line() {   // every 300 frames
        dyn_line();
        if (!full3d_) return;
        char c3[224] = "";
        if (fullone_chk3d_ > 0)
            std::snprintf(c3, sizeof c3, "; CHECK3D %d: %llu 2D-only frames skipped before the check, %llu as two scenes after it", fullone_chk3d_,
                          (unsigned long long)chk3d_pre_, (unsigned long long)chk3d_post_);
        if (fullone_tol_)
            std::snprintf(c3 + std::strlen(c3), sizeof c3 - std::strlen(c3), "; FULLONE_TOL 1: %s, %llu bytes tolerated (cumulative)",
                          pbx_tol_ok_ ? "accepted" : "not accepted", (unsigned long long)fullone_tol_bytes_);
        std::printf("[b3gfx] RES-G1 3D at %dx%d: one scene (B3VITA_GPU_FULLONE %d) %llu of %llu frames, check %s (%u runs, %u differed; kept "
                    "tick frame %u of %u differed); %llu tick frames kept for the reprojection at 960; P4 (B3VITA_GPU_P4 %d) %s%s\n",
                    low_.w, low_.h, fullone_, (unsigned long long)fullone_frames_, (unsigned long long)full_seen_,
                    fullone_state_ == 1 ? (fullone_tol_bytes_ ? "identical within FULLONE_TOL" : "identical") : fullone_state_ == 2 ? "failed (two scenes)" : "pending",
                    fullone_runs_, fullone_bad_, fullkept_bad_, fullkept_runs_, (unsigned long long)full_kept_, pf4_, pf4_on_ ? "on" : "off", c3);
        fullone_frames_ = full_seen_ = full_kept_ = 0;
    }

    // ---- The one scene's x present_scale made exact (B3VITA_GPU_PBLEND_EXACT) ---------------------------------------
    // The two-scene frame multiplies in present_f (float, clamped, U8); the one scene blends in the tile (present_blend:
    // Cs x Cd + Cd, Cs = k - 1). The blend rounds input 64 to 127 where present_f gives 128 (a tie), and no one-layer
    // constant fixes it (the constant reaches the blend as n / 255). 0: the one-layer constant; 1: probe candidate constants
    // on a 256 x 16 ramp and take an identical one; 2: probe and report only; 3: two layers (present_blend2):
    // v = 255 - (255 - a - x)(255 + c) / 255, for k = 255 / 128 a 127 and c 253 match present_f for all 256 values (255 is
    // odd, so no ties). The probe tries (a, c) pairs in both op forms and takes the first with 0 bytes differing; none: one
    // layer. The live gate stays the full-size byte compare.
    const int pbx_env_ = [] { const char* e = std::getenv("B3VITA_GPU_PBLEND_EXACT"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    float pbx_k_ = -1.0f, pbx_v_ = -1.0f;   // the probed k, the constant taken for it (< 0: the default one)
    int pbx_tries_ = 0;
    int pb2_form_ = 0, pb2_a_ = 0, pb2_c_ = 0;   // method 3: the two-layer recipe taken for pbx_k_ (form 0: none)
    bool pb2_on(float k) const { return pbx_env_ == 3 && pb2_form_ > 0 && k == pbx_k_; }
    // B3VITA_GPU_FULLONE_TOL=1 (not exact, opt-in; only with B3VITA_GPU_PBLEND_EXACT 0): the one-layer present accepted
    // although it gives 127 for 128 where a channel's pre-present byte is exactly 64. Taken only when the ramp probe shows
    // exactly that mismatch; the byte compare then tolerates those bytes and any other difference still falls back.
    const bool fullone_tol_ = [] { const char* e = std::getenv("B3VITA_GPU_FULLONE_TOL"); return e && *e == '1'; }();
    bool pbx_tol_ok_ = false;   // the probe's mismatch at pbx_k_ is exactly input 64 (48 RGB bytes, 128 -> 127)
    std::uint64_t fullone_tol_bytes_ = 0;
    bool fullone_tol_on(float k) const { return fullone_tol_ && pbx_env_ == 0 && pbx_tol_ok_ && k == pbx_k_; }
    // present_blend's constant for k: the probed one when taken, else the default (k - 1 up, k down)
    float pbx_v(float k) const {
        if (pbx_env_ == 1 && pbx_v_ >= 0.0f && k == pbx_k_) return pbx_v_;
        return k >= 1.0f ? k - 1.0f : k;
    }
    void pbx_probe(float k) {
        const bool tolp = pbx_env_ == 0 && fullone_tol_;   // the default constant probed, report only
        if ((pbx_env_ <= 0 && !tolp) || !(k > 0.0f && k <= 2.0f)) return;
        if (k == pbx_k_ || pbx_tries_ >= 4) return;
        ++pbx_tries_;
        pbx_k_ = k;
        pbx_v_ = -1.0f;
        pb2_form_ = 0;
        pbx_tol_ok_ = false;
        constexpr int W = 256, H = 16;
        Off* o = offscreen_target(W, H);
        if (!o) {
            std::printf("[b3gfx] PBLEND-X (B3VITA_GPU_PBLEND_EXACT %d) k %.7f: NOT RUN (no offscreen target): today's constant\n", pbx_env_, k);
            std::fflush(stdout);
            return;
        }
        std::uint8_t* s = static_cast<std::uint8_t*>(o->scene.base);   // (linear, uncached: the texture o->scene_tex)
        auto pat = [](int x, int c) { return c == 0 ? x : c == 1 ? 255 - x : (x * 97 + 13) & 255; };
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                std::uint8_t* p = s + (std::size_t(y) * o->stride + std::size_t(x)) * 4;
                p[0] = std::uint8_t(pat(x, 0));
                p[1] = std::uint8_t(pat(x, 1));
                p[2] = std::uint8_t(pat(x, 2));
                p[3] = 255;
            }
        const int sw = cur_w_, sh = cur_h_;
        cur_w_ = W;
        cur_h_ = H;
        // what: 0 present_f x k, 1 copy_f alone, 2 copy_f + present_blend_v(k, v), 3 copy_f + present_blend2(p2f, p2a, p2c)
        int p2f = 0, p2a = 0, p2c = 0;
        auto pdraw = [&](int what, float v, std::vector<std::uint8_t>& out) {
            std::memset(o->out.base, 0xA5, std::size_t(o->stride) * H * 4);
            sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->out_surf, &o->ds);
            state_forget();
            set_full_viewport();
            if (what == 0) {
                const float sc[4] = {k, 0, 0, 0};
                fullscreen(present_f_, BlendKey{}, "scale", sc, &o->scene_tex, false);
            } else {
                const float one[4] = {1, 0, 0, 0};
                fullscreen(copy_f_, BlendKey{}, "scale", one, &o->scene_tex, false);
                if (what == 2) present_blend_v(k, v);
                if (what == 3) present_blend2(p2f, p2a, p2c);
            }
            sceGxmEndScene(ctx_, nullptr, nullptr);
            sceGxmFinish(ctx_);
            out.resize(std::size_t(W) * H * 4);
            const std::uint8_t* src = static_cast<const std::uint8_t*>(o->out.base);
            for (int y = 0; y < H; ++y) std::memcpy(out.data() + std::size_t(y) * W * 4, src + std::size_t(y) * o->stride * 4, std::size_t(W) * 4);
        };
        auto rgb_differ = [&](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
            std::size_t n = 0;
            for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) n += (i & 3) != 3 && a[i] != b[i];
            return n;
        };
        std::vector<std::uint8_t> ref, idn, got;
        pdraw(0, 0.0f, ref);
        pdraw(1, 0.0f, idn);
        std::size_t idn_bad = 0;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                for (int c = 0; c < 3; ++c) idn_bad += idn[(std::size_t(y) * W + x) * 4 + c] != pat(x, c);
        const bool up = k >= 1.0f;
        const float base = up ? k - 1.0f : k;
        std::vector<float> cands{base};
        for (const int j : {1, -1, 2, -2, 3, -3, 4, -4, 6, 8}) cands.push_back(base + float(j) / 4096.0f);
        for (const int j : {1, -1, 3, -3}) cands.push_back(base + float(j) / 510.0f);
        char today[400] = "";
        char tried[600] = "";
        std::size_t tl = 0, tdl = 0;
        int taken = -1;
        std::size_t today_n = 0, today_64 = 0, today_a = 0;   // (the RGB bytes 64 -> 128 / 127, alpha bytes differing)
        for (std::size_t ci = 0; idn_bad == 0 && ci < (pbx_env_ == 3 || tolp ? std::size_t(1) : cands.size()); ++ci) {   // (3 / TOL: the default constant alone)
            const float v = cands[ci];
            if (!(v >= 0.0f && v <= 1.0f)) continue;
            pdraw(2, v, got);
            const std::size_t n = rgb_differ(ref, got);
            if (ci == 0) {   // the default constant: the values that differ (row 0), as channel:in->ref/got
                today_n = n;
                for (int y = 0; y < H; ++y)   // the whole ramp's mismatch by kind
                    for (int x = 0; x < W; ++x)
                        for (int c = 0; c < 4; ++c) {
                            const std::size_t i = (std::size_t(y) * W + x) * 4 + c;
                            if (i >= ref.size() || i >= got.size() || ref[i] == got[i]) continue;
                            if (c == 3) ++today_a;
                            else if (pat(x, c) == 64 && ref[i] == 128 && got[i] == 127) ++today_64;
                        }
                for (int x = 0; x < W && tdl + 24 < sizeof today; ++x)
                    for (int c = 0; c < 3 && tdl + 24 < sizeof today; ++c) {
                        const std::size_t i = std::size_t(x) * 4 + c;
                        if (ref[i] != got[i])
                            tdl += std::size_t(std::snprintf(today + tdl, sizeof today - tdl, " %c%d->%d/%d", "RGB"[c], pat(x, c), ref[i], got[i]));
                    }
            }
            if (tl + 40 < sizeof tried) tl += std::size_t(std::snprintf(tried + tl, sizeof tried - tl, "%s%.7f:%zu", ci ? " " : "", v, n));
            if (n == 0) {
                taken = int(ci);
                break;
            }
        }
        if (taken >= 0 && pbx_env_ == 1) pbx_v_ = cands[std::size_t(taken)];
        // method 3: the two-layer recipes (present_blend2), the model first, then the ramp on the GPU
        char m3[600] = "";
        if (pbx_env_ == 3) {
            std::size_t ml = 0;
            auto put = [&](const char* fmt, auto... a) {
                if (ml + 1 < sizeof m3) {
                    const int r = std::snprintf(m3 + ml, sizeof m3 - ml, fmt, a...);
                    if (r > 0) ml = std::min(sizeof m3 - 1, ml + std::size_t(r));
                }
            };
            int rmap[256];
            bool rok = idn_bad == 0;   // the reference's map in -> out, the same in every channel
            for (int i = 0; i < 256; ++i) rmap[i] = -1;
            for (int y = 0; rok && y < H; ++y)
                for (int x = 0; rok && x < W; ++x)
                    for (int c = 0; rok && c < 3; ++c) {
                        const int in = pat(x, c), out = ref[(std::size_t(y) * W + x) * 4 + c];
                        if (rmap[in] < 0) rmap[in] = out;
                        else if (rmap[in] != out) rok = false;
                    }
            for (int i = 0; rok && i < 256; ++i) rok = rmap[i] >= 0;
            // the model: u = min(255, x + a); 255 v = 255 u - c (255 - u), rounded to nearest (never a tie: 255 is odd)
            auto model_ok = [&](int a, int c) {
                for (int x = 0; x < 256; ++x) {
                    const int u = std::min(255, x + a);
                    const int num = 255 * u - c * (255 - u);
                    const int v = num <= 0 ? 0 : std::min(255, (num + 127) / 255);
                    if (v != rmap[x]) return false;
                }
                return true;
            };
            if (!rok)
                put("; method 3: not run (%s)", idn_bad ? "the copy is not exact" : "present_f's map differs by channel");
            else if (!(k >= 1.0f))
                put("%s", "; method 3: not for k < 1 (today's one layer)");
            else if (today_n == 0)
                put("%s", "; method 3: not needed (today's one layer identical)");
            else {
                const int a0 = int(std::lround(255.0 - 255.0 / double(k))), c0 = int(std::lround(255.0 * (double(k) - 1.0)));
                struct AC { int a, c, d; };
                std::vector<AC> acs;
                int ntried = 0;
                for (int a = std::max(0, a0 - 4); a <= std::min(255, a0 + 4); ++a)
                    for (int c = std::max(0, c0 - 4); c <= std::min(255, c0 + 4); ++c) {
                        ++ntried;
                        if (model_ok(a, c)) acs.push_back({a, c, std::abs(a - a0) + std::abs(c - c0)});
                    }
                put("; method 3: model %d exact of %d (a,c) tried;", int(acs.size()), ntried);
                std::stable_sort(acs.begin(), acs.end(), [](const AC& p, const AC& q) { return p.d < q.d; });
                if (acs.size() > 3) acs.resize(3);
                for (const AC& ac : acs) {
                    for (const int form : {1, 2}) {
                        p2f = form;
                        p2a = ac.a;
                        p2c = ac.c;
                        pdraw(3, 0.0f, got);
                        std::size_t n = 0;   // every byte, alpha too (present_f writes 1)
                        for (std::size_t i = 0; i < ref.size() && i < got.size(); ++i) n += ref[i] != got[i];
                        put(" %d/%d/%d:%zu", form, ac.a, ac.c, n);
                        if (n == 0 && got.size() == ref.size()) {
                            pb2_form_ = form;
                            pb2_a_ = ac.a;
                            pb2_c_ = ac.c;
                            break;
                        }
                    }
                    if (pb2_form_) break;
                }
                if (pb2_form_) put("; taken form %d a %d c %d (0 bytes differ): two layers for this k", pb2_form_, pb2_a_, pb2_c_);
                else put("%s", "; none identical: today's one layer kept");
            }
        }
        if (tolp) {   // accepted only for exactly the input-64 mismatch
            pbx_tol_ok_ = idn_bad == 0 && today_n == 48 && today_64 == 48 && today_a == 0;
            const std::size_t ml = std::strlen(m3);
            std::snprintf(m3 + ml, sizeof m3 - ml, "; FULLONE_TOL: %s (%zu RGB bytes differ, %zu of them in 64 -> 128/127, %zu alpha bytes; "
                          "accepted only for exactly 48 in 64 -> 128/127 and no alpha)", pbx_tol_ok_ ? "accepted" : "NOT accepted", today_n, today_64, today_a);
        }
        cur_w_ = sw;
        cur_h_ = sh;
        release_offscreen(W, H);
        std::printf("[b3gfx] PBLEND-X (B3VITA_GPU_PBLEND_EXACT %d) k %.7f: copy %s (%zu bytes off the ramp); today's blend (v %.7f) vs present_f: %zu "
                    "RGB bytes of %d differ%s%s; tried %s; %s%s\n",
                    pbx_env_, k, idn_bad ? "NOT the ramp" : "the ramp", idn_bad, base, today_n, W * H * 3, today_n ? ":" : "", today, tried,
                    idn_bad ? "nothing taken (the copy is not exact)"
                    : pbx_env_ == 3 ? (taken == 0 ? "today's one layer identical" : "today's one layer differs")
                    : taken < 0 ? "no candidate identical: today's constant kept"
                    : taken == 0 ? "today's constant identical already (the difference is elsewhere)"
                    : pbx_env_ == 1 ? "taken for this k" : "found (B3VITA_GPU_PBLEND_EXACT 2: report only, not taken)",
                    m3);
        std::fflush(stdout);
    }

    // ---- P4 textures and the texture census ----
    // B3VITA_GPU_P4 (default 1 when the start check finds an identical layout; 0 off; 2 unchecked): a swizzled mip chain of
    // at most 16 colours is stored as P4 (two texels a byte) with the same palette: half the index bytes. The P8 bytes are
    // laid out first and P4 written over their start (same allocations either way). pf4_selftest byte-compares P4 candidates
    // against P8. Census every 3000 frames: "[b3gfx] RES-G1 textures by format ...".
    const int pf4_ = [] { const char* e = std::getenv("B3VITA_GPU_P4"); return e && *e ? std::atoi(e) : 1; }();
    bool pf4_on_ = false;
    int pf4_nib_ = 0, pf4_pad_ = 1;   // the nibble order (0: the first texel in the low nibble), each side's padding
    std::uint64_t pf4_n_ = 0, pf4_elig_ = 0, pf4_saved_ = 0;
    unsigned pf4_dim(int v) const { return unsigned(std::max(std::max(1, v), pf4_pad_)); }
    std::size_t pf4_bytes(int w, int h, int levels) const {
        std::size_t b = 0;
        for (int k = 0; k < levels; ++k) b += (std::size_t(pf4_dim(w >> k)) * pf4_dim(h >> k) + 1) / 2;
        return b;
    }
    // The P4 levels from the linear P8 indices `lin` (make_pal's layout: each level's rows 8-aligned) into `dst` (cap
    // bytes: the swizzled P8 just written there); false: not P4 (off, too many colours, does not fit). Any thread (reads
    // only the start check's results): make_pal and prep_pal.
    bool pf4_pack(const std::uint8_t* lin, int w, int h, int levels, int npal, std::uint8_t* dst, std::size_t cap) const {
        if (!pf4_on_ || npal > 16 || levels < 2) return false;
        const std::size_t total = pf4_bytes(w, h, levels);
        if (total > cap) return false;
        std::vector<std::uint8_t> out(total), t8;
        std::vector<std::uint32_t> zx, zy;
        std::uint8_t* at = out.data();
        const std::uint8_t* from = lin;
        for (int k = 0; k < levels; ++k) {
            const unsigned lw = unsigned(std::max(1, w >> k)), lh = unsigned(std::max(1, h >> k)), pw = pf4_dim(w >> k), ph = pf4_dim(h >> k);
            const unsigned ls = align_up(lw, 8u);
            t8.resize(std::size_t(pw) * ph + 1);
            swz_level_with(zx, zy, t8.data(), from, lw, lh, ls, pw, ph, 1, swz_order_);
            t8[std::size_t(pw) * ph] = 0;
            const std::size_t nb = (std::size_t(pw) * ph + 1) / 2;
            for (std::size_t j = 0; j < nb; ++j) {
                const unsigned a = t8[2 * j] & 15u, b = t8[2 * j + 1] & 15u;
                at[j] = std::uint8_t(pf4_nib_ ? (a << 4 | b) : (b << 4 | a));
            }
            at += nb;
            from += std::size_t(ls) * lh;
        }
        std::memcpy(dst, out.data(), total);
        return true;
    }
    // make_pal / put_pal: the counters (on the device's thread)
    void pf4_note(int npal, bool sw, bool p4, std::size_t sbytes, int w, int h, int levels) {
        if (npal <= 16 && sw) ++pf4_elig_;
        if (!p4) return;
        ++pf4_n_;
        pf4_saved_ += sbytes - std::min(sbytes, pf4_bytes(w, h, levels));
    }
    void pf4_selftest() {
        pf4_on_ = false;
        if (pf4_ <= 0 || pal_ <= 0 || !swz_on_ || !swz_pal_ok_) {
            std::printf("[b3gfx] RES-G1 P4 textures (B3VITA_GPU_P4 %d): off%s\n", pf4_,
                        pf4_ > 0 ? " (needs the P8 swizzled chains: B3VITA_GPU_PAL and B3VITA_GPU_SWZ on, their checks identical)" : "");
            return;
        }
        if (pf4_ == 2) {
            pf4_on_ = true;
            pf4_nib_ = 0;
            pf4_pad_ = swz_pad_;
            std::printf("[b3gfx] RES-G1 P4 textures (B3VITA_GPU_P4=2): on without the start check (padding %d, low nibble first)\n", pf4_pad_);
            return;
        }
        // (the check's textures counted nowhere: the counters kept and put back)
        const TexCount tc0 = tc_;
        const std::uint64_t pn0 = pal_n_, sn0 = swz_n_, mm0 = mipmapped_;
        const std::int64_t ps0 = pal_saved_;
        const auto st0 = stats_;
        std::uint32_t seed = 4416u;
        auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
        std::uint32_t pal[16];
        for (std::uint32_t& c : pal) c = rnd() | (std::uint32_t(rnd() & 0xFF) << 24);
        struct Case { int tw, th; std::vector<int> sizes; };
        const Case cases[] = {{128, 128, {200, 64, 16, 5, 2, 1}}, {128, 32, {48, 6, 2, 1}}, {32, 128, {48, 6, 2, 1}}, {16, 16, {24, 3, 1}}};
        constexpr int kCases = 4;
        std::vector<std::vector<std::uint8_t>> lv[kCases];
        std::vector<TextureLevel> tl[kCases];
        for (int c = 0; c < kCases; ++c) {
            for (int k = 0;; ++k) {
                const int lw = std::max(1, cases[c].tw >> k), lh = std::max(1, cases[c].th >> k);
                std::vector<std::uint8_t> v(std::size_t(lw) * lh * 4);
                for (std::size_t i = 0; i < v.size(); i += 4) std::memcpy(&v[i], &pal[rnd() % 16], 4);
                lv[c].push_back(std::move(v));
                if (lw == 1 && lh == 1) break;
            }
            for (std::size_t k = 0; k < lv[c].size(); ++k)
                tl[c].push_back({std::max(1, cases[c].tw >> int(k)), std::max(1, cases[c].th >> int(k)), lv[c][k].data()});
        }
        auto draw_all = [&](bool p4, std::vector<std::vector<std::uint8_t>>& outs) {
            outs.clear();
            pf4_on_ = p4;
            for (int c = 0; c < kCases; ++c) {
                Tex t;
                if (!make_tex_mips(t, tl[c]) || !t.pal || !t.swz) return false;
                const bool is_p4 = sceGxmTextureGetFormat(&t.t) == SCE_GXM_TEXTURE_FORMAT_P4_ABGR;
                if (is_p4 != p4) return false;
                for (const int sz : cases[c].sizes) {
                    outs.emplace_back();
                    if (!copy_out(t.t, sz, sz, outs.back())) outs.back().clear();
                }
            }
            return true;
        };
        int cand_pad[6] = {swz_pad_, 1, 2, 4, 8, 16}, npad = 0;
        int pads[6];
        for (const int p : cand_pad) {
            bool dup = false;
            for (int i = 0; i < npad; ++i) dup = dup || pads[i] == p;
            if (!dup) pads[npad++] = p;
        }
        std::vector<std::vector<std::uint8_t>> ref, got;
        const bool ok = draw_all(false, ref);
        int found = -1, tried = 0;
        for (int cand = 0; ok && cand < 2 * npad && found < 0; ++cand) {
            pf4_nib_ = cand & 1;
            pf4_pad_ = pads[cand >> 1];
            ++tried;
            if (!draw_all(true, got)) continue;
            bool same = got.size() == ref.size();
            for (std::size_t i = 0; same && i < ref.size(); ++i) same = got[i] == ref[i];
            if (same) found = cand;
        }
        pf4_on_ = found >= 0;
        if (!pf4_on_) pf4_nib_ = 0, pf4_pad_ = 1;
        tc_ = tc0;
        pal_n_ = pn0;
        swz_n_ = sn0;
        mipmapped_ = mm0;
        pal_saved_ = ps0;
        stats_ = st0;
        pf4_n_ = pf4_elig_ = pf4_saved_ = 0;
        std::printf("[b3gfx] RES-G1 P4 textures (B3VITA_GPU_P4 %d): start check %s (%d of %d layouts tried%s): %s\n", pf4_,
                    !ok ? "NOT RUN" : found >= 0 ? "identical" : "DIFFER", tried, 2 * npad,
                    found >= 0 ? (pf4_nib_ ? ", first texel in the high nibble" : ", first texel in the low nibble") : "",
                    pf4_on_ ? "on" : "off (P8)");
        if (found >= 0) std::printf("[b3gfx] RES-G1 P4 layout: sides padded to at least %d\n", pf4_pad_);
        std::fflush(stdout);
    }
    // wpb_line (every 3000 frames): the textures by format, from the descriptors (no counters on the upload paths)
    void g4_census_line() {
        std::uint64_t n[5] = {}, b[5] = {};   // P4, P8 swizzled, P8 linear, RGBA swizzled, RGBA linear
        std::uint64_t other = 0;
        for (const Tex& t : textures_) {
            if (!t.mem || t.ref) { ++other; continue; }
            const unsigned lv = std::max(1u, unsigned(sceGxmTextureGetMipmapCount(&t.t)));
            const SceGxmTextureFormat f = sceGxmTextureGetFormat(&t.t);
            int c = -1;
            std::uint64_t bytes = 0;
            for (unsigned k = 0; k < lv; ++k) {
                const int lw = std::max(1, t.w >> k), lh = std::max(1, t.h >> k);
                if (f == SCE_GXM_TEXTURE_FORMAT_P4_ABGR) { c = 0; bytes += (std::uint64_t(pf4_dim(t.w >> k)) * pf4_dim(t.h >> k) + 1) / 2; }
                else if (t.pal) { c = t.swz ? 1 : 2; bytes += t.swz ? std::uint64_t(swz_dim(t.w >> k)) * swz_dim(t.h >> k) : std::uint64_t(align_up(unsigned(lw), 8u)) * lh; }
                else { c = t.swz ? 3 : 4; bytes += 4u * (t.swz ? std::uint64_t(swz_dim(t.w >> k)) * swz_dim(t.h >> k) : std::uint64_t(align_up(unsigned(lw), 8u)) * lh); }
            }
            ++n[c];
            b[c] += bytes;
        }
        auto mb = [](std::uint64_t v) { return double(v) / 1048576.0; };
        std::printf("[b3gfx] RES-G1 textures by format (WP-G4): P4 %llu (%.1f MB), P8 swizzled %llu (%.1f MB), P8 linear %llu (%.1f MB), RGBA "
                    "swizzled %llu (%.1f MB), RGBA linear %llu (%.1f MB), other %llu; P8 chains of <= 16 colours made %llu, P4 %llu (B3VITA_GPU_P4 "
                    "%d, %s), P4 index MB saved %.2f\n",
                    (unsigned long long)n[0], mb(b[0]), (unsigned long long)n[1], mb(b[1]), (unsigned long long)n[2], mb(b[2]),
                    (unsigned long long)n[3], mb(b[3]), (unsigned long long)n[4], mb(b[4]), (unsigned long long)other,
                    (unsigned long long)pf4_elig_, (unsigned long long)pf4_n_, pf4_, pf4_on_ ? "on" : "off", mb(pf4_saved_));
    }
