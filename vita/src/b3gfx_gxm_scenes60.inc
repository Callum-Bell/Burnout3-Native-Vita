    // ==== Every scene of a live frame timed on the GPU, the targets' settings once, the zoom blur's buffers in CDRAM ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: scene_pass (sc_meta), the separate present, zb_chain_draw
    // (sc_end_blur), zb_make (zbcd_), zb_chain (zbcd_check), gpu_watch (sc_scene / sc_skip), the 300-frame lines (sc_line).
    // (1) B3VITA_GPU_SCENETIME=1 (needs B3VITA_GPU_NOTIFY): the blur chain's scenes get fragment notifications too (kind 8),
    //     and every completion of a live frame goes on one timeline: a scene's GPU time = done - max(its EndScene call, the
    //     previous scene done); its idle before = its EndScene call - the previous scene done (the CPU recording). A frame ends
    //     at its present (kinds 3 / 5 / 7). Once: each live scene's target settings. GXM's colour surface always loads its
    //     background; a scene whose first draw is an opaque full-screen one hides it in the tile.
    // (2) B3VITA_GXM_ZOOMBLUR_CDRAM=<n>: 1 = the blur's two buffers in CDRAM instead of uncached main memory; 2 = also its
    //     render target's driver memory. B3VITA_GXM_ZOOMBLUR_CDRAM_VERIFY=<n>: every n-th blurred frame the chain drawn again
    //     into a twin pair in the other memory and compared.
    const bool sc_on_ = [] { const char* e = std::getenv("B3VITA_GPU_SCENETIME"); return e && *e == '1'; }();
    const int zbcd_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_CDRAM"); return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0; }();
    const int zbcd_verify_ = [] { const char* e = std::getenv("B3VITA_GXM_ZOOMBLUR_CDRAM_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    enum { kScWhole, kSc3d, kSc2d, kScPresent, kScOne, kScReproj, kScPresentSep, kScBlur0, kScBlur1, kScBlur2, kScBlur3, kScN };
    static const char* sc_name(int l) {
        static const char* const n[kScN] = {"whole scene (GS frame)", "3D", "2D on the GS frame", "merged present (fold + 2D + x k)",
                                            "one scene (O5ONE / RES-G1)", "reprojected (WP-R)", "separate present", "blur pass 0",
                                            "blur pass 1", "blur pass 2", "blur pass 3"};
        return l >= 0 && l < kScN ? n[l] : "?";
    }
    bool sc_chain_live_ = false;   // (render thread) zb_chain's live chain: its scenes notified
    struct ScAcc { std::atomic<std::uint64_t> n{0}, gpu{0}, idle{0}, max{0}, wait{0}; } sc_acc_[kScN];
    std::atomic<std::uint64_t> sc_hist_[16] = {}, sc_frames_[2] = {}, sc_fgpu_[2] = {}, sc_fidle_[2] = {}, sc_fscn_[2] = {}, sc_fmax_[2] = {};
    std::uint64_t sc_prev_ = 0, sc_fg_ = 0, sc_fi_ = 0;   // (the watch thread)
    unsigned sc_fn_ = 0;
    bool sc_fblur_ = false;
    // the targets (render thread): the first live scene of each kind
    struct ScMeta { bool seen = false; int w = 0, h = 0, spf = 0; const void* data = nullptr; int ctype = -1, ds = 0, fl = -1, fs = -1; float bg = 0; } sc_meta_[kScN];
    bool sc_meta_done_ = false;
    void sc_meta(int l, SceGxmRenderTarget* rt, const SceGxmColorSurface* cs, const SceGxmDepthStencilSurface* ds, int w, int h) {
        if (!sc_on_ || l < 0 || l >= kScN || sc_meta_[l].seen) return;
        ScMeta& m = sc_meta_[l];
        m.seen = true;
        m.w = w;
        m.h = h;
        m.spf = rt == rt_ ? 2 : rt == zb_rt_ ? 4 : rt == o5_rt_ ? 1 : rt == low_.rt ? 1 : 0;
        m.data = cs ? sceGxmColorSurfaceGetData(cs) : nullptr;
        m.ctype = cs ? int(sceGxmColorSurfaceGetType(cs)) : -1;
        if (ds) {
            m.ds = ds_stencil(ds) ? 2 : 1;
            m.fl = int(sceGxmDepthStencilSurfaceGetForceLoadMode(ds));
            m.fs = int(sceGxmDepthStencilSurfaceGetForceStoreMode(ds));
            m.bg = sceGxmDepthStencilSurfaceGetBackgroundDepth(ds);
        }
    }
    const char* sc_where(const void* p) const {   // the colour memory: which block, where it lives
        auto in = [p](const Block& b) { return b.base && p >= b.base && static_cast<const char*>(p) < static_cast<const char*>(b.base) + b.size; };
        auto w = [](const Block& b) { return b.where == 1 ? "CDRAM" : b.where == 2 ? "phycont" : b.where == 3 ? "user" : "?"; };
        static char buf[64];
        const char* who = nullptr;
        const Block* blk = nullptr;
        for (int i = 0; i < nbufs_ && !blk; ++i) if (in(disp_[i])) { blk = &disp_[i]; who = "display"; }
        if (!blk && in(scene_)) { blk = &scene_; who = "GS frame"; }
        if (!blk && in(low_.col)) { blk = &low_.col; who = "3D low"; }
        for (int k = 0; k < 2 && !blk; ++k) if (in(zb_mem_[k])) { blk = &zb_mem_[k]; who = "blur buffer"; }
        if (!blk) return "other block";
        std::snprintf(buf, sizeof buf, "%s, %s", who, w(*blk));
        return buf;
    }
    // zb_chain_draw's EndScene: notified (kind 8, label l) on the live chain with the timer on
    void sc_end_blur(int l) {
        if (!(sc_on_ && sc_chain_live_ && gpu_notify_ && gnote_ && live_pass_)) {
            sceGxmEndScene(ctx_, nullptr, nullptr);
            return;
        }
        const std::uint64_t k = ++g_submitted_n_;
        SceGxmNotification n;
        n.address = gnote_ + (k % kNotes);
        n.value = unsigned(k);
        sceGxmEndScene(ctx_, nullptr, &n);
        {
            std::lock_guard<std::mutex> lk(gmu_);
            Pending p{k, now_ns(), 0, 8, -1};
            p.sl = std::int8_t(l);
            p.fr = std::uint32_t(frames_);
            g_pending_.push_back(p);
        }
        gcv_.notify_one();
    }
    // (the watch thread) a fragment completion of the live frame
    void sc_scene(const Pending& p, std::uint64_t done) {
        int l = p.sl;
        if (l < 0) l = p.kind == 0 ? kScWhole : p.kind == 1 ? kSc3d : p.kind == 2 ? kSc2d : p.kind == 3 ? kScPresent : p.kind == 5 ? kScOne
                       : p.kind == 7 ? kScReproj : -1;
        if (l < 0 || l >= kScN) return;
        const std::uint64_t st = std::max(p.call_ns, sc_prev_);
        std::uint64_t g = done > st ? done - st : 0, wt = 0;
        const std::uint64_t idle = sc_prev_ && sc_fn_ && p.call_ns > sc_prev_ ? p.call_ns - sc_prev_ : 0;
        if ((p.kind == 3 || p.kind == 5) && p.buf >= 0 && p.buf < 8) {   // (the wait for its display buffer)
            const std::uint64_t fr = g_buf_free_ns[p.buf].load(std::memory_order_acquire);
            if (fr > st && fr < done) wt = fr - st;
        }
        g -= std::min(g, wt);
        ScAcc& a = sc_acc_[l];
        a.n.fetch_add(1, std::memory_order_relaxed);
        a.gpu.fetch_add(g, std::memory_order_relaxed);
        a.idle.fetch_add(idle, std::memory_order_relaxed);
        a.wait.fetch_add(wt, std::memory_order_relaxed);
        if (g > a.max.load(std::memory_order_relaxed)) a.max.store(g, std::memory_order_relaxed);
        ++sc_fn_;
        sc_fg_ += g;
        sc_fi_ += idle;
        if (l >= kScBlur0) sc_fblur_ = true;
        sc_prev_ = done;
        if (p.kind == 3 || p.kind == 5 || p.kind == 7) {
            const int b = sc_fblur_ ? 1 : 0;
            sc_frames_[b].fetch_add(1, std::memory_order_relaxed);
            sc_fgpu_[b].fetch_add(sc_fg_, std::memory_order_relaxed);
            sc_fidle_[b].fetch_add(sc_fi_, std::memory_order_relaxed);
            sc_fscn_[b].fetch_add(sc_fn_, std::memory_order_relaxed);
            if (sc_fg_ > sc_fmax_[b].load(std::memory_order_relaxed)) sc_fmax_[b].store(sc_fg_, std::memory_order_relaxed);
            sc_hist_[std::min(sc_fn_, 15u)].fetch_add(1, std::memory_order_relaxed);
            sc_fn_ = 0;
            sc_fg_ = sc_fi_ = 0;
            sc_fblur_ = false;
        }
    }
    void sc_skip() {   // (the watch thread: a lost notification; the frame's chain starts again)
        sc_prev_ = sc_fg_ = sc_fi_ = 0;
        sc_fn_ = 0;
        sc_fblur_ = false;
    }
    void sc_line() {
        if (!sc_on_) return;
        if (!sc_meta_done_) {
            bool any = false;
            for (const ScMeta& m : sc_meta_) any = any || m.seen;
            if (any) {
                sc_meta_done_ = true;
                std::printf("[b3gfx] SCENES-60 targets (each live scene kind's first; every colour surface carries a background texture: its tiles "
                            "loaded unless hidden; MSAA none everywhere):");
                for (int l = 0; l < kScN; ++l) {
                    const ScMeta& m = sc_meta_[l];
                    if (!m.seen) continue;
                    char ds[96];
                    if (m.ds) std::snprintf(ds, sizeof ds, "%s, force load %s, force store %s, background %.1f", m.ds == 2 ? "DF32_S8" : "DF32",
                                            m.fl == int(SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED) ? "ON" : "off",
                                            m.fs == int(SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED) ? "ON" : "off", double(m.bg));
                    else std::snprintf(ds, sizeof ds, "none");
                    std::printf(" %s: %dx%d A8B8G8R8 %s (%s), target %d scenes a frame, depth %s;", sc_name(l), m.w, m.h,
                                m.ctype == int(SCE_GXM_COLOR_SURFACE_TILED) ? "tiled" : m.ctype == int(SCE_GXM_COLOR_SURFACE_LINEAR) ? "linear" : "swizzled/?",
                                m.data ? sc_where(m.data) : "-", m.spf, ds);
                }
                std::printf(" zoom blur memory: B3VITA_GXM_ZOOMBLUR_CDRAM %d\n", zbcd_);
            }
        }
        char part[kScN][120];
        for (int l = 0; l < kScN; ++l) {
            ScAcc& a = sc_acc_[l];
            const std::uint64_t n = a.n.exchange(0), g = a.gpu.exchange(0), i = a.idle.exchange(0), mx = a.max.exchange(0), w = a.wait.exchange(0);
            part[l][0] = 0;
            if (n)
                std::snprintf(part[l], sizeof part[l], " %s %u: %.2f ms (max %.1f), idle before %.2f, display wait %.2f;", sc_name(l), unsigned(n),
                              double(g) / double(n) / 1e6, double(mx) / 1e6, double(i) / double(n) / 1e6, double(w) / double(n) / 1e6);
        }
        char fr[2][160];
        for (int b = 0; b < 2; ++b) {
            const std::uint64_t n = sc_frames_[b].exchange(0), g = sc_fgpu_[b].exchange(0), i = sc_fidle_[b].exchange(0), s = sc_fscn_[b].exchange(0),
                                mx = sc_fmax_[b].exchange(0);
            fr[b][0] = 0;
            if (n)
                std::snprintf(fr[b], sizeof fr[b], " %s %u frames: %.2f scenes, GPU %.2f ms (max %.1f), idle between scenes %.2f ms;",
                              b ? "blurred" : "unblurred", unsigned(n), double(s) / double(n), double(g) / double(n) / 1e6, double(mx) / 1e6,
                              double(i) / double(n) / 1e6);
        }
        char hist[160];
        int o = 0;
        hist[0] = 0;
        for (int k = 0; k < 16; ++k)
            if (const std::uint64_t c = sc_hist_[k].exchange(0); c && o < int(sizeof hist) - 16) o += std::snprintf(hist + o, sizeof hist - o, " %d:%u", k, unsigned(c));
        std::printf("[b3gfx] SCENES-60 scene timer (B3VITA_GPU_SCENETIME 1; GPU = done - max(EndScene call, scene before done), display wait "
                    "apart; idle = EndScene call after the scene before done): scenes a frame%s;%s%s", hist, fr[1], fr[0]);
        for (int l = 0; l < kScN; ++l) std::printf("%s", part[l]);
        std::printf("\n");
    }
    // ---- (2) the blur buffers' memory: the verify's twin in the other memory ----
    Block zbt_mem_[2];
    SceGxmColorSurface zbt_surf_[2] = {};
    SceGxmTexture zbt_tex_[2] = {};
    bool zbt_tried_ = false, zbt_ok_ = false;
    std::uint64_t zbt_seen_ = 0, zbt_checks_ = 0, zbt_bad_ = 0;
    bool zbcd_alloc(unsigned bytes, Block& b) {   // zb_make's buffers
        const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        return (zbcd_ > 0 && gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, bytes, RW, b)) || gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, RW, b);
    }
    // zb_chain, after the live chain (src: the same 3D texture)
    void zbcd_check(const SceGxmTexture& src) {
        if (zbcd_verify_ <= 0 || zbt_seen_++ % std::uint64_t(zbcd_verify_) != 0) return;
        const unsigned stride = align_up(unsigned(zb_w_), 8u), bytes = 4u * stride * unsigned(zb_h_);
        if (!zbt_tried_) {
            zbt_tried_ = true;
            const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
            const bool live_cd = zb_mem_[0].where == 1;   // the twin in the other memory
            const SceKernelMemBlockType t = live_cd ? SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE : SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW;
            zbt_ok_ = gpu_block(t, bytes, RW, zbt_mem_[0]) && gpu_block(t, bytes, RW, zbt_mem_[1]);
            for (int k = 0; k < 2 && zbt_ok_; ++k) {
                sceGxmColorSurfaceInit(&zbt_surf_[k], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                       SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(zb_w_), unsigned(zb_h_), stride, zbt_mem_[k].base);
                sceGxmTextureInitLinearStrided(&zbt_tex_[k], zbt_mem_[k].base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, unsigned(zb_w_), unsigned(zb_h_), 4u * stride);
                sceGxmTextureSetMinFilter(&zbt_tex_[k], SCE_GXM_TEXTURE_FILTER_LINEAR);
                sceGxmTextureSetMagFilter(&zbt_tex_[k], SCE_GXM_TEXTURE_FILTER_LINEAR);
                sceGxmTextureSetUAddrMode(&zbt_tex_[k], SCE_GXM_TEXTURE_ADDR_CLAMP);
                sceGxmTextureSetVAddrMode(&zbt_tex_[k], SCE_GXM_TEXTURE_ADDR_CLAMP);
            }
            std::printf("[b3gfx] SCENES-60 blur CDRAM verify (B3VITA_GXM_ZOOMBLUR_CDRAM_VERIFY %d): live buffers in %s, twin in %s: %s\n", zbcd_verify_,
                        live_cd ? "CDRAM" : "main memory", live_cd ? "main memory" : "CDRAM", zbt_ok_ ? "made" : "NO MEMORY (no check)");
            std::fflush(stdout);
        }
        if (!zbt_ok_) return;
        for (int k = 0; k < 2; ++k) {   // (a pass that wrote nothing cannot match)
            std::memset(zbt_mem_[k].base, 0xA5, bytes);
            std::swap(zb_surf_[k], zbt_surf_[k]);
            std::swap(zb_tex_[k], zbt_tex_[k]);
        }
        const bool lp = live_pass_;
        live_pass_ = false;
        const std::uint64_t zs = zb_scenes_, zm = zbm_n_;   // (nor the merged-chain count)
        zb_chain_draw(src, false);
        zb_scenes_ = zs;
        zbm_n_ = zm;
        live_pass_ = lp;
        for (int k = 0; k < 2; ++k) {
            std::swap(zb_surf_[k], zbt_surf_[k]);
            std::swap(zb_tex_[k], zbt_tex_[k]);
        }
        cur_w_ = kW;
        cur_h_ = kH;
        sceGxmFinish(ctx_);
        std::uint64_t diff[2] = {};
        for (int k = 0; k < 2; ++k) {
            const std::uint8_t* a = static_cast<const std::uint8_t*>(zb_mem_[k].base);
            const std::uint8_t* b = static_cast<const std::uint8_t*>(zbt_mem_[k].base);
            for (int y = 0; y < zb_h_; ++y) {
                const std::size_t off = std::size_t(y) * stride * 4u;
                if (std::memcmp(a + off, b + off, std::size_t(zb_w_) * 4u) == 0) continue;
                for (int x = 0; x < zb_w_ * 4; ++x) diff[k] += a[off + x] != b[off + x];
            }
        }
        ++zbt_checks_;
        if (diff[0] || diff[1]) ++zbt_bad_;
        std::printf("[b3gfx] SCENES-60 blur CDRAM verify: check %llu (%dx%d, frame %llu): buffer 0 %llu bytes differ, buffer 1 %llu: %s; %llu of %llu "
                    "checks differ\n", (unsigned long long)zbt_checks_, zb_w_, zb_h_, (unsigned long long)frames_, (unsigned long long)diff[0],
                    (unsigned long long)diff[1], diff[0] || diff[1] ? "DIFFER" : "identical", (unsigned long long)zbt_bad_,
                    (unsigned long long)zbt_checks_);
        std::fflush(stdout);
    }
