    // ==== Crash debris sprites expanded on the GPU (B3NATIVE_POPCORN_GPU=1; optional, not exact) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: init (pg_compile, before the variant worker starts), vertex_program (the
    // "vw" attribute: popcorn_v.cg's V.w at offset 32, F32), draw_item (a Shading::kPopcornGpu item goes to pg_draw first), the
    // 300-frame stats (pg_line). Not exact: IEEE float in place of the PS2 float model; ST by slot parity. (2 is effects.cpp's
    // check mode, which draws the CPU build.)
    // The sprites (effects.cpp draw_popcorn) arrive as the tick's packed particles (four vertices a slot, uploaded once a tick)
    // and one DrawItem per array whose car_->zone[0..1] holds popcorn_v.cg's 32 uniform floats for this frame. The vertex program
    // is vita/shaders/popcorn_v.cg; the fragment program is the mesh_f.cg variant the CPU-built sprites take, else the uber
    // one; blend, depth (GEQUAL, no write), cull (none) and sampling (CLAMP_1) as draw_item gives. Not compiled / registered:
    // popcorn_gpu_ok() false and effects.cpp keeps the CPU build.
    // GPU safety: the vertex memory is the item's own buffer (DYNBUF's copy for the frame, fenced as every dynamic buffer).
    const int pg_env_ = [] { const char* e = std::getenv("B3NATIVE_POPCORN_GPU"); return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0; }();
    int pg_state_ = 0;   // 0 not made, 1 ready, 2 off
    Prog pg_v_;
    SceGxmVertexProgram* pg_vp_ = nullptr;
    struct PgCount {
        std::uint64_t draws = 0, sprites = 0, refused = 0, uber = 0, frames = 0, last_frame = ~0ull, printed = 0;
    } pg_;

    bool popcorn_gpu_ok() const override { return pg_state_ == 1; }

    // init, before the variant worker starts (compile's g_source is not shared then)
    void pg_compile() {
        if (pg_env_ != 1) return;
        auto off = [this](const char* why) {
            pg_state_ = 2;
            std::printf("[b3gfx] CRASH60 POPCORN-GPU (B3NATIVE_POPCORN_GPU %d): %s: off (the CPU build draws the popcorn)\n", pg_env_, why);
            std::fflush(stdout);
        };
        pg_v_.prog = compile("popcorn_v.cg", kCg_popcorn_v, true);
        if (!pg_v_.prog) return off("popcorn_v.cg not compiled");
        if (sceGxmShaderPatcherRegisterProgram(patcher_, pg_v_.prog, &pg_v_.id) < 0) return off("popcorn_v.cg not registered");
        if (!(pg_vp_ = vertex_program(pg_v_, false))) return off("no vertex program for popcorn_v.cg");
        pg_state_ = 1;
        std::printf("[b3gfx] CRASH60 POPCORN-GPU (B3NATIVE_POPCORN_GPU 1; NOT exact, owner option): on: the crash debris sprites expanded by "
                    "popcorn_v.cg from the tick's packed particles (inputs %s %s %s %s %s)\n",
                    pg_v_.param("pos") ? "pos" : "-", pg_v_.param("normal") ? "normal" : "-", pg_v_.param("uv") ? "uv" : "-",
                    pg_v_.param("vw") ? "vw" : "-", pg_v_.param("extra") ? "extra" : "-");
        std::fflush(stdout);
    }

    // draw_item's path for a Shading::kPopcornGpu item (true: handled, drawn or left out)
    bool pg_draw(const FrameParams& fp, const DrawItem& it, const float ld[3], const Buf& vb, const Buf& ib) {
        if (it.shading != Shading::kPopcornGpu) return false;
        if (pg_state_ != 1 || !it.car_) return true;   // (effects.cpp lists such items only when popcorn_gpu_ok())
        if (rr_rec_ && !rr_rec_bad_) rr_rec_bad_ = "a CRASH60 POPCORN-GPU draw (not recorded)";   // no tape with it
        // the fragment side as draw_item's for the CPU build's items: model 1, textured, no fog (post-fog), no alpha test
        const int fkey = (1 << 4) | (it.textured ? 1 : 0);
        Variant* fv = variants_ ? variant(false, fkey) : nullptr;
        Prog* fprog = fv ? &fv->prog : &mesh_f_;
        const BlendKey ibk = item_blend(it);
        SceGxmFragmentProgram* f = fragment_program(*fprog, pg_v_, ibk);
        if (!f && fv) {
            fprog = &mesh_f_;
            f = fragment_program(*fprog, pg_v_, ibk);
        }
        if (!f) {
            ++pg_.refused;
            return true;
        }
        if (fprog == &mesh_f_) ++pg_.uber;
        set_vp(pg_vp_);
        set_fp(f);
        depth_state(true, false);
        set_cull(SCE_GXM_CULL_NONE);
        Tex& tx = it.texture < textures_.size() ? textures_[it.texture] : white_;
        bind_tex(*fprog, "tex", sampled(tx, false, it.clamp_uv, it.clamp_uv, !fast_, mipnear_));
        const float* z = it.car_->zone[0];   // (zone[0], zone[1]: 32 contiguous floats)
        void* vu = nullptr;
        reserve_v(&vu);
        set(vu, pg_v_, "view_proj", fp.view_proj, 16);
        set(vu, pg_v_, "pc_t", z + 0, 4);
        set(vu, pg_v_, "pc_c0", z + 4, 4);
        set(vu, pg_v_, "pc_dc", z + 8, 4);
        set(vu, pg_v_, "pc_fade", z + 12, 4);
        set(vu, pg_v_, "pc_eye", z + 16, 4);
        set(vu, pg_v_, "pc_at", z + 20, 4);
        set(vu, pg_v_, "pc_sr", z + 24, 4);
        set(vu, pg_v_, "pc_up", z + 28, 4);
        vu_ok_ = 0;   // the context's buffer is not draw_item's / draw_car's values now
        const float tint[4] = {it.tint[0], it.tint[1], it.tint[2], it.blend_fix};
        const float light[4] = {ld[0], ld[1], ld[2], 0};
        const float params[4] = {0.0f, it.lighting, it.blend == Blend::kAlpha ? 1.0f : 0.0f, 1.0f};
        const float gs[4] = {float(it.gs_test), it.textured ? 1.0f : 0.0f, 1.0f, 0.0f};
        const float fogc[4] = {fp.fog_colour[0], fp.fog_colour[1], fp.fog_colour[2], 0.0f};
        const float atst[4] = {0, 0, 0, 0};
        void* fu = nullptr;
        reserve_f(&fu);
        set(fu, *fprog, "tint", tint, 4);
        set(fu, *fprog, "light_dir", light, 4);
        set(fu, *fprog, "params", params, 4);
        set(fu, *fprog, "gs", gs, 4);
        set(fu, *fprog, "fog", fp.fog, 4);
        set(fu, *fprog, "fog_colour", fogc, 4);
        set(fu, *fprog, "atst", atst, 4);
        fu_ok_ = 0;
        set_stream(vb.mem);
        ++stats_.draws;
        ++draws_;
        tris_ += it.index_count / 3;
        ++pg_.draws;
        pg_.sprites += it.index_count / 6;
        if (pg_.last_frame != frames_) {
            pg_.last_frame = frames_;
            ++pg_.frames;
        }
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, static_cast<const std::uint32_t*>(ib.mem) + it.first_index,
                   it.index_count);
        return true;
    }

    // the 300-frame stats block
    void pg_line() {
        if (pg_env_ != 1 || pg_.draws == pg_.printed) return;
        pg_.printed = pg_.draws;
        std::printf("[b3gfx] CRASH60 POPCORN-GPU (B3NATIVE_POPCORN_GPU 1): %llu draws (%llu sprites) in %llu frames; %llu refused (no fragment "
                    "program), %llu with the uber fragment program\n",
                    (unsigned long long)pg_.draws, (unsigned long long)pg_.sprites, (unsigned long long)pg_.frames, (unsigned long long)pg_.refused,
                    (unsigned long long)pg_.uber);
    }
