    // ==== FX-1: the sun corona and lens flare (CB3SunRenderer::RenderCorona 0x24BF60) on GXM (B3VITA_GXM_SUN, default 0) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). The view fills FrameParams::sun_sprites every day frame (the corona + up to
    // 12 lens-flare secondaries, docs/native-renderer.md 21) and the PC backend draws them; the Vita never did (as of
    // 2026-11-19 "not drawn yet: the sun corona"). Drawn here before the 2D stage (in the one-scene frame after the 3D; in
    // the two-scene frame after the present's copy of the 3D), additive on RGB (ALPHA 0x48: Cs x As + Cd), no depth test.
    // As (OcclusionTest 0x24C7E0: the share of a +-7 px box around the sun where Z is still 0, the sky): a GXM visibility
    // query in the scene with the 3D, after the post-fog draws: the box at z = 0 tested GREATER_EQUAL (passes only where the
    // depth is still 0: the Vita's sky lands on the far plane, mesh_v.cg) against the same box with no test; read back two
    // frames later (the PS2's own test is a frame late). B3VITA_GXM_SUN_OCC=0: As = 1 (no test).
    const int sun_env_ = [] { const char* e = std::getenv("B3VITA_GXM_SUN"); return e && *e ? std::atoi(e) : 0; }();
    const bool sun_occ_env_ = [] { const char* e = std::getenv("B3VITA_GXM_SUN_OCC"); return !(e && *e == '0'); }();
    // B3VITA_GXM_SUN_SHOTS=<n>: the first n frames that draw the sprites with As >= 0.5, 2 s apart, shot as drawn (a line each)
    int sun_shots_left_ = [] { const char* e = std::getenv("B3VITA_GXM_SUN_SHOTS"); return e && *e ? std::clamp(std::atoi(e), 0, 16) : 0; }();
    std::uint64_t sun_shot_ns_ = 0;
    static constexpr int kSunMax = 13, kSunRing = 6, kVisCores = 4, kVisStride = 128;   // (indices: 2 a ring slot)
    struct SunVtx { float pos[2], uv[2], rgb[3]; };
    bool sun_made_ = false, sun_ok_ = false, vis_ok_ = false;
    Prog sunq_v_, sunq_f_;
    SceGxmVertexProgram* sun_vp_ = nullptr;
    Block sun_mem_, vis_mem_;
    std::uint16_t* sun_idx_ = nullptr;               // 6 indices a quad
    std::uint64_t sun_slot_frame_[kSunRing] = {};    // the frame (frames_ + 1) a vertex / query slot was used for (0: never)
    bool sun_slot_q_[kSunRing] = {};                 // the slot's query was drawn
    float sun_as_ = 1.0f;                            // the last As read
    int sun_n_ = 0;                                  // this frame's sprites
    bool sun_frame_on_ = false, sun_queried_ = false, sun_drawn_ = false;
    std::uint64_t sun_frames_ = 0, sun_draws_ = 0, sun_queries_ = 0, sun_reads_ = 0, sun_late_ = 0, sun_empty_ = 0;
    double sun_as_sum_ = 0;

    void sun_make() {
        sun_made_ = true;
        sunq_v_.prog = compile("sunq_v.cg", kCg_sunq_v, true);
        sunq_f_.prog = compile("sunq_f.cg", kCg_sunq_f, false);
        if (!sunq_v_.prog || !sunq_f_.prog || sceGxmShaderPatcherRegisterProgram(patcher_, sunq_v_.prog, &sunq_v_.id) < 0 ||
            sceGxmShaderPatcherRegisterProgram(patcher_, sunq_f_.prog, &sunq_f_.id) < 0) {
            std::printf("[b3gfx] FX-1 sun corona (B3VITA_GXM_SUN %d): sunq_v / sunq_f not made: off\n", sun_env_);
            std::fflush(stdout);
            return;
        }
        SceGxmVertexAttribute va[3]{};
        unsigned n = 0;
        auto attr = [&](const char* name, unsigned off, unsigned comps) {
            const SceGxmProgramParameter* prm = sunq_v_.param(name);
            if (!prm) return;
            va[n].streamIndex = 0;
            va[n].offset = std::uint16_t(off);
            va[n].format = std::uint8_t(SCE_GXM_ATTRIBUTE_FORMAT_F32);
            va[n].componentCount = std::uint8_t(comps);
            va[n].regIndex = std::uint16_t(sceGxmProgramParameterGetResourceIndex(prm));
            ++n;
        };
        attr("pos", 0, 2);
        attr("tuv", 8, 2);
        attr("col", 16, 3);
        SceGxmVertexStream vs{};
        vs.stride = sizeof(SunVtx);
        vs.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;
        if (n != 3 || sceGxmShaderPatcherCreateVertexProgram(patcher_, sunq_v_.id, va, n, &vs, 1, &sun_vp_) < 0 || !sun_vp_) {
            std::printf("[b3gfx] FX-1 sun corona: vertex program not made (%u attributes): off\n", n);
            std::fflush(stdout);
            return;
        }
        const unsigned vbytes = unsigned(kSunRing * (kSunMax + 1) * 4 * sizeof(SunVtx)), ibytes = unsigned(6 * (kSunMax + 1) * 2);
        GpuTag gt_mem1_inst(kGpuTagInst);   // (the census counts it with the instance records)
        if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, align_up(vbytes + ibytes, 4096u), SCE_GXM_MEMORY_ATTRIB_READ, sun_mem_)) {
            std::printf("[b3gfx] FX-1 sun corona: no vertex memory: off\n");
            std::fflush(stdout);
            return;
        }
        sun_idx_ = reinterpret_cast<std::uint16_t*>(static_cast<std::uint8_t*>(sun_mem_.base) + vbytes);
        for (int q = 0; q <= kSunMax; ++q) {
            const std::uint16_t b = std::uint16_t(4 * q);
            const std::uint16_t v[6] = {b, std::uint16_t(b + 1), std::uint16_t(b + 2), std::uint16_t(b + 1), std::uint16_t(b + 3), std::uint16_t(b + 2)};
            std::memcpy(sun_idx_ + 6 * q, v, sizeof v);
        }
        if (sun_occ_env_) {
            if (gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4096u, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE, vis_mem_)) {
                std::memset(vis_mem_.base, 0, 4096u);
                const int r = sceGxmSetVisibilityBuffer(ctx_, vis_mem_.base, kVisStride);
                vis_ok_ = r >= 0;
                std::printf("[b3gfx] FX-1 sun corona: visibility buffer %s (%d)\n", vis_ok_ ? "set" : "REFUSED: no occlusion test (As 1)", r);
            } else std::printf("[b3gfx] FX-1 sun corona: no visibility memory: no occlusion test (As 1)\n");
        }
        sun_ok_ = fragment_program(sunq_f_, sunq_v_, sun_blend()) != nullptr && (!vis_ok_ || fragment_program(sunq_f_, sunq_v_, sun_qblend()) != nullptr);
        std::printf("[b3gfx] FX-1 sun corona (B3VITA_GXM_SUN %d): %s; occlusion %s\n", sun_env_, sun_ok_ ? "on" : "fragment program not made: off",
                    vis_ok_ ? "a visibility query, read 2 frames late" : "off (As 1)");
        std::fflush(stdout);
    }
    BlendKey sun_blend() {   // Cs + Cd on RGB (As in the shader), frame alpha kept
        return blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO,
                     SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B);
    }
    BlendKey sun_qblend() {   // the query's box: nothing written
        return blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ZERO,
                     SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_COLOR_MASK_NONE);
    }
    std::uint32_t vis_count(int index) const {
        const std::uint32_t* v = static_cast<const std::uint32_t*>(vis_mem_.base);
        std::uint32_t s = 0;
        for (int c = 0; c < kVisCores; ++c) s += v[c * (kVisStride / 4) + index];
        return s;
    }
    // draw_frame, before the frame's scenes: this frame's sprites into the vertex ring, the query slot zeroed, an older
    // query's answer read
    void sun_frame(const FrameParams& fp) {
        sun_frame_on_ = sun_queried_ = sun_drawn_ = false;
        sun_n_ = 0;
        if (sun_env_ <= 0) return;
        if (!sun_made_) sun_make();
        if (!sun_ok_) return;
        const std::uint64_t tag = frames_ + 1, done = db_done();
        if (vis_ok_) {   // the newest slot whose frame the GPU finished, if it is newer than the last read
            int best = -1;
            for (int s = 0; s < kSunRing; ++s)
                if (sun_slot_q_[s] && sun_slot_frame_[s] && sun_slot_frame_[s] <= done && (best < 0 || sun_slot_frame_[s] > sun_slot_frame_[best])) best = s;
            if (best >= 0) {
                const std::uint32_t vis = vis_count(2 * best), all = vis_count(2 * best + 1);
                sun_as_ = all ? std::min(1.0f, float(vis) / float(all)) : 0.0f;
                sun_slot_q_[best] = false;   // (read once)
                ++sun_reads_;
                for (int s = 0; s < kSunRing; ++s)   // older answers no longer wanted
                    if (sun_slot_q_[s] && sun_slot_frame_[s] < sun_slot_frame_[best]) sun_slot_q_[s] = false;
            }
        }
        if (fp.sun_sprites.empty() || fp.sun_texture >= textures_.size()) {
            ++sun_empty_;
            return;
        }
        const int s = int(frames_ % kSunRing);
        if (sun_slot_frame_[s] && sun_slot_frame_[s] > done) {   // the GPU may still read this slot: none this frame
            ++sun_late_;
            return;
        }
        sun_slot_frame_[s] = tag;
        sun_slot_q_[s] = false;
        if (vis_ok_) {
            std::uint32_t* v = static_cast<std::uint32_t*>(vis_mem_.base);
            for (int c = 0; c < kVisCores; ++c) v[c * (kVisStride / 4) + 2 * s] = v[c * (kVisStride / 4) + 2 * s + 1] = 0;
        }
        SunVtx* q = reinterpret_cast<SunVtx*>(static_cast<std::uint8_t*>(sun_mem_.base) + std::size_t(s) * (kSunMax + 1) * 4 * sizeof(SunVtx));
        auto quad = [&](SunVtx* o, const float r[4], const float uv[4], const float* rgb) {
            for (int c = 0; c < 4; ++c) {
                const int tx = c & 1, ty = c >> 1;   // corners (0,0) (1,0) (0,1) (1,1), as sun.vert's lerps
                o[c].pos[0] = tx ? r[2] : r[0];
                o[c].pos[1] = ty ? r[3] : r[1];
                o[c].uv[0] = tx ? uv[2] : uv[0];
                o[c].uv[1] = ty ? uv[3] : uv[1];
                for (int k = 0; k < 3; ++k) o[c].rgb[k] = rgb ? rgb[k] : 0.0f;
            }
        };
        const int n = int(std::min<std::size_t>(fp.sun_sprites.size(), kSunMax));
        for (int k = 0; k < n; ++k) quad(q + 4 * k, fp.sun_sprites[k].rect, fp.sun_sprites[k].uv, fp.sun_sprites[k].rgb);
        const float* b = fp.sun_box;
        const bool box = vis_ok_ && fp.sun_occlusion && b[2] > b[0] && b[3] > b[1];
        if (box) {
            const float zero[4] = {0, 0, 0, 0};
            quad(q + 4 * kSunMax, b, zero, nullptr);
        }
        sun_n_ = n;
        sun_frame_on_ = true;
        sun_box_on_ = box;
        sun_occ_frame_ = fp.sun_occlusion;
        ++sun_frames_;
    }
    bool sun_box_on_ = false, sun_occ_frame_ = true;
    const SunVtx* sun_verts() const {
        return reinterpret_cast<const SunVtx*>(static_cast<const std::uint8_t*>(sun_mem_.base) +
                                               std::size_t(frames_ % kSunRing) * (kSunMax + 1) * 4 * sizeof(SunVtx));
    }
    // scene_pass at the 2D stage's start: the query in a scene with this frame's 3D (once a frame), the sprites in a scene
    // that shows the 3D (once a frame)
    void sun_phase6(const FrameParams& fp, int mode, bool two_d, bool under) {
        if (!sun_frame_on_ || !live_pass_) return;
        if (!two_d && sun_box_on_ && !sun_queried_) sun_query();
        if (mode != 1 && (!two_d || under) && !sun_drawn_) sun_draw(fp);
    }
    void sun_query() {
        SceGxmFragmentProgram* f = fragment_program(sunq_f_, sunq_v_, sun_qblend());
        if (!f) return;
        const int s = int(frames_ % kSunRing);
        set_vp(sun_vp_);
        set_fp(f);
        set_cull(SCE_GXM_CULL_NONE);
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;
        const float pz[4] = {0, 0, 0, 0};
        set(fb, sunq_f_, "p", pz, 4);
        bind_tex(sunq_f_, "tex", white_.t);
        set_stream(sun_verts());
        for (int pass = 0; pass < 2; ++pass) {   // 0: where the depth is still 0 (the sky), 1: the whole box
            const unsigned idx = unsigned(2 * s + pass);
            sceGxmSetFrontVisibilityTestIndex(ctx_, idx);
            sceGxmSetBackVisibilityTestIndex(ctx_, idx);
            sceGxmSetFrontVisibilityTestOp(ctx_, SCE_GXM_VISIBILITY_TEST_OP_INCREMENT);
            sceGxmSetBackVisibilityTestOp(ctx_, SCE_GXM_VISIBILITY_TEST_OP_INCREMENT);
            sceGxmSetFrontVisibilityTestEnable(ctx_, SCE_GXM_VISIBILITY_TEST_ENABLED);
            sceGxmSetBackVisibilityTestEnable(ctx_, SCE_GXM_VISIBILITY_TEST_ENABLED);
            set_depth(pass == 0 ? SCE_GXM_DEPTH_FUNC_GREATER_EQUAL : SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
            sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, sun_idx_ + 6 * kSunMax, 6);
        }
        sceGxmSetFrontVisibilityTestEnable(ctx_, SCE_GXM_VISIBILITY_TEST_DISABLED);
        sceGxmSetBackVisibilityTestEnable(ctx_, SCE_GXM_VISIBILITY_TEST_DISABLED);
        sun_slot_q_[s] = true;
        sun_queried_ = true;
        ++sun_queries_;
    }
    void sun_draw(const FrameParams& fp) {
        SceGxmFragmentProgram* f = fragment_program(sunq_f_, sunq_v_, sun_blend());
        if (!f || !sun_n_) return;
        const float as = vis_ok_ && sun_occ_frame_ ? sun_as_ : 1.0f;
        sun_drawn_ = true;
        sun_as_sum_ += as;
        if (!(as > 0.0f)) return;   // (nothing to add)
        set_vp(sun_vp_);
        set_fp(f);
        set_cull(SCE_GXM_CULL_NONE);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;
        const float p[4] = {as, 0, 0, 0};
        set(fb, sunq_f_, "p", p, 4);
        bind_tex(sunq_f_, "tex", sampled(textures_[fp.sun_texture], false, true, true));
        set_stream(sun_verts());
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, sun_idx_, unsigned(6 * sun_n_));
        ++sun_draws_;
        if (sun_shots_left_ > 0 && as >= 0.5f) {
            const std::uint64_t t = now_ns();
            if (t - sun_shot_ns_ > 2000000000ull) {
                sun_shot_ns_ = t;
                --sun_shots_left_;
                const unsigned long v = static_cast<unsigned long>(b3vita_vblank());
                shots_.insert(shots_.begin(), v);
                std::printf("[b3gfx] FX-1 sun corona shot at VBlank %lu: %d sprites, As %.3f\n", v, sun_n_, double(as));
            }
        }
    }
    void sun_line() {   // every 300 frames
        if (sun_env_ <= 0 || !(sun_frames_ || sun_empty_)) return;
        std::printf("[b3gfx] FX-1 sun corona (B3VITA_GXM_SUN %d): %llu frames with sprites, %llu drawn, %llu without (none asked), %llu slot "
                    "busy; queries %llu, answers read %llu, mean As %.3f (last %.3f)\n", sun_env_, (unsigned long long)sun_frames_,
                    (unsigned long long)sun_draws_, (unsigned long long)sun_empty_, (unsigned long long)sun_late_, (unsigned long long)sun_queries_,
                    (unsigned long long)sun_reads_, sun_frames_ ? sun_as_sum_ / double(sun_frames_) : 0.0, double(sun_as_));
        sun_frames_ = sun_draws_ = sun_empty_ = sun_late_ = sun_queries_ = sun_reads_ = 0;
        sun_as_sum_ = 0;
    }
