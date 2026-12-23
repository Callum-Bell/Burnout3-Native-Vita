    // ==== Dynamic buffers written while the GPU still reads them, and the game's zoom blurs (boost) on GXM ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: make_buf / update_buf (db_made, dr_write), clear_resources
    // (dr_reset), draw_frame (zb_frame / zb_chain), scene_pass mode 3 (zb_composite), the 300-frame lines (play4_line).
    // (1) With the render pipe, frame N+1's uploads run while the GPU still draws N, so in-place writes race the GPU
    // (counted as "racing"). B3VITA_GXM_DYNBUF=<n>: 1 waits for the frame fence first; 2 / 3 give the buffer n pool copies
    // and an update moves to the next, waiting only when that copy's last reader is not done (b3gfx_dynbuf.h DynCopies,
    // tested by vita/tools/dynbuf_test.cpp). A wait gives up after B3VITA_GXM_DYNBUF_WAIT_MS (default 100) and writes.
    const int db_n_ = [] { const char* e = std::getenv("B3VITA_GXM_DYNBUF"); return e && *e ? std::clamp(std::atoi(e), 0, 3) : 0; }();
    const int db_wait_ms_ = [] { const char* e = std::getenv("B3VITA_GXM_DYNBUF_WAIT_MS"); return e && *e ? std::clamp(std::atoi(e), 1, 1000) : 100; }();
    // B3VITA_GXM_DYNBUF_FENCE=gpu: the fence is the GPU's own completion of that frame (g_gpu_frame_done) or its flip,
    // whichever comes first ("shown": the flip only, which adds the display queue's wait)
    const bool db_gpu_fence_ = [] { const char* e = std::getenv("B3VITA_GXM_DYNBUF_FENCE"); return e && std::strcmp(e, "gpu") == 0; }();
    std::uint64_t db_done() const {
        const std::uint64_t s = g_frame_shown.load(std::memory_order_acquire);
        return db_gpu_fence_ ? std::max(s, g_gpu_frame_done.load(std::memory_order_acquire)) : s;
    }
    struct DynState {
        b3gfx::DynCopies cp;
        void* mem[b3gfx::DynCopies::kMax] = {};
        std::size_t cap = 0;
        bool ready = false;
    };
    std::vector<DynState> db_;              // per buffer id (db_n_ > 0)
    std::vector<std::uint64_t> dr_frame_;   // per buffer: the frame its current contents were uploaded for (0: none)
    struct DynStats { std::uint64_t ups = 0, bytes = 0, racing = 0, waits = 0, wait_ns = 0, wait_max = 0, timeouts = 0, copies = 0, copy_bytes = 0;
                      std::uint64_t race_by_size[4] = {}; } dr_;
    std::uint64_t dr_tag() const { return frames_ + 1; }   // (uploads come before the draw_frame of the frame they are for)
    // A dynamic buffer's copies, made once from the pool: at its first in-place write, or with B3VITA_DYNBUF_COPY_AT_MAKE=1
    // at update_buf's new allocation, so a load's presized buffers have them before the race
    const bool db_copy_at_make_ = [] { const char* e = std::getenv("B3VITA_DYNBUF_COPY_AT_MAKE"); return e && *e && *e != '0'; }();
    void db_copies(DynState& d) {
        if (d.ready) return;
        d.ready = true;
        for (int k = 1; k < d.cp.n; ++k) {
            d.mem[k] = pool_.alloc(unsigned(d.cap), 16);
            if (!d.mem[k]) { d.cp.n = k; break; }
            ++dr_.copies;
            dr_.copy_bytes += d.cap;
        }
    }
    // make_buf / update_buf's new allocation: the buffer's memory is new, written for this frame
    void db_made(BufferId id, const Buf& b) {
        if (id >= dr_frame_.size()) dr_frame_.resize(std::size_t(id) + 1, 0);
        dr_frame_[id] = dr_tag();
        if (!db_n_) return;
        if (id >= db_.size()) db_.resize(std::size_t(id) + 1);
        DynState& d = db_[id];
        d = DynState{};
        d.cp.n = db_n_;
        d.cp.tag[0] = dr_tag();
        d.mem[0] = b.mem;
        d.cap = b.cap;
    }
    // clear_resources, after its sceGxmFinish (every frame done, every buffer dropped with the pool)
    void dr_reset() {
        db_.clear();
        dr_frame_.clear();
    }
    void dr_free() { dr_reset(); }
    // the device's frame fence: frame `f` done on the GPU (its scenes; the display callback's g_frame_shown), bounded
    void db_fence(std::uint64_t f) {
        if (f == 0 || db_done() >= f) return;
        const std::uint64_t t0 = now_ns(), until = t0 + std::uint64_t(db_wait_ms_) * 1000000ull;
        // also bounded by a count of its 100 us naps (db_wait_ms_ x 10 of them)
        for (std::uint64_t naps = 0, most = std::uint64_t(db_wait_ms_) * 10u + 1u; db_done() < f; ++naps) {
            if (now_ns() > until || naps >= most) { ++dr_.timeouts; break; }
            sceKernelDelayThread(100);
        }
        const std::uint64_t w = now_ns() - t0;
        ++dr_.waits;
        dr_.wait_ns += w;
        dr_.wait_max = std::max(dr_.wait_max, w);
        lf_dyn_ns_ += w;
        ++lf_dyn_n_;
    }
    // update_buf's in-place branch (the bytes fit the buffer's capacity)
    bool dr_write(BufferId id, Buf& b, const void* data, std::size_t bytes) {
        ++dr_.ups;
        dr_.bytes += bytes;
        if (id >= dr_frame_.size()) dr_frame_.resize(std::size_t(id) + 1, 0);
        const std::uint64_t shown = g_frame_shown.load(std::memory_order_acquire), was = dr_frame_[id];
        if (db_n_ == 0 && was > shown && was < dr_tag()) {   // the old contents' frame may still be on the GPU (in place: the flicker)
            ++dr_.racing;
            ++dr_.race_by_size[bytes < 1024 ? 0 : bytes < 16384 ? 1 : bytes < 262144 ? 2 : 3];
        }
        dr_frame_[id] = dr_tag();
        if (!b.own) b.own = b.mem;
        if (db_n_ > 0) {
            if (id >= db_.size()) db_.resize(std::size_t(id) + 1);
            DynState& d = db_[id];
            if (d.cap != b.cap || d.mem[0] != b.own) {   // (not seen by db_made: a buffer from before the switch's first use)
                d = DynState{};
                d.cp.n = db_n_;
                d.cp.tag[0] = std::max<std::uint64_t>(was, 1);   // (its last frame, or the oldest: waited for)
                d.cp.until[0] = 0;
                d.mem[0] = b.own;
                d.cap = b.cap;
            }
            db_copies(d);   // the copies, once (the pool's memory, as the buffer's own)
            std::uint64_t wait_for = 0;
            const int c = d.cp.pick(dr_tag(), wait_for);
            if (wait_for > db_done()) ++dr_.racing;   // (with DYNBUF: the writes that had to wait)
            db_fence(wait_for);
            b.mem = d.mem[c] ? d.mem[c] : b.own;
            if (bytes) std::memcpy(b.mem, data, bytes);
            return true;
        }
        b.mem = b.own;   // (in place: the buffer's own memory)
        if (bytes) std::memcpy(b.mem, data, bytes);
        return true;
    }

    // (2) B3VITA_GXM_ZOOMBLUR=1: the game's zoom blurs, CB3RadialBlur (the boost) and CB3DirectionalBlur (the camera blur).
    // A whole frame with either blur goes as the two-scene frame (the 3D stored); the 4 passes of zoom_blur_chain
    // (vita/shaders/blur_f.cg) run into two small buffers, and the 2D + present scene lays the result over the 3D copy
    // (x colour, alpha x amount) before the 2D.
    const bool zb_on_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR"); return e && *e && *e != '0'; }();
    // B3VITA_GXM_ZOOMBLUR_DIV=<d> (2-4): the buffers at 1 / d of the largest 3D size (4: 240 x 136, about the GS's 320 x 224
    // half buffers' share of a 640 x 448 frame)
    const int zb_div_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_DIV"); return e && *e ? std::clamp(std::atoi(e), 2, 4) : 2; }();
    // B3VITA_GXM_ZOOMBLUR_SHOTS=<n>: the first n blurred frames with amount >= 0.3, 2 s apart, shot as drawn
    // (logs/shot_<tag>_<VBlank>.raw) with a line of their blur parameters
    int zb_shots_left_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_SHOTS"); return e && *e ? std::clamp(std::atoi(e), 0, 16) : 0; }();
    std::uint64_t zb_shot_ns_ = 0;
    // the shots take the radial (boost) blur only; B3VITA_GXM_ZOOMBLUR_SHOTS_ANY=1 either kind
    const bool zb_shot_any_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_SHOTS_ANY"); return e && *e == '1'; }();
    // B3NATIVE_BLUR_MASKCLAMP (default 1): the radial blur's mask read with CLAMP on u and v, as the PS2 reads it
    // (SetAlpha's CLAMP_1 = 5 [C GS dump s07_5536]); the texture's own REPEAT addressing blurred the upper edges too much.
    // The SDL backend's effect sampler clamps already.
    const bool zb_mask_clamp_ = [] { const char* e = std::getenv("B3NATIVE_BLUR_MASKCLAMP"); return !(e && *e == '0'); }();
    double zb_zoom_sum_ = 0, zb_mask_n_ = 0;
    Prog blur_f_;
    bool zb_made_ = false, zb_ok_ = false, zb_draw_ = false;
    SceGxmTexture zb_tex_[2] = {};   // the two buffers' textures (linear filtering)
    SceGxmColorSurface zb_surf_[2] = {};
    SceGxmRenderTarget* zb_rt_ = nullptr;   // its own target, scenesPerFrame 4 (the chain's 4 scenes a frame)
    Block zb_mem_[2];
    int zb_w_ = 0, zb_h_ = 0;
    struct ZbFrame { bool on = false, radial = false; float centre[2] = {0.5f, 0.5f}, radius[2] = {1, 1}, zoom[3][2] = {}, gain = 1, colour = 1, amount = 0;
                     bool flip = false; TextureId mask = kNone; } zb_;
    std::uint64_t zb_n_[2] = {}, zb_ns_ = 0;
    // RACE-FPS 2 fix 3: B3VITA_GXM_ZOOMBLUR_HOLD=1 (default 0; drawn only, not exact): the blur chain's scene every other
    // blurred frame; the frame between folds the blur buffer the frame before drew (zb_tex_[1]) over its own fresh 3D
    // (the streaks update at 30 Hz). Only right after a frame that drew the chain (never two holds in a row).
    // B3VITA_GXM_ZOOMBLUR_HOLD=2: as 1, and a held frame goes as ONE scene (the 60 mode's one-scene path: no stored 3D, no copy
    // pass): the held blur buffer blended over the 3D (blur_f mode 2, the unfolded composite) before the 2D stage.
    const int zb_hold_env_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_HOLD"); return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0; }();
    std::uint64_t zb_hold_dec_ = ~0ull, zb_hold_frame_ = ~0ull;   // the frame last decided / last held
    bool zb_hold_one_ = false;   // this frame: held and drawn as one scene (HOLD 2)
    std::uint64_t zb_hold_one_n_ = 0;
    std::uint64_t zb_hold_last_ = ~0ull, zb_hold_n_ = 0;   // (the frame that last drew the chain; holds since the line)
    bool zb_hold_prev_ = false;   // the frame before held
    // B3VITA_GXM_ZOOMBLUR_GOV=<ms> (default 0: off; drawn only): HOLD only while the GPU is over budget: gpu_watch's per-frame
    // busy as an average over ~8 frames above <ms> holds every other frame; above <ms> + 2 the chain runs every 4th frame
    // (3 holds in a row). With HOLD 1 as well, the 1-hold rule is the floor.
    const float zb_gov_ms_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_GOV"); return e && *e ? std::max(0.0f, float(std::atof(e))) : 0.0f; }();
    std::atomic<std::uint64_t> zbg_busy_ns_{0};   // (gpu_watch) the last finished frame's busy
    float zbg_ema_ms_ = 0.0f;
    int zb_hold_run_ = 0;   // holds in a row
    std::uint64_t zbg_heavy_n_ = 0;
    // every whole frame (rk 0, the blur's frames) counted, an amount histogram per 300 of them for [0] the game's
    // requested radial amount (CB3RadialBlurParams +0x1C, drawn or not: B3NATIVE_RADIAL_BLUR 0 keeps it from the
    // screen), [1] the radial amount drawn, [2] the directional amount drawn; bins 0 / (0, .25) / [.25, .5) / [.5,
    // .75) / [.75, 1) / 1
    std::uint32_t zbh_[3][6] = {}, zbh_frames_ = 0;
    static int zbh_bin(float a) { return !(a > 0) ? 0 : a >= 1.0f ? 5 : 1 + std::min(3, int(a * 4.0f)); }
    void zbh_count(const FrameParams& fp) {
        ++zbh_[0][zbh_bin(fp.blur.game_amount)];
        ++zbh_[1][zbh_bin(zb_.on && zb_.radial ? zb_.amount : 0.0f)];
        ++zbh_[2][zbh_bin(zb_.on && !zb_.radial ? zb_.amount : 0.0f)];
        if (++zbh_frames_ < 300) return;
        static const char* const tag[3] = {"game radial", "drawn radial", "drawn directional"};
        std::printf("[b3gfx] BLUR-2 zoom blur amounts, %u whole frames (bins 0 / <.25 / <.5 / <.75 / <1 / 1):", unsigned(zbh_frames_));
        for (int k = 0; k < 3; ++k)
            std::printf(" %s %u/%u/%u/%u/%u/%u;", tag[k], zbh_[k][0], zbh_[k][1], zbh_[k][2], zbh_[k][3], zbh_[k][4], zbh_[k][5]);
        std::printf(" B3NATIVE_RADIAL_BLUR %s\n", std::getenv("B3NATIVE_RADIAL_BLUR") ? std::getenv("B3NATIVE_RADIAL_BLUR") : "(unset)");
        std::memset(zbh_, 0, sizeof zbh_);
        zbh_frames_ = 0;
    }
    double zb_amount_sum_ = 0;
    // B3VITA_GXM_ZOOMBLUR_SPLIT=1: blur_f.cg's three modes as three branch-free programs (byte-exact).
    // B3VITA_GXM_ZOOMBLUR_FOLD=1: the 3D copy and the composite in one pass (copy_blur_f.cg; within 1 LSB).
    // B3VITA_GXM_ZOOMBLUR_TAPS=8: the 3 blur passes as one 8-tap pass (blur8_f.cg; equivalent to the eye).
    // B3VITA_GXM_ZOOMBLUR_VERIFY=<n>: the first and every n-th blurred frame drawn both ways and compared; a split that
    // differs turns SPLIT off, a fold past 1 LSB FOLD.
    const bool zb_split_env_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_SPLIT"); return e && *e == '1'; }();
    const bool zb_fold_env_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_FOLD"); return !(e && *e == '0'); }();   // default 1; =0 off
    const bool zb_taps8_env_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_TAPS"); return e && std::atoi(e) == 8; }();
    int zb_verify_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    bool zb_split_ = false, zb_fold_ = false, zb_taps8_ = false;   // (made and not turned off by the check)
    bool zb_folded_ = false;   // this present scene's copy was the fold (zb_composite: nothing more)
    Prog blur0_f_, blur1_f_, blur2_f_, blur8_f_, copy_blur_f_;
    Block zbv_mem_;   // the check's own buffer (the blur's size)
    SceGxmColorSurface zbv_surf_{};
    bool zbv_ok_ = false;
    std::uint64_t zbv_seen_ = 0, zbv_runs_ = 0, zbv_bad_split_ = 0, zbv_bad_fold_ = 0;
    std::uint64_t zb_scenes_ = 0, zb_fold_n_ = 0;   // (the 300-frame line: blur scenes, folded copies)
    // B3VITA_GXM_ZOOMBLUR_MERGE=1 (not with TAPS 8): the chain's passes 0 and 1 in one scene (blur01_f.cg).
    // B3VITA_GXM_ZOOMBLUR_MERGE_FRAC=<bits> (1-12) quantises pass 1's bilinear weights (_FRACRND=1 rounds); the hardware's
    // filter precision is undocumented. B3VITA_GXM_ZOOMBLUR_MERGE_VERIFY=<n> checks against the two-scene passes; a
    // difference turns MERGE off unless B3VITA_GXM_ZOOMBLUR_MERGE_KEEP=1.
    const bool zbm_env_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_MERGE"); return e && *e == '1'; }();
    const int zbm_bits_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_MERGE_FRAC"); return e && *e ? std::clamp(std::atoi(e), 0, 12) : 0; }();
    const bool zbm_round_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_MERGE_FRACRND"); return e && *e == '1'; }();
    const int zbm_verify_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_MERGE_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    const bool zbm_keep_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_MERGE_KEEP"); return e && *e == '1'; }();
    bool zb_merge_ = false;   // (made and not turned off by the check)
    Prog blur01_f_;
    std::uint64_t zbm_n_ = 0, zbm_seen_ = 0, zbm_checks_ = 0, zbm_bad_ = 0;
    // BLUR-4 B3VITA_GXM_ZOOMBLUR_ONE=1 (default 0; before TAPS 8 / MERGE): the whole chain as ONE scene, blur8m_f.cg's 8 taps
    // read straight from the stored 3D with the mask in alpha (equivalent to the eye; 3 blur scenes fewer than the chain)
    const bool zb_one_env_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_ONE"); return e && *e == '1'; }();
    bool zb_one_ = false;   // (made)
    Prog blur8m_f_;
    // FX-1 B3VITA_GXM_ZOOMBLUR_VARY=1 (default 0; with ONE): blur8m_f.cg's tap coordinates computed in the vertex shader
    // (zb8v_v.cg / blur8v_f.cg): the 8 reads of the stored 3D become non-dependent (measured: the ONE pass is 2.0 ms of GPU
    // with them computed per fragment). The same samples and weights.
    const bool zb_vary_env_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_VARY"); return e && *e == '1'; }();
    bool zb_vary_ = false;   // (made)
    Prog zb8v_v_, blur8v_f_;
    SceGxmVertexProgram* zb8v_vp_ = nullptr;
    int zb_live_scenes() const { return zb_one_ ? 1 : zb_taps8_ ? 2 : zb_merge_ ? 3 : 4; }   // this run's chain: its scenes a blurred frame
    // the merged pass (passes 0 + 1) into the current scene; false: no fragment program
    bool zb_merge_pass(const SceGxmTexture* src) {
        Prog& p = blur01_f_;
        SceGxmFragmentProgram* f = fragment_program(p, fsq_v_, BlendKey{});
        if (!f) return false;
        set_vp(fsq_vp_);
        set_fp(f);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        bind_tex(p, "src", *src);
        bind_tex(p, "mask", !(zb_.radial && zb_.mask < textures_.size()) ? white_.t
                            : zb_mask_clamp_ ? sampled(textures_[zb_.mask], false, true, true) : textures_[zb_.mask].t);   // (as zb_pass mode 0)
        const float steps = zbm_bits_ > 0 ? float(1u << unsigned(zbm_bits_)) : 0.0f;
        const float a[4] = {steps, 0.0f, zbm_round_ ? 0.5f : 0.0f, zb_.flip ? 1.0f : 0.0f};
        const float b[4] = {zb_.centre[0], zb_.centre[1], zb_.radius[0], zb_.radius[1]};
        const float c[4] = {zb_.zoom[0][0], zb_.zoom[0][1], zb_.gain, zb_.radial ? 1.0f : 0.0f};   // (pass 1 = zoom 0, as zb_pass(1, 0))
        const float d[4] = {float(zb_w_), float(zb_h_), 1.0f / float(zb_w_), 1.0f / float(zb_h_)};
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;
        zb_set(fb, p, "a", a, 4);
        zb_set(fb, p, "b", b, 4);
        zb_set(fb, p, "c", c, 4);
        zb_set(fb, p, "d", d, 4);
        set_stream(corners_);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
        return true;
    }
    // B3VITA_GXM_ZOOMBLUR_MERGE_VERIFY: this blurred frame's passes 0 + 1 both ways (before the live chain rewrites the buffers)
    void zbm_check(const SceGxmTexture& src) {
        const int w = zb_w_, h = zb_h_;
        const unsigned stride = align_up(unsigned(w), 8u);
        const bool lp = live_pass_;
        live_pass_ = false;
        auto read = [&](std::vector<std::uint8_t>& out) {
            sceGxmFinish(ctx_);
            out.resize(std::size_t(w) * std::size_t(h) * 4);
            const std::uint8_t* q = static_cast<const std::uint8_t*>(zb_mem_[1].base);
            for (int y = 0; y < h; ++y) std::memcpy(out.data() + std::size_t(y) * w * 4, q + std::size_t(y) * stride * 4, std::size_t(w) * 4);
        };
        auto begin = [&](int k) {
            sceGxmBeginScene(ctx_, 0, zb_rt_, nullptr, nullptr, nullptr, &zb_surf_[k], nullptr);
            state_forget();
            cur_w_ = w;
            cur_h_ = h;
            set_full_viewport();
        };
        std::vector<std::uint8_t> r, s;
        begin(0);   // blur_f's pass 0 into buffer 0, its pass 1 into buffer 1 (the original programs)
        zb_pass(0, -1, &src, BlendKey{}, true);
        gt_kick(false);
        sceGxmEndScene(ctx_, nullptr, nullptr);
        begin(1);
        zb_pass(1, 0, &zb_tex_[0], BlendKey{}, true);
        gt_kick(false);
        sceGxmEndScene(ctx_, nullptr, nullptr);
        read(r);
        std::memset(zb_mem_[1].base, 0x5A, std::size_t(stride) * std::size_t(h) * 4);   // (a merged pass that draws nothing shows)
        begin(1);
        const bool drawn = zb_merge_pass(&src);
        gt_kick(false);
        sceGxmEndScene(ctx_, nullptr, nullptr);
        read(s);
        live_pass_ = lp;
        cur_w_ = kW;
        cur_h_ = kH;
        std::size_t n = 0, rgb = 0, alpha = 0, lsb1 = 0;
        int mx = 0;
        for (std::size_t i = 0; i < r.size() && i < s.size(); ++i) {
            const int v = std::abs(int(r[i]) - int(s[i]));
            if (!v) continue;
            ++n;
            ((i & 3) == 3 ? alpha : rgb) += 1;
            lsb1 += v == 1;
            mx = std::max(mx, v);
        }
        ++zbm_checks_;
        const bool bad = drawn && n;
        zbm_bad_ += bad;
        if ((bad && !zbm_keep_) || !drawn) zb_merge_ = false;
        std::printf("[b3gfx] RACE-60 ZB-MERGE check (B3VITA_GXM_ZOOMBLUR_MERGE_VERIFY %d) blurred frame %llu (frame %llu, %s, amount %.3f, %dx%d, "
                    "FRAC %d rnd %d): %s (%zu bytes differ, %zu RGB, %zu alpha, max %d, %zu at 1 LSB); checks %llu, bad %llu%s\n",
                    zbm_verify_, (unsigned long long)(zbm_seen_ - 1), (unsigned long long)frames_, zb_.radial ? "radial" : "directional",
                    double(zb_.amount), w, h, zbm_bits_, int(zbm_round_), !drawn ? "NOT CHECKED" : n ? "DIFFER" : "identical", n, rgb, alpha, mx,
                    lsb1, (unsigned long long)zbm_checks_, (unsigned long long)zbm_bad_,
                    zb_merge_ ? (bad ? " (B3VITA_GXM_ZOOMBLUR_MERGE_KEEP 1: kept)" : "") : ": MERGE off");
        std::fflush(stdout);
    }
    // draw_frame (before the path's choice): this frame's blur (as the SDL backend's zoom_blur)
    bool zb_frame(const FrameParams& fp, int rk) {
        zb_ = ZbFrame{};
        if (zb_on_ && !zb_made_ && low_.ok) zb_make();   // at the first frame (a compile is ~seconds: never at the first boost)
        if (!zb_on_ || rk != 0 || !low_.ok) return false;
        if (fp.dblur.amount > 0) {   // CB3DirectionalBlur::Render: BlurOut (s), BlurIn (1 / s^2), BlurOut (s^4)
            float sx = fp.dblur.zoom[0], sy = fp.dblur.zoom[1];
            for (int k = 0; k < 3; ++k) {
                const bool in = k == 1;
                zb_.zoom[k][0] = in ? 1.0f / sx : sx;
                zb_.zoom[k][1] = in ? 1.0f / sy : sy;
                sx *= sx;
                sy *= sy;
            }
            zb_.centre[0] = fp.dblur.centre[0];
            zb_.centre[1] = fp.dblur.centre[1];
            zb_.amount = std::min(fp.dblur.amount, 1.0f);
            zb_.on = true;
        } else if (fp.blur.amount > 0 && fp.blur.mask < textures_.size()) {   // CB3RadialBlur::Render: BlurOut (z, z^2, z^4)
            float zx = fp.blur.uv_scale[0], zy = fp.blur.uv_scale[1];
            for (int k = 0; k < 3; ++k) { zb_.zoom[k][0] = zx; zb_.zoom[k][1] = zy; zx *= zx; zy *= zy; }
            zb_.radial = true;
            for (int k = 0; k < 2; ++k) { zb_.centre[k] = fp.blur.centre[k]; zb_.radius[k] = fp.blur.radius[k]; }
            zb_.gain = 136.0f / 128.0f;
            zb_.colour = fp.blur.colour;
            zb_.amount = fp.blur.amount;
            zb_.flip = fp.blur.flip;
            zb_.mask = fp.blur.mask;
            zb_.on = true;
        }
        if (!zb_ok_) zb_.on = false;
        zbh_count(fp);
        return zb_.on;
    }
    void zb_make() {
        zb_made_ = true;
        blur_f_.prog = compile("blur_f.cg", kCg_blur_f, false);
        if (!blur_f_.prog || sceGxmShaderPatcherRegisterProgram(patcher_, blur_f_.prog, &blur_f_.id) < 0) {
            std::printf("[b3gfx] PLAY-4 zoom blur (B3VITA_GXM_ZOOMBLUR): blur_f.cg not compiled: off\n");
            std::fflush(stdout);
            return;
        }
        const int w = std::max(16, res_tgt_w() / zb_div_), h = std::max(16, res_tgt_h() / zb_div_);   // (half the largest 3D size: one pair for both)
        const unsigned stride = align_up(unsigned(w), 8u), bytes = 4u * stride * unsigned(h);
        SceGxmRenderTargetParams rp{};
        rp.width = std::uint16_t(w);
        rp.height = std::uint16_t(h);
        rp.scenesPerFrame = 4;
        rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rp.driverMemBlock = -1;
        const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        GpuTag gt_mem1_zoomblur(kGpuTagZoomblur);   // the census's tag
        (void)RW;   // (B3VITA_GXM_ZOOMBLUR_CDRAM: zbcd_alloc, CDRAM first when set; 2: the target's driver memory too)
        if ((zbcd_ >= 2 ? create_rt(rp, &zb_rt_, "zoom blur", true) : sceGxmCreateRenderTarget(&rp, &zb_rt_)) < 0 || !zbcd_alloc(bytes, zb_mem_[0]) ||
            !zbcd_alloc(bytes, zb_mem_[1])) {
            std::printf("[b3gfx] PLAY-4 zoom blur: no %dx%d target / memory: off\n", w, h);
            std::fflush(stdout);
            return;
        }
        zb_w_ = w;
        zb_h_ = h;
        for (int k = 0; k < 2; ++k) {
            sceGxmColorSurfaceInit(&zb_surf_[k], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                   SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(w), unsigned(h), stride, zb_mem_[k].base);
            sceGxmTextureInitLinearStrided(&zb_tex_[k], zb_mem_[k].base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, unsigned(w), unsigned(h), 4u * stride);
            sceGxmTextureSetMinFilter(&zb_tex_[k], SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(&zb_tex_[k], SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetUAddrMode(&zb_tex_[k], SCE_GXM_TEXTURE_ADDR_CLAMP);
            sceGxmTextureSetVAddrMode(&zb_tex_[k], SCE_GXM_TEXTURE_ADDR_CLAMP);
        }
        zb_ok_ = true;
        std::printf("[b3gfx] PLAY-4 zoom blur (B3VITA_GXM_ZOOMBLUR 1): on: the game's radial / directional blur in two %dx%d buffers\n", w, h);
        std::printf("[b3gfx] BLUR-3 zoom blur: buffers 1/%d of the 3D (the PS2's H: 1/2), radial mask %s (B3NATIVE_BLUR_MASKCLAMP), "
                    "B3NATIVE_RADIAL_BLUR %s\n", zb_div_, zb_mask_clamp_ ? "CLAMP as the PS2" : "REPEAT (before BLUR-3)",
                    std::getenv("B3NATIVE_RADIAL_BLUR") ? std::getenv("B3NATIVE_RADIAL_BLUR") : "(unset)");
        // The new programs through the shader cache, at the same first frame as blur_f (never at a boost); their fragment
        // programs made here too
        auto prog = [&](Prog& p, const char* name, const char* src) {
            p.prog = compile(name, src, false);
            if (!p.prog || sceGxmShaderPatcherRegisterProgram(patcher_, p.prog, &p.id) < 0) {
                p.prog = nullptr;
                std::printf("[b3gfx] L60 WP-4 zoom blur: %s not compiled: its lever off\n", name);
                return false;
            }
            return fragment_program(p, fsq_v_, BlendKey{}) != nullptr;
        };
        if (zb_split_env_)   // (TAPS 8 without SPLIT: its pass 0 is blur_f's)
            zb_split_ = prog(blur0_f_, "blur0_f.cg", kCg_blur0_f) && prog(blur1_f_, "blur1_f.cg", kCg_blur1_f) &&
                        prog(blur2_f_, "blur2_f.cg", kCg_blur2_f) && fragment_program(blur2_f_, fsq_v_, zb_blend()) != nullptr;
        if (zb_taps8_env_) zb_taps8_ = prog(blur8_f_, "blur8_f.cg", kCg_blur8_f);
        if (zb_one_env_) {
            zb_one_ = prog(blur8m_f_, "blur8m_f.cg", kCg_blur8m_f);
            if (zb_one_ && zb_vary_env_) {
                zb8v_v_.prog = compile("zb8v_v.cg", kCg_zb8v_v, true);
                blur8v_f_.prog = compile("blur8v_f.cg", kCg_blur8v_f, false);
                zb_vary_ = zb8v_v_.prog && blur8v_f_.prog && sceGxmShaderPatcherRegisterProgram(patcher_, zb8v_v_.prog, &zb8v_v_.id) >= 0 &&
                           sceGxmShaderPatcherRegisterProgram(patcher_, blur8v_f_.prog, &blur8v_f_.id) >= 0 && (zb8v_vp_ = vertex_program(zb8v_v_, true)) &&
                           fragment_program(blur8v_f_, zb8v_v_, BlendKey{}) != nullptr;
                std::printf("[b3gfx] FX-1 zoom blur ONE taps as varyings (B3VITA_GXM_ZOOMBLUR_VARY 1): %s\n", zb_vary_ ? "on" : "zb8v_v / blur8v_f not made: off");
            }
            std::printf("[b3gfx] BLUR-4 zoom blur ONE (B3VITA_GXM_ZOOMBLUR_ONE 1): %s\n",
                        zb_one_ ? "on: the chain as one scene (8 taps from the stored 3D, the mask in alpha)" : "blur8m_f.cg not made: off");
        }
        if (zb_fold_env_) zb_fold_ = prog(copy_blur_f_, "copy_blur_f.cg", kCg_copy_blur_f);
        if (zbm_env_) {
            zb_merge_ = prog(blur01_f_, "blur01_f.cg", kCg_blur01_f);
            std::printf("[b3gfx] RACE-60 ZB-MERGE (B3VITA_GXM_ZOOMBLUR_MERGE 1): %s; FRAC %d rnd %d, VERIFY %d, KEEP %d%s\n",
                        zb_merge_ ? "passes 0 + 1 as one scene (3 blur scenes a blurred frame)" : "blur01_f.cg not made: off", zbm_bits_,
                        int(zbm_round_), zbm_verify_, int(zbm_keep_), zb_taps8_ ? " (TAPS 8 on: its own chain, not merged)" : "");
        }
        fragment_program(blur_f_, fsq_v_, zb_blend());
        if (zb_split_env_ || zb_verify_) zb_layout_line();
        if (zb_split_env_ || zb_fold_env_ || zb_taps8_env_ || zb_verify_)
            std::printf("[b3gfx] L60 WP-4 zoom blur: SPLIT %d, FOLD %d, TAPS %d (%d blur scenes a blurred frame), VERIFY %d\n", int(zb_split_),
                        int(zb_fold_), zb_taps8_ ? 8 : 3, zb_taps8_ ? 2 : 4, zb_verify_);
        std::fflush(stdout);
    }
    BlendKey zb_blend() {   // the composite's: SRC_ALPHA / ONE_MINUS_SRC_ALPHA on RGB, alpha kept
        return blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_SRC_ALPHA, SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                     SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE,
                     SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B);
    }
    // A zoom blur uniform is written with at most the floats its parameter holds: the split programs read fewer components,
    // and a 4-float sceGxmSetUniformDataF to a 2-float parameter fails silently (leaving stale values)
    void zb_set(void* fb, Prog& p, const char* name, const float* v, unsigned n) {
        const SceGxmProgramParameter* prm = p.param(name);
        if (!prm) return;
        const unsigned cap = sceGxmProgramParameterGetComponentCount(prm) * std::max(1u, unsigned(sceGxmProgramParameterGetArraySize(prm)));
        set(fb, p, name, v, std::min(n, std::max(1u, cap)));
    }
    // (once, at zb_make: each zoom blur program's a / b / c as the compiler laid them out, the default uniform buffer's size)
    void zb_layout_line() {
        std::printf("[b3gfx] L60 WP-4 fix 2 zoom blur uniforms (resource index / components / array size; default buffer bytes):");
        auto one = [](const char* tag, Prog& p) {
            if (!p.prog) return;
            std::printf(" %s [%u B]", tag, unsigned(sceGxmProgramGetDefaultUniformBufferSize(p.prog)));
            for (const char* n : {"a", "b", "c"}) {
                const SceGxmProgramParameter* prm = p.param(n);
                if (prm)
                    std::printf(" %s %u/%u/%u", n, unsigned(sceGxmProgramParameterGetResourceIndex(prm)),
                                unsigned(sceGxmProgramParameterGetComponentCount(prm)), unsigned(sceGxmProgramParameterGetArraySize(prm)));
                else std::printf(" %s -", n);
            }
            std::printf(";");
        };
        one("blur_f", blur_f_);
        one("blur0_f", blur0_f_);
        one("blur1_f", blur1_f_);
        one("blur2_f", blur2_f_);
        std::printf("\n");
    }
    // mode 0 / 1 / 2 as blur_f.cg (orig: blur_f.cg itself, else the split program when SPLIT is on); mode 8: TAPS 8's pass
    void zb_pass(int mode, int pass, const SceGxmTexture* src, const BlendKey& bk, bool orig = false) {
        const float zx = pass >= 0 ? zb_.zoom[pass][0] : 0, zy = pass >= 0 ? zb_.zoom[pass][1] : 0;
        const float a[4] = {float(mode), zb_.amount, zb_.colour, zb_.flip ? 1.0f : 0.0f};
        const float b[4] = {zb_.centre[0], zb_.centre[1], zb_.radius[0], zb_.radius[1]};
        const float c[4] = {zx, zy, zb_.gain, zb_.radial ? 1.0f : 0.0f};
        const bool split = zb_split_ && !orig;
        const bool vary = mode == 9 && zb_vary_;   // (FX-1: the taps as varyings)
        Prog& p = vary ? blur8v_f_ : mode == 9 ? blur8m_f_ : mode == 8 ? blur8_f_ : !split ? blur_f_ : mode == 0 ? blur0_f_ : mode == 1 ? blur1_f_ : blur2_f_;
        SceGxmFragmentProgram* f = fragment_program(p, vary ? zb8v_v_ : fsq_v_, bk);
        if (!f) return;
        set_vp(vary ? zb8v_vp_ : fsq_vp_);
        set_fp(f);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        bind_tex(p, "src", *src);
        if (mode == 0 || mode == 9)   // (the PS2's CLAMP addressing unless B3NATIVE_BLUR_MASKCLAMP=0)
            bind_tex(p, "mask", !(zb_.radial && zb_.mask < textures_.size()) ? white_.t
                                : zb_mask_clamp_ ? sampled(textures_[zb_.mask], false, true, true) : textures_[zb_.mask].t);
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;
        if (mode == 8 || mode == 9) {   // tap k: the zooms of k's bits multiplied, gain^(bits) (mode 9: x pass 0's gain too)
            float z[8][2], g[8];
            for (int k = 0; k < 8; ++k) {
                z[k][0] = z[k][1] = 1.0f;
                g[k] = mode == 9 ? zb_.gain : 1.0f;
                for (int j = 0; j < 3; ++j)
                    if (k >> j & 1) {
                        z[k][0] *= zb_.zoom[j][0];
                        z[k][1] *= zb_.zoom[j][1];
                        g[k] *= zb_.gain;
                    }
            }
            const float za[4] = {z[1][0], z[1][1], z[2][0], z[2][1]}, zbv[4] = {z[3][0], z[3][1], z[4][0], z[4][1]};
            const float zc[4] = {z[5][0], z[5][1], z[6][0], z[6][1]}, zd[4] = {z[7][0], z[7][1], g[0], 0};
            const float ga[4] = {g[1], g[2], g[3], g[4]}, gb[4] = {g[5], g[6], g[7], 0};
            if (mode == 9) {
                const float a9[4] = {zb_.radial && zb_.mask < textures_.size() ? 1.0f : 0.0f, 0, 0, zb_.flip ? 1.0f : 0.0f};
                zb_set(fb, p, "a", a9, 4);
            }
            if (vary) {   // the coordinates' uniforms in the vertex program
                void* vb = nullptr;
                reserve_v(&vb);
                vu_ok_ = false;
                zb_set(vb, zb8v_v_, "b", b, 4);
                zb_set(vb, zb8v_v_, "za", za, 4);
                zb_set(vb, zb8v_v_, "zb", zbv, 4);
                zb_set(vb, zb8v_v_, "zc", zc, 4);
                zb_set(vb, zb8v_v_, "zd", zd, 4);
            }
            zb_set(fb, p, "b", b, 4);
            zb_set(fb, p, "za", za, 4);
            zb_set(fb, p, "zb", zbv, 4);
            zb_set(fb, p, "zc", zc, 4);
            zb_set(fb, p, "zd", zd, 4);
            zb_set(fb, p, "ga", ga, 4);
            zb_set(fb, p, "gb", gb, 4);
        } else {
            zb_set(fb, p, "a", a, 4);   // (a program without one of a / b / c: set skips it; at most its floats)
            zb_set(fb, p, "b", b, 4);
            zb_set(fb, p, "c", c, 4);
        }
        set_stream(corners_);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
    }
    // the chain's scenes; the last one always writes buffer 1 (pass 3, or TAPS 8's pass 1)
    void zb_chain_draw(const SceGxmTexture& src, bool orig, bool four = false) {   // four: never TAPS 8 (the check's split chain)
        const bool one = zb_one_ && !orig && !four;   // BLUR-4: one scene into buffer 1
        const bool t8 = zb_taps8_ && !orig && !four && !one;
        // B3VITA_GXM_ZOOMBLUR_MERGE: passes 0 + 1 as one scene into buffer 1, then passes 2 and 3
        const bool mg = zb_merge_ && !orig && !four && !t8 && !one && fragment_program(blur01_f_, fsq_v_, BlendKey{}) != nullptr;
        const int n = one ? 1 : t8 ? 2 : mg ? 3 : 4;
        zbm_n_ += mg;
        for (int s = 0; s < n; ++s) {
            const int pass = one ? 1 : mg ? s + 1 : s;
            sceGxmBeginScene(ctx_, 0, zb_rt_, nullptr, nullptr, nullptr, &zb_surf_[pass & 1], nullptr);
            state_forget();
            cur_w_ = zb_w_;
            cur_h_ = zb_h_;
            set_full_viewport();
            if (one) zb_pass(9, -1, &src, BlendKey{}, orig);
            else if (mg && pass == 1) zb_merge_pass(&src);
            else if (pass == 0) zb_pass(0, -1, &src, BlendKey{}, orig);
            else if (t8) zb_pass(8, -1, &zb_tex_[0], BlendKey{}, orig);
            else zb_pass(1, pass - 1, &zb_tex_[(pass - 1) & 1], BlendKey{}, orig);
            gt_kick(false);   // an un-notified scene's work kicked
            if (sc_on_) sc_meta(kScBlur0 + pass, zb_rt_, &zb_surf_[pass & 1], nullptr, zb_w_, zb_h_);
            sc_end_blur(kScBlur0 + pass);   // notified on the live chain with B3VITA_GPU_SCENETIME 1
        }
        if (!orig) zb_scenes_ += unsigned(n);
    }
    // draw_frame, after the 3D scene (low_) and before the 2D + present scene: the 4 passes; zb_draw_ for scene_pass
    // B3VITA_GXM_ZOOMBLUR_HOLD / _GOV: this blurred frame holds (folds an earlier chain's buffer); decided once a frame
    bool zb_hold_take() {
        if (zb_hold_dec_ == frames_) return zb_hold_frame_ == frames_;
        zb_hold_dec_ = frames_;
        int hold_max = zb_hold_env_ > 0 ? 1 : 0;   // holds allowed in a row
        if (zb_gov_ms_ > 0.0f) {
            const float b = float(zbg_busy_ns_.load(std::memory_order_relaxed)) * 1e-6f;
            zbg_ema_ms_ += (b - zbg_ema_ms_) * 0.125f;
            if (zbg_ema_ms_ > zb_gov_ms_ + 2.0f) {
                hold_max = 3;
                ++zbg_heavy_n_;
            } else if (zbg_ema_ms_ > zb_gov_ms_) {
                hold_max = std::max(hold_max, 1);
            }
        }
        if (hold_max > 0 && !zb_src_ && zb_hold_run_ < hold_max && zb_hold_last_ + std::uint64_t(zb_hold_run_) + 1 == frames_) {   // the last chain's blur
            ++zb_hold_run_;
            zb_hold_prev_ = true;
            ++zb_hold_n_;
            zb_hold_frame_ = frames_;
            return true;
        }
        zb_hold_prev_ = false;
        zb_hold_run_ = 0;
        zb_hold_last_ = frames_;   // (this frame draws the chain)
        return false;
    }
    void zb_chain() {
        if (!zb_.on) return;
        if (zb_hold_take()) {
            cur_w_ = kW;
            cur_h_ = kH;
            zb_draw_ = true;
            br_prepare();
            ++zb_n_[zb_.radial ? 0 : 1];
            zb_amount_sum_ += zb_.amount;
            zb_zoom_sum_ += 0.5 * double(zb_.zoom[0][0] + zb_.zoom[0][1]);
            return;
        }
        const std::uint64_t t0 = now_ns();
        SceGxmTexture src = zb_src_ ? *zb_src_ : low_.tex;   // (the 3D: bilinear here; BLURONE: the display buffer's)
        sceGxmTextureSetMinFilter(&src, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&src, SCE_GXM_TEXTURE_FILTER_LINEAR);
        if (zb_verify_ > 0 && zbv_seen_++ % std::uint64_t(zb_verify_) == 0) zb_check(src);   // (before the live chain)
        if (zb_merge_ && zbm_verify_ > 0 && zbm_seen_++ % std::uint64_t(zbm_verify_) == 0) zbm_check(src);   // (before the live chain)
        sc_chain_live_ = true;
        zb_chain_draw(src, false);
        sc_chain_live_ = false;
        zbcd_check(src);
        cur_w_ = kW;
        cur_h_ = kH;
        zb_draw_ = true;
        if (!zb_src_) br_prepare();   // the present's centre / ring split
        ++zb_n_[zb_.radial ? 0 : 1];
        zb_amount_sum_ += zb_.amount;
        zb_zoom_sum_ += 0.5 * double(zb_.zoom[0][0] + zb_.zoom[0][1]);
        if (zb_shots_left_ > 0 && zb_.amount >= 0.3f && (zb_.radial || zb_shot_any_) && t0 - zb_shot_ns_ > 2000000000ull) {   // this frame shot as drawn
            zb_shot_ns_ = t0;
            --zb_shots_left_;
            const unsigned long v = static_cast<unsigned long>(b3vita_vblank());
            shots_.insert(shots_.begin(), v);
            std::printf("[b3gfx] PLAY-4 zoom blur shot at VBlank %lu: %s, amount %.3f, colour %.3f, centre (%.3f, %.3f), radius (%.3f, %.3f), zooms "
                        "(%.4f %.4f) (%.4f %.4f) (%.4f %.4f), buffers %dx%d\n", v, zb_.radial ? "radial" : "directional", double(zb_.amount),
                        double(zb_.colour), double(zb_.centre[0]), double(zb_.centre[1]), double(zb_.radius[0]), double(zb_.radius[1]),
                        double(zb_.zoom[0][0]), double(zb_.zoom[0][1]), double(zb_.zoom[1][0]), double(zb_.zoom[1][1]), double(zb_.zoom[2][0]),
                        double(zb_.zoom[2][1]), zb_w_, zb_h_);
        }
        zb_ns_ += now_ns() - t0;
    }
    // scene_pass mode 3, right after the 3D's copy: the blurred picture over it (zb_draw_: this frame's chain ran)
    void zb_composite() {
        if (!zb_draw_) return;
        if (zb_folded_) {   // the copy was the fold (the composite in it)
            zb_folded_ = false;
            return;
        }
        zb_pass(2, -1, &zb_tex_[1], zb_blend());
    }
    // B3VITA_GXM_ZOOMBLUR_FOLD: scene_pass mode 3's copy of the 3D with the composite in it; false: not this frame
    bool zb_fold_copy(const SceGxmTexture* scene) {
        if (!zb_draw_ || !zb_fold_ || !scene) return false;
        br_fold(*scene);   // (BLUR-RING: centre + ring, else zb_fold_draw)
        zb_folded_ = true;
        ++zb_fold_n_;
        return true;
    }
    void zb_fold_draw(const SceGxmTexture& scene) {
        if (live_pass_ && bl_fold(scene)) return;   // FX-1: the fold with the bloom's add (the live present only, not the checks)
        SceGxmFragmentProgram* f = fragment_program(copy_blur_f_, fsq_v_, BlendKey{});
        if (!f) return;
        const float a[4] = {0, zb_.amount, zb_.colour, 0};
        set_vp(fsq_vp_);
        set_fp(f);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        set_cull(SCE_GXM_CULL_NONE);
        bind_tex(copy_blur_f_, "scene", scene);
        bind_tex(copy_blur_f_, "blur", zb_tex_[1]);
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;
        set(fb, copy_blur_f_, "a", a, 4);
        set_stream(corners_);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
    }
    // B3VITA_GXM_ZOOMBLUR_VERIFY: this blurred frame both ways at the blur's size, before the live chain: the original
    // chain + blended composite against this run's (SPLIT / TAPS 8, blur2_f, the fold), each read back after sceGxmFinish
    void zb_check(const SceGxmTexture& src) {
        const int w = zb_w_, h = zb_h_;
        const unsigned stride = align_up(unsigned(w), 8u);
        if (!zbv_ok_) {
            GpuTag gt_mem1_zoomblur(kGpuTagZoomblur);   // the census's tag
            if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4u * stride * unsigned(h),
                           SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE, zbv_mem_)) {
                std::printf("[b3gfx] L60 WP-4 zoom blur check (B3VITA_GXM_ZOOMBLUR_VERIFY): NOT CHECKED (no %dx%d buffer)\n", w, h);
                std::fflush(stdout);
                zbv_seen_ = 1;
                zb_verify_ = 0;
                return;
            }
            sceGxmColorSurfaceInit(&zbv_surf_, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                   SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(w), unsigned(h), stride, zbv_mem_.base);
            zbv_ok_ = true;
        }
        const bool lp = live_pass_;
        live_pass_ = false;
        auto read = [&](const Block& blk, std::vector<std::uint8_t>& out) {
            sceGxmFinish(ctx_);
            out.resize(std::size_t(w) * std::size_t(h) * 4);
            const std::uint8_t* p = static_cast<const std::uint8_t*>(blk.base);
            for (int y = 0; y < h; ++y) std::memcpy(out.data() + std::size_t(y) * w * 4, p + std::size_t(y) * stride * 4, std::size_t(w) * 4);
        };
        // kind 0: copy + blended composite (orig programs or this run's), 1: the fold
        auto final_scene = [&](int kind, bool orig) {
            std::memset(zbv_mem_.base, 0x5A, std::size_t(stride) * std::size_t(h) * 4);
            sceGxmBeginScene(ctx_, 0, zb_rt_, nullptr, nullptr, nullptr, &zbv_surf_, nullptr);
            state_forget();
            cur_w_ = w;
            cur_h_ = h;
            set_full_viewport();
            if (kind == 1) zb_fold_draw(low_.tex);
            else {
                const float one[4] = {1, 0, 0, 0};
                fullscreen(copy_f_, BlendKey{}, "scale", one, &low_.tex, false);
                zb_pass(2, -1, &zb_tex_[1], zb_blend(), orig);
            }
            sceGxmEndScene(ctx_, nullptr, nullptr);
        };
        struct D { std::size_t n = 0, rgb = 0; int max = 0; double sum = 0; };
        auto diff = [](const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y) {
            D d;
            for (std::size_t i = 0; i < x.size() && i < y.size(); ++i) {
                const int v = std::abs(int(x[i]) - int(y[i]));
                d.n += v != 0;
                d.rgb += v != 0 && (i & 3) != 3;
                d.max = std::max(d.max, v);
                d.sum += v;
            }
            if (!x.empty()) d.sum /= double(x.size());
            return d;
        };
        std::vector<std::uint8_t> c_ref, f_ref, c_split, f_split, c_new, f_blend, f_fold, p0_ref, p0_split;
        if (zb_split_) {   // pass 0 (mode 0) alone both ways, so a split difference is placed at mode 0 or 1
            for (int k = 0; k < 2; ++k) {
                sceGxmBeginScene(ctx_, 0, zb_rt_, nullptr, nullptr, nullptr, &zb_surf_[0], nullptr);
                state_forget();
                cur_w_ = w;
                cur_h_ = h;
                set_full_viewport();
                zb_pass(0, -1, &src, BlendKey{}, k == 0);
                gt_kick(false);
                sceGxmEndScene(ctx_, nullptr, nullptr);
                read(zb_mem_[0], k == 0 ? p0_ref : p0_split);
            }
        }
        // each blur pass (mode 1) alone both ways from the original chain's input (passes before it blur_f's), and
        // the composite (mode 2) alone over the original chain's last buffer, so a difference is placed at its pass
        D dp[4] = {}, dm2{};
        auto chain_to = [&](int last, bool split_last) {   // passes 0..last; the last one split when split_last
            for (int pass = 0; pass <= last; ++pass) {
                sceGxmBeginScene(ctx_, 0, zb_rt_, nullptr, nullptr, nullptr, &zb_surf_[pass & 1], nullptr);
                state_forget();
                cur_w_ = w;
                cur_h_ = h;
                set_full_viewport();
                const bool orig = pass < last || !split_last;
                if (pass == 0) zb_pass(0, -1, &src, BlendKey{}, orig);
                else zb_pass(1, pass - 1, &zb_tex_[(pass - 1) & 1], BlendKey{}, orig);
                gt_kick(false);
                sceGxmEndScene(ctx_, nullptr, nullptr);
            }
        };
        if (zb_split_)
            for (int k = 1; k < 4; ++k) {
                std::vector<std::uint8_t> r, s;
                chain_to(k, false);
                read(zb_mem_[k & 1], r);
                chain_to(k, true);
                read(zb_mem_[k & 1], s);
                dp[k] = diff(r, s);
            }
        zb_chain_draw(src, true);
        read(zb_mem_[1], c_ref);
        final_scene(0, true);
        read(zbv_mem_, f_ref);
        if (zb_split_) {   // blur2_f's composite over the same buffer
            std::vector<std::uint8_t> f_m2;
            final_scene(0, false);
            read(zbv_mem_, f_m2);
            dm2 = diff(f_ref, f_m2);
        }
        if (zb_split_) {   // SPLIT alone (4 passes, blur2_f's composite): byte-exact whatever TAPS is
            zb_chain_draw(src, false, true);
            read(zb_mem_[1], c_split);
            final_scene(0, false);
            read(zbv_mem_, f_split);
        }
        zb_chain_draw(src, false);   // this run's chain (TAPS 8's when on)
        zb_scenes_ -= unsigned((zb_split_ ? 4 : 0) + zb_live_scenes());   // (the check's own scenes not counted)
        if (zb_merge_ && !zb_taps8_) --zbm_n_;   // (nor its merged chain)
        read(zb_mem_[1], c_new);
        final_scene(0, false);
        read(zbv_mem_, f_blend);
        if (zb_fold_) {
            final_scene(1, false);
            read(zbv_mem_, f_fold);
        }
        live_pass_ = lp;
        cur_w_ = kW;
        cur_h_ = kH;
        const D d0 = zb_split_ ? diff(p0_ref, p0_split) : D{};
        const D dc = zb_split_ ? diff(c_ref, c_split) : D{}, db = zb_split_ ? diff(f_ref, f_split) : D{}, dt = diff(c_ref, c_new),
                df = zb_fold_ ? diff(f_blend, f_fold) : D{}, dw = diff(f_ref, zb_fold_ ? f_fold : f_blend);
        ++zbv_runs_;
        const bool split_bad = zb_split_ && (d0.n || dc.n || db.n || dp[1].n || dp[2].n || dp[3].n || dm2.n), fold_bad = zb_fold_ && df.max > 1;
        zbv_bad_split_ += split_bad;
        zbv_bad_fold_ += fold_bad;
        std::printf("[b3gfx] L60 WP-4 zoom blur check (B3VITA_GXM_ZOOMBLUR_VERIFY %d) blurred frame %llu (frame %llu, %s, amount %.3f, %dx%d): "
                    "SPLIT %d FOLD %d TAPS %d; split: pass 0 (mode 0) %zu bytes differ (%zu RGB, max %d), chain's last buffer %zu bytes "
                    "differ (max %d), blended composite %zu differ (max %d); "
                    "this run's chain against the original %zu bytes differ (max %d, mean abs %.4f); fold against the blend %zu differ, %zu "
                    "RGB, max %d; whole against the original %zu bytes differ, %zu RGB, max %d, mean abs %.4f; %llu checks, split differed "
                    "%llu, fold past 1 LSB %llu%s%s\n",
                    zb_verify_, (unsigned long long)(zbv_seen_ - 1), (unsigned long long)frames_, zb_.radial ? "radial" : "directional",
                    double(zb_.amount), w, h, int(zb_split_), int(zb_fold_), zb_taps8_ ? 8 : 3, d0.n, d0.rgb, d0.max, dc.n, dc.max, db.n, db.max,
                    dt.n, dt.max, dt.sum, df.n, df.rgb, df.max, dw.n, dw.rgb, dw.max, dw.sum, (unsigned long long)zbv_runs_, (unsigned long long)zbv_bad_split_,
                    (unsigned long long)zbv_bad_fold_, split_bad ? ": SPLIT DIFFERS, off for the run" : "",
                    fold_bad ? ": FOLD DIFFERS past 1 LSB, off for the run" : "");
        if (zb_split_)
            std::printf("[b3gfx] L60 WP-4 zoom blur check per pass (blurred frame %llu, frame %llu): pass 1 (mode 1) %zu bytes differ (%zu RGB, "
                        "max %d), pass 2 (mode 1) %zu (%zu RGB, max %d), pass 3 (mode 1) %zu (%zu RGB, max %d), composite (mode 2) alone %zu "
                        "(%zu RGB, max %d)\n", (unsigned long long)(zbv_seen_ - 1), (unsigned long long)frames_, dp[1].n, dp[1].rgb, dp[1].max,
                        dp[2].n, dp[2].rgb, dp[2].max, dp[3].n, dp[3].rgb, dp[3].max, dm2.n, dm2.rgb, dm2.max);
        std::fflush(stdout);
        if (split_bad) zb_split_ = false;
        if (fold_bad) zb_fold_ = false;
    }

    // the largest 3D target's size (the 960 one when made, else the run's own)
    int res_tgt_w() const { return std::max({low_.w, res_tgt_[0].ok ? res_tgt_[0].w : 0, res_tgt_[1].ok ? res_tgt_[1].w : 0}); }
    int res_tgt_h() const { return std::max({low_.h, res_tgt_[0].ok ? res_tgt_[0].h : 0, res_tgt_[1].ok ? res_tgt_[1].h : 0}); }

    void play4_line() {   // every 300 frames
        if (dr_.ups) {
            std::printf("[b3gfx] PLAY-4 dynamic buffers: %llu updates (%.1f KB a frame), %llu racing the GPU (in place while the frame that drew "
                        "the old contents was not shown; by size < 1 KB %llu, < 16 KB %llu, < 256 KB %llu, more %llu); B3VITA_GXM_DYNBUF %d: %llu "
                        "waits for the frame fence (%s; %.3f ms each, max %.2f), %llu timed out (%d ms), copies made %llu (%llu KB, since start)\n",
                        (unsigned long long)dr_.ups, double(dr_.bytes) / 1024.0 / 300.0, (unsigned long long)dr_.racing,
                        (unsigned long long)dr_.race_by_size[0], (unsigned long long)dr_.race_by_size[1], (unsigned long long)dr_.race_by_size[2],
                        (unsigned long long)dr_.race_by_size[3], db_n_, (unsigned long long)dr_.waits, db_gpu_fence_ ? "GPU done or shown" : "shown",
                        dr_.waits ? double(dr_.wait_ns) / 1e6 / double(dr_.waits) : 0.0, double(dr_.wait_max) / 1e6, (unsigned long long)dr_.timeouts,
                        db_wait_ms_, (unsigned long long)dr_.copies, (unsigned long long)(dr_.copy_bytes >> 10));
            dr_.ups = dr_.bytes = dr_.racing = dr_.waits = dr_.wait_ns = dr_.wait_max = dr_.timeouts = 0;
            for (auto& v : dr_.race_by_size) v = 0;
        }
        if (zb_on_ && (zb_n_[0] || zb_n_[1])) {
            const std::uint64_t n = zb_n_[0] + zb_n_[1];
            std::printf("[b3gfx] PLAY-4 zoom blur: %llu frames radial, %llu directional (amount mean %.3f, first zoom mean %.4f); its passes' CPU "
                        "%.3f ms a blurred frame\n", (unsigned long long)zb_n_[0], (unsigned long long)zb_n_[1], zb_amount_sum_ / double(n),
                        zb_zoom_sum_ / double(n), double(zb_ns_) / 1e6 / double(n));
            if (zb_split_env_ || zb_fold_env_ || zb_taps8_env_ || zb_one_env_)
                std::printf("[b3gfx] L60 WP-4 zoom blur: SPLIT %d, FOLD %d, TAPS %d, ONE %d: %.2f blur scenes a blurred frame, %llu copies folded "
                            "(of %llu blurred frames)\n", int(zb_split_), int(zb_fold_), zb_taps8_ ? 8 : 3, int(zb_one_), double(zb_scenes_) / double(n),
                            (unsigned long long)zb_fold_n_, (unsigned long long)n);
            if (zb_hold_env_ || zb_gov_ms_ > 0.0f)
                std::printf("[b3gfx] RACE-FPS2 ZOOMBLUR_HOLD %d GOV %.1f: %llu of %llu blurred frames folded an earlier frame's blur (no chain "
                            "scene); %llu frames over GOV + 2 ms (GPU average now %.2f ms); %llu held frames as one scene\n", int(zb_hold_env_),
                            double(zb_gov_ms_), (unsigned long long)zb_hold_n_, (unsigned long long)n, (unsigned long long)zbg_heavy_n_,
                            double(zbg_ema_ms_), (unsigned long long)zb_hold_one_n_);
            zb_hold_n_ = zbg_heavy_n_ = zb_hold_one_n_ = 0;
            if (zbm_env_)
                std::printf("[b3gfx] RACE-60 ZB-MERGE (B3VITA_GXM_ZOOMBLUR_MERGE 1%s): %llu of %llu blurred frames merged (3 blur scenes); checks "
                            "%llu, bad %llu\n", zb_merge_ ? "" : ", off", (unsigned long long)zbm_n_, (unsigned long long)n,
                            (unsigned long long)zbm_checks_, (unsigned long long)zbm_bad_);
            zbm_n_ = 0;
            zb_scenes_ = zb_fold_n_ = 0;
            zb_zoom_sum_ = 0;
            zb_n_[0] = zb_n_[1] = 0;
            zb_ns_ = 0;
            zb_amount_sum_ = 0;
        }
    }
