    // ---- The menu movie's colour conversion on the GPU (B3NATIVE_MOVIE_GPUCSC, default 0) ----
    // The worker still makes the strips (the guest's bytes: game state exact) and the side fill's sums, but writes the picture's
    // Y / Cb / Cr planes (337 KB) into its GPU-mapped block instead of the 900 KB RGBA image (mpeg2_decoder.cpp Pipe::convert).
    // update_texture_yuv points the movie's texture at one of two RGBA buffers of its own (CDRAM, else uncached main memory)
    // and queues the conversion: one scene per new picture (movie_csc_f.cg), run before the next scene pass begins (mc_run:
    // never inside a scene). The shader's integer arithmetic is exact, so the frame samples the same bytes as the CPU's image.
    // The planes are held (Tex::ref, zc_retire) until the frame that replaced them is shown. Anything that does not fit (a size
    // not a multiple of 16, planes not in a block, no shader / target / memory) is converted on the CPU (b3host::movie_csc_ref).
    // B3NATIVE_MOVIE_GPUCSC_VERIFY=<n>: every n-th conversion waited for and compared with movie_csc_ref; =2 also has the worker
    // compare movie_csc_ref with its strips every 30th picture.
    const int mc_env_ = hv_env_i("B3NATIVE_MOVIE_GPUCSC", 0);
    const int mc_verify_ = std::max(0, hv_env_i("B3NATIVE_MOVIE_GPUCSC_VERIFY", 0));
    Prog mcsc_f_;
    int mc_state_ = 0;   // 0 not tried, 1 ready, 2 not compiled (every picture on the CPU)
    struct McOut {
        int w = 0, h = 0, next = 0;
        bool ok = false;
        SceGxmRenderTarget* rt = nullptr;
        Block mem[2];
        SceGxmColorSurface surf[2];
        const std::uint8_t* last = nullptr;   // the planes of the picture the texture shows
    };
    std::map<TextureId, McOut> mc_out_;   // (by texture id; a node never moves)
    struct McJob { TextureId id; const std::uint8_t* planes; int w, h; McOut* out; int k; };
    std::vector<McJob> mc_jobs_;
    std::uint64_t mc_pictures_ = 0, mc_scenes_ = 0, mc_same_ = 0, mc_cpu_ = 0, mc_checked_ = 0, mc_bad_ = 0, mc_bytes_bad_ = 0;
    int mc_max_diff_ = 0;
    bool mc_ready() {
        if (mc_state_ == 0) {
            mc_state_ = 2;
            mcsc_f_.prog = compile("movie_csc_f.cg", kCg_movie_csc_f, false);   // (the shader cache: compiled once)
            if (mcsc_f_.prog && sceGxmShaderPatcherRegisterProgram(patcher_, mcsc_f_.prog, &mcsc_f_.id) >= 0 &&
                fragment_program(mcsc_f_, fsq_v_, BlendKey{}) != nullptr)
                mc_state_ = 1;
            else mcsc_f_.prog = nullptr;
            std::printf("[b3gfx] MENU-60 movie GPU colour conversion (B3NATIVE_MOVIE_GPUCSC %d, VERIFY %d): movie_csc_f.cg %s\n", mc_env_,
                        mc_verify_, mc_state_ == 1 ? "ready" : "NOT COMPILED: every picture converted on the CPU");
            std::fflush(stdout);
        }
        return mc_state_ == 1;
    }
    McOut* mc_target(TextureId id, int w, int h) {
        McOut& o = mc_out_[id];
        if (o.ok && o.w == w && o.h == h) return &o;
        if (o.w == w && o.h == h) return nullptr;
        if (o.ok) {   // another size: the old target and buffers given back once the GPU is done with them
            sceGxmFinish(ctx_);
            if (o.rt) sceGxmDestroyRenderTarget(o.rt);
            for (Block& b : o.mem) gpu_free(b);
        }
        o = McOut{};
        o.w = w;
        o.h = h;
        SceGxmRenderTargetParams rp{};
        rp.width = std::uint16_t(w);
        rp.height = std::uint16_t(h);
        rp.scenesPerFrame = 1;
        rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        rp.driverMemBlock = -1;
        const unsigned RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE, bytes = 4u * unsigned(w) * unsigned(h);
        auto block = [&](Block& b) {
            return gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, bytes, RW, b) || gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, bytes, RW, b);
        };
        if (sceGxmCreateRenderTarget(&rp, &o.rt) < 0) o.rt = nullptr;
        o.ok = o.rt && block(o.mem[0]) && block(o.mem[1]);
        for (int k = 0; k < 2 && o.ok; ++k)
            o.ok = sceGxmColorSurfaceInit(&o.surf[k], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR, SCE_GXM_COLOR_SURFACE_SCALE_NONE,
                                          SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, unsigned(w), unsigned(h), unsigned(w), o.mem[k].base) >= 0;
        std::printf("[b3gfx] MENU-60 movie GPU colour conversion: a %dx%d target, two %u KB buffers in %s: %s\n", w, h, bytes / 1024u,
                    o.mem[0].where == 1 ? "CDRAM" : "main memory", o.ok ? "made" : "NOT MADE (its pictures on the CPU)");
        std::fflush(stdout);
        return o.ok ? &o : nullptr;
    }
    void update_texture_yuv(TextureId& id, int w, int h, const std::uint8_t* planes, std::shared_ptr<const void> keep) override {
        upq_run();   // (the order of the queued jobs kept)
        if (id != kNone) su_drop(true, id);   // another image (its kept copy goes)
        McOut* out = nullptr;
        if (mc_env_ <= 0 || !zc_on_ || !keep || !planes || w < 16 || h < 16 || (w & 15) != 0 || (h & 15) != 0 || w > 2048 || h > 2048 ||
            !zc::owns(planes, std::size_t(w) * std::size_t(h) * 3u / 2u) || !mc_ready() || !(out = mc_target(id, w, h))) {
            ++mc_cpu_;
            Device::update_texture_yuv(id, w, h, planes, std::move(keep));
            return;
        }
        b3rmark::M rm_up(b3rmark::kUpload);
        B3PERF_SCOPE(kUpload);
        zc_release();
        const bool have = id != kNone && id < textures_.size();
        if (have && textures_[id].ref && out->last == planes && textures_[id].w == w && textures_[id].h == h &&
            (textures_[id].mem == out->mem[0].base || textures_[id].mem == out->mem[1].base)) {
            ++mc_same_;   // (the same picture again: never rewritten while held)
            return;
        }
        Tex t;
        if (have) {
            Tex& x = textures_[id];
            if (x.w == w && x.h == h && !x.pal && !x.swz) t.own = x.ref ? x.own : x.mem;   // (its pool memory kept for a later copy)
            t.pre_ver = x.pre_ver + 1;   // decisions made again
            if (x.ref) zc_retire(std::move(x.ref));
        }
        const int k = out->next;
        out->next ^= 1;
        out->last = planes;
        t.w = w;
        t.h = h;
        t.stride = unsigned(w);
        t.mem = static_cast<std::uint8_t*>(out->mem[k].base);
        t.amin = 0xFF;   // (alpha 0xFF throughout)
        sceGxmTextureInitLinear(&t.t, t.mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, unsigned(w), unsigned(h), 0);
        sceGxmTextureSetMinFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        t.pal = t.swz = false;
        t.ref = std::move(keep);
        if (have) textures_[id] = std::move(t);
        else {
            textures_.push_back(std::move(t));
            id = TextureId(textures_.size() - 1);
        }
        const TextureId tid = id;
        mc_jobs_.erase(std::remove_if(mc_jobs_.begin(), mc_jobs_.end(), [&](const McJob& j) { return j.id == tid; }), mc_jobs_.end());
        mc_jobs_.push_back(McJob{tid, planes, w, h, out, k});
        ++mc_pictures_;
    }
    // the queued conversions, each its own scene (before any scene that samples them; never inside a scene)
    void mc_run() {
        if (mc_jobs_.empty() || in_scene_) return;
        for (const McJob& j : mc_jobs_) {
            SceGxmTexture tp[3];
            const std::uint8_t* base[3] = {j.planes, j.planes + std::size_t(j.w) * std::size_t(j.h),
                                           j.planes + std::size_t(j.w) * std::size_t(j.h) * 5u / 4u};
            for (int p = 0; p < 3; ++p) {
                const unsigned pw = unsigned(p ? j.w / 2 : j.w), ph = unsigned(p ? j.h / 2 : j.h);
                sceGxmTextureInitLinear(&tp[p], base[p], SCE_GXM_TEXTURE_FORMAT_L8, pw, ph, 0);
                sceGxmTextureSetMinFilter(&tp[p], SCE_GXM_TEXTURE_FILTER_POINT);
                sceGxmTextureSetMagFilter(&tp[p], SCE_GXM_TEXTURE_FILTER_POINT);
                sceGxmTextureSetUAddrMode(&tp[p], SCE_GXM_TEXTURE_ADDR_CLAMP);
                sceGxmTextureSetVAddrMode(&tp[p], SCE_GXM_TEXTURE_ADDR_CLAMP);
            }
            SceGxmFragmentProgram* fp = fragment_program(mcsc_f_, fsq_v_, BlendKey{});
            if (!fp) continue;
            sceGxmBeginScene(ctx_, 0, j.out->rt, nullptr, nullptr, nullptr, &j.out->surf[j.k], nullptr);
            state_forget();
            cur_w_ = j.w;
            cur_h_ = j.h;
            set_full_viewport();
            set_vp(fsq_vp_);
            set_fp(fp);
            set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
            set_cull(SCE_GXM_CULL_NONE);
            bind_tex(mcsc_f_, "ytex", tp[0]);
            bind_tex(mcsc_f_, "cbtex", tp[1]);
            bind_tex(mcsc_f_, "crtex", tp[2]);
            set_stream(corners_);
            sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
            sceGxmEndScene(ctx_, nullptr, nullptr);
            ++mc_scenes_;
            if (mc_verify_ > 0 && mc_scenes_ % std::uint64_t(mc_verify_) == 1u % std::uint64_t(mc_verify_)) mc_check(j);
        }
        mc_jobs_.clear();
        cur_w_ = kW;
        cur_h_ = kH;
        if (mc_scenes_ % 300 == 0 && mc_scenes_) mc_line();
    }
    void mc_check(const McJob& j) {
        sceGxmFinish(ctx_);
        std::vector<std::uint8_t> ref(std::size_t(j.w) * std::size_t(j.h) * 4u);
        b3host::movie_csc_ref(j.planes, j.w, j.h, ref.data());
        const std::uint8_t* got = static_cast<const std::uint8_t*>(j.out->mem[j.k].base);
        std::uint64_t bad = 0;
        int mx = 0;
        for (std::size_t i = 0; i < ref.size(); ++i)
            if (got[i] != ref[i]) {
                ++bad;
                mx = std::max(mx, std::abs(int(got[i]) - int(ref[i])));
            }
        ++mc_checked_;
        mc_bad_ += bad ? 1 : 0;
        mc_bytes_bad_ += bad;
        mc_max_diff_ = std::max(mc_max_diff_, mx);
        if (bad || mc_checked_ <= 3 || mc_checked_ % 30 == 0) {
            std::printf("[b3gfx] MENU-60 movie GPU colour conversion check (B3NATIVE_MOVIE_GPUCSC_VERIFY %d): picture %llu (%dx%d): %llu bytes "
                        "differ, max %d; %llu of %llu checks differ, max %d\n", mc_verify_, (unsigned long long)mc_scenes_, j.w, j.h,
                        (unsigned long long)bad, mx, (unsigned long long)mc_bad_, (unsigned long long)mc_checked_, mc_max_diff_);
            std::fflush(stdout);
        }
    }
    void mc_line() {
        const b3host::MovieImagePool& ip = b3host::movie_image_pool();
        std::printf("[b3gfx] MENU-60 movie GPU colour conversion (B3NATIVE_MOVIE_GPUCSC %d): %llu pictures, %llu scenes, %llu the same again, "
                    "%llu on the CPU here; worker: %llu pictures as planes, %llu converted on the CPU; verify (B3NATIVE_MOVIE_GPUCSC_VERIFY %d): "
                    "%llu checked, %llu differ (%llu bytes, max %d); worker check: %llu compared, %llu bytes differ\n",
                    mc_env_, (unsigned long long)mc_pictures_, (unsigned long long)mc_scenes_, (unsigned long long)mc_same_,
                    (unsigned long long)mc_cpu_, (unsigned long long)ip.planes.load(), (unsigned long long)ip.planes_cpu.load(), mc_verify_,
                    (unsigned long long)mc_checked_, (unsigned long long)mc_bad_, (unsigned long long)mc_bytes_bad_, mc_max_diff_,
                    (unsigned long long)ip.ref_checked.load(), (unsigned long long)ip.ref_differ.load());
        std::fflush(stdout);
    }
