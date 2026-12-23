    // ==== Recorded static mesh draws replayed through GXM precomputed state (the render thread's CPU) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp, before "---- draws ----"). Every static draw was decided and encoded again
    // each frame although only the camera's values change.
    // B3VITA_GXM_PRE (default 1 native, 0 exact): a static mesh draw (not 2D, not a car part, not an instanced run, buffers
    // never rewritten) is recorded the first time draw_item draws it: programs, depth / cull state, texture descriptors,
    // uniform values and where each uniform write landed. The record owns a precomputed draw and, per kPreSlots frames, a
    // precomputed vertex / fragment state with its own default uniform buffers. Later the same draw is drawn by
    // sceGxmSetPrecomputed*State + sceGxmDrawPrecomputed after the slot is rewritten with this scene's constants. Exact.
    // Guards: a record is decided again when its inputs change, after any offscreen pass outside this file's checks, and
    // every ~2-4 s anyway; each capture checks this file's per-scene values against draw_item's (a difference: off for the
    // run). B3VITA_GXM_PRE_VERIFY (default 1): once >= 64 records exist, the frame is drawn with and without and compared.
    // B3VITA_GXM_DRAWPROF=<n> (default 16, 0 off): one live frame in n timed per draw by class, in the 300-frame log.
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
    static constexpr bool kPreDefault = false;   // no measured gain: off by default
#else
    static constexpr bool kPreDefault = false;
#endif
    bool pre_on_ = [] {   // (B3VITA_GXM_PKT=1 turns the records on unless B3VITA_GXM_PRE=0)
        const char* e = std::getenv("B3VITA_GXM_PRE");
        const char* k = std::getenv("B3VITA_GXM_PKT");
        return e && *e ? *e != '0' : (k && *k == '1') || kPreDefault;
    }();
    int pre_verify_ = [] { const char* e = std::getenv("B3VITA_GXM_PRE_VERIFY"); return e && *e == '0' ? 0 : 1; }();   // 1 to do, 2 done
    const int prof_every_ = [] { const char* e = std::getenv("B3VITA_GXM_DRAWPROF"); return e && *e ? std::max(0, std::atoi(e)) : 16; }();
    static constexpr int kPreSlots = 6;   // frames a slot's GPU memory stays untouched (as the instance ring)
    static constexpr unsigned kPreChunk = 4096, kPreChunksMax = 1024, kPreNotes = 24, kPreMaps = 12;
    // B3VITA_GXM_PRE_CHUNKS=<n> (64..1024, default 1024): the records' count (4 KB of GPU memory each; a race keeps ~150-350)
    const unsigned kPreChunks = [] {
        const char* e = std::getenv("B3VITA_GXM_PRE_CHUNKS");
        const int n = e && *e ? std::atoi(e) : int(kPreChunksMax);
        return unsigned(n < 64 ? 64 : n > int(kPreChunksMax) ? int(kPreChunksMax) : n);
    }();
    static constexpr unsigned kPreCapsAFrame = 160;   // captures a frame at most (the first race frame's hitch spread)
    struct PreMap {
        std::uint16_t dst, src, n;   // the buffer's word, the byte in VUni / FUni, floats
    };
    struct PreRec {
        DrawItem key;
        std::uint64_t hash = 0;
        bool live = false, retired = false;
        SceGxmVertexProgram* vp = nullptr;
        SceGxmFragmentProgram* fp = nullptr;
        int dfunc = 0, dwrite = 0, cull = 0;
        int tex_unit = -1, fog_unit = -1;
        SceGxmTexture tex{};        // the "tex" unit's descriptor as draw_item bound it (its sampling)
        SceGxmTexture tex_base{};   // the texture's own descriptor at the capture (a re-made texture differs)
        std::uint8_t amin = 0;      // and its alpha bound (AOPQ's input)
        std::uint32_t tex_ver = 0;  // and its in-place uploads (Tex::pre_ver: the UV-box bounds follow the texels)
        const void* vmem = nullptr;
        const void* imem = nullptr;
        std::uint32_t mode = 0, dec_epoch = 0;
        VUni u;
        FUni g;
        PreMap mv[kPreMaps] = {}, mf[kPreMaps] = {};
        std::uint8_t nmv = 0, nmf = 0;
        std::uint8_t* chunk = nullptr;
        unsigned slot0 = 0, slot_bytes = 0, vub_at = 0, fub_at = 0;   // chunk offsets: the first slot, a slot's size, its buffers
        SceGxmPrecomputedDraw draw{};
        SceGxmPrecomputedVertexState vs[kPreSlots] = {};
        SceGxmPrecomputedFragmentState fs[kPreSlots] = {};
        std::uint64_t slot_frame[kPreSlots] = {};
        std::uint32_t slot_scene[kPreSlots] = {}, slot_cid[kPreSlots] = {};
        bool slot_init[kPreSlots] = {};
        std::uint32_t slot_cidv[kPreSlots] = {}, slot_cidf[kPreSlots] = {};   // PKT: the scene key halves' ids each slot holds
        std::uint64_t made = 0, last = 0;
        std::uint32_t max_age = 120;
        bool st_atest = false, st_aopq = false, st_falu = false, st_vtrim = false, st_aopq2 = false;   // draw_item's counters, as it counted
        bool st_fogd = false, st_fogz = false;   // the fog proof asked (the camera's: asked again each frame) / its answer
        bool st_vfog = false;                    // the per-vertex fog twins (their `vfog` uniform is the frame's fog)
    };
    struct PreNote {
        const Prog* p;
        int direct;
        const float* v;
        unsigned n;
    };
    struct PreCount {
        std::uint64_t eligible = 0, hit = 0, captured = 0, refreshed = 0, stale = 0, aged = 0, busy = 0, collide = 0, full = 0, unrec = 0,
                      big = 0, gxm_err = 0, capped = 0, fogflip = 0;
    } pre_c_;
    std::vector<PreRec> pre_recs_;
    std::vector<std::uint32_t> pre_free_, pre_retired_;
    std::unordered_map<std::uint64_t, std::uint32_t> pre_map_;
    Block pre_mem_;
    int pre_mem_state_ = 0;   // 0 not made, 1 ok, -1 failed
    bool pre_force_off_ = false, pre_check_ = false, pre_refresh_ = false, pre_mine_ = false, pre_dead_ = false, pre_active_ = false, pre_arm_ = false;
    bool pre_hit_now_ = false;
    const DrawItem* pre_arm_item_ = nullptr;
    PreRec* pre_prev_ = nullptr;
    PreNote pre_notes_[kPreNotes];
    unsigned pre_nnotes_ = 0;
    bool pre_note_over_ = false;
    std::uint64_t pre_mark_atest_ = 0, pre_mark_aopq_ = 0, pre_mark_falu_ = 0, pre_mark_vtrim_ = 0, pre_mark_aopq2_ = 0, pre_mark_fogd_ = 0,
                  pre_mark_fogz_ = 0;
    std::uint32_t pre_scene_n_ = 1, pre_sync_scene_ = 0, pre_cid_ = 0, pre_dec_epoch_ = 0, pre_mode_cur_ = 0;
    unsigned pre_res_epoch_ = 0;
    bool pre_scene_ok_ = false;
    std::uint64_t pre_tick_frame_ = ~0ull;
    unsigned pre_caps_ = 0, pre_sweep_ = 0, pre_live_n_ = 0, pre_verify_tries_ = 0, pre_runs_ = 0, pre_bad_ = 0;
    int pre_err_code_ = 0;
    const char* pre_dead_why_ = nullptr;
    struct PreSceneKey {
        float vp[16], eye[3], right[3], sun[3], ld[3], fog[4], fogc[4], line_far, line_w;
        int w, h, nospec, has_fog;
        SceGxmTexture fogtab;
    };
    PreSceneKey pre_sk_{};
    bool pre_sk_ok_ = false;
    std::unordered_map<const Prog*, bool> pre_prog_ok_;

    bool pre_live() const {
        return pre_on_ && !pre_force_off_ && !pre_dead_ && fast_ && variants_ && ub_mode_ == 0 && !p4_filter_ && !p4_half_ && probe_mode_ == 0 &&
               probe3_ == 0 && pre_mem_state_ >= 0;
    }
    // the context back on its own state (the uniform buffers reserved again, the textures and the stream set again)
    void pre_leave() {
        if (!pre_active_) return;
        sceGxmSetPrecomputedVertexState(ctx_, nullptr);
        sceGxmSetPrecomputedFragmentState(ctx_, nullptr);
        pre_active_ = false;
        vu_ok_ = fu_ok_ = 0;
        cur_stream_ = nullptr;
        for (bool& b : bound_ok_) b = false;
    }
    // state_forget (each BeginScene, the mid-scene flush): a new scene
    void pre_scene() {
        pre_leave();
        ++pre_scene_n_;
        pre_scene_ok_ = false;
    }
    // draw_offscreen's end (sceGxmFinish done): the slots written so far are free; another package's offscreen pass may
    // come with a switch changed for it, so the records are decided again
    void pre_offscreen_done() {
        pre_sync_scene_ = pre_scene_n_;
        if (!pre_mine_) ++pre_dec_epoch_;
    }
    // set(): a uniform write of the draw being recorded
    void pre_note(const Prog* p, int direct, const float* v, unsigned n) {
        if (pre_nnotes_ >= kPreNotes) {
            pre_note_over_ = true;
            return;
        }
        pre_notes_[pre_nnotes_++] = PreNote{p, direct, v, n};
    }
    static std::uint64_t pre_hash(const DrawItem& it) {
        std::uint64_t h = 0x9E3779B97F4A7C15ull;
        auto mix = [&h](std::uint32_t w) {
            h ^= w;
            h *= 0x100000001B3ull;
            h ^= h >> 29;
        };
        mix(it.vertices);
        mix(it.indices);
        mix(it.first_index);
        mix(it.index_count);
        mix(it.texture);
        std::uint32_t m[16];
        std::memcpy(m, it.model, sizeof m);
        for (std::uint32_t w : m) mix(w);
        mix(std::uint32_t(it.shading) | std::uint32_t(it.blend) << 8 | std::uint32_t(it.track_type & 0xFF) << 16 | std::uint32_t(it.gs_alpha) << 24);
        return h;
    }
    // the scene's values a slot depends on: a new set, a new id (equal ids: equal uniform bytes for every record)
    void pre_scene_key(const FrameParams& fp, const float ld[3]) {
        PreSceneKey k;
        std::memset(&k, 0, sizeof k);
        std::memcpy(k.vp, fp.view_proj, sizeof k.vp);
        std::memcpy(k.eye, fp.eye, sizeof k.eye);
        std::memcpy(k.right, fp.right, sizeof k.right);
        std::memcpy(k.sun, fp.to_sun, sizeof k.sun);
        std::memcpy(k.ld, ld, sizeof k.ld);
        std::memcpy(k.fog, fp.fog, sizeof k.fog);
        std::memcpy(k.fogc, fp.fog_colour, sizeof k.fogc);
        k.line_far = fp.line_far;
        k.line_w = line_width_;
        k.w = cur_w_;
        k.h = cur_h_;
        k.nospec = fp.no_specular ? 1 : 0;
        k.has_fog = fog_tab_ ? 1 : 0;
        if (fog_tab_) k.fogtab = *fog_tab_;
        if (!pre_sk_ok_ || std::memcmp(&k, &pre_sk_, sizeof k) != 0) {
            pkt_halves(k, pre_sk_, !pre_sk_ok_);   // PKT: which half changed
            pre_sk_ = k;
            pre_sk_ok_ = true;
            ++pre_cid_;
        }
        // the decision's inputs that are not the item's (a record made under others is decided again)
        pre_mode_cur_ = (vtrim_ ? 1u : 0u) | (vtrim_force_off_ ? 2u : 0u) | (aopq_ ? 4u : 0u) | (fogalu_ && !fogalu_force_off_ ? 8u : 0u) |
                        (fog_tab_ ? 16u : 0u) | (fp.fog_colour[3] > 0.5f ? 32u : 0u) | (half_ ? 64u : 0u) | (vfog_live() ? 128u : 0u) |
                        (fogproof_ && !fogproof_force_off_ ? 256u : 0u) | (aopq2_ && !aopq2_force_off_ ? 512u : 0u);
        pre_scene_ok_ = true;
    }
    // this scene's values of a record's uniforms: its own (the item's, as captured) with the scene's put in, by draw_item's
    // expressions for a 3D draw (not 2D)
    void pre_values(const PreRec& r, const FrameParams& fp, const float ld[3], VUni& u, FUni& g) const {
        u = r.u;
        std::memcpy(u.view_proj, fp.view_proj, sizeof u.view_proj);
        u.eye[0] = fp.eye[0]; u.eye[1] = fp.eye[1]; u.eye[2] = fp.eye[2];
        u.right[0] = fp.right[0]; u.right[1] = fp.right[1]; u.right[2] = fp.right[2];
        u.sun[0] = fp.to_sun[0]; u.sun[1] = fp.to_sun[1]; u.sun[2] = fp.to_sun[2];
        u.flags[0] = fp.no_specular ? 1.0f : 0.0f;
        u.line[0] = float(cur_w_); u.line[1] = float(cur_h_); u.line[2] = line_width_; u.line[3] = fp.line_far;
        g = r.g;
        g.light[0] = ld[0]; g.light[1] = ld[1]; g.light[2] = ld[2]; g.light[3] = 0;
        std::memcpy(g.fog, fp.fog, sizeof g.fog);
        g.fogc[0] = fp.fog_colour[0]; g.fogc[1] = fp.fog_colour[1]; g.fogc[2] = fp.fog_colour[2];
        g.fogc[3] = r.key.post_fog || r.key.overlay ? 0.0f : fp.fog_colour[3];
        if (r.st_vfog) std::memcpy(u.vfog, fp.fog, sizeof u.vfog);
    }
    bool pre_mem() {
        if (pre_mem_state_ == 0) {
            GpuTag gt_mem1_pre(kGpuTagPre);   // the census's tag
            pre_mem_state_ = gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kPreChunks * kPreChunk, SCE_GXM_MEMORY_ATTRIB_READ, pre_mem_) ? 1 : -1;
            if (pre_mem_state_ > 0) {
                pre_recs_.resize(kPreChunks);
                pre_free_.reserve(kPreChunks);
                for (unsigned i = kPreChunks; i-- > 0;) pre_free_.push_back(i);
                pre_map_.reserve(kPreChunks * 2);
            }
            std::printf("[b3gfx] WP-D precomputed draws: record memory (%u x %u KB) %s\n", kPreChunks, kPreChunk / 1024,
                        pre_mem_state_ > 0 ? "ready" : "NOT MADE (off)");
            std::fflush(stdout);
        }
        return pre_mem_state_ > 0;
    }
    void pre_retire(std::uint32_t i) {
        PreRec& r = pre_recs_[i];
        if (!r.live) return;
        r.live = false;
        r.retired = true;
        --pre_live_n_;
        auto f = pre_map_.find(r.hash);
        if (f != pre_map_.end() && f->second == i) pre_map_.erase(f);
        pre_retired_.push_back(i);
    }
    // all records dropped (resources cleared: clear_resources waited for the GPU)
    void pre_reset() {
        pre_leave();
        pre_res_epoch_ = epoch_;
        if (pre_mem_state_ <= 0) return;
        pre_map_.clear();
        pre_retired_.clear();
        pre_free_.clear();
        for (unsigned i = kPreChunks; i-- > 0;) {
            pre_recs_[i].live = pre_recs_[i].retired = false;
            pre_recs_[i].key = DrawItem{};
            pre_free_.push_back(i);
        }
        pre_live_n_ = 0;
    }
    // once a frame: retired records whose slots the GPU is done with freed; records unused for ~2 s retired
    void pre_tick() {
        if (pre_tick_frame_ == frames_) return;
        pre_tick_frame_ = frames_;
        pre_caps_ = 0;
        std::size_t k = 0;
        for (std::uint32_t i : pre_retired_) {
            if (frames_ >= pre_recs_[i].last + kPreSlots + 1) {
                pre_recs_[i].retired = false;
                pre_recs_[i].key = DrawItem{};
                pre_free_.push_back(i);
            } else pre_retired_[k++] = i;
        }
        pre_retired_.resize(k);
        for (unsigned n = 0; n < 32; ++n) {
            const std::uint32_t i = pre_sweep_++ % kPreChunks;
            if (pre_recs_[i].live && frames_ > pre_recs_[i].last + 120) pre_retire(i);
        }
    }
    // a fresh decision for `it` asked of draw_item (its uniform writes noted, its buffers reserved anew)
    void pre_arm(const DrawItem& it, PreRec* prev) {
        if (!pre_refresh_ && pre_caps_ >= kPreCapsAFrame) {
            ++pre_c_.capped;
            return;
        }
        ++pre_caps_;
        pre_arm_ = true;
        pre_arm_item_ = &it;
        pre_prev_ = prev;
        pre_nnotes_ = 0;
        pre_note_over_ = false;
        pre_mark_atest_ = atest_n_;
        pre_mark_aopq_ = aopq_n_;
        pre_mark_falu_ = fogalu_n_;
        pre_mark_vtrim_ = vtrim_n_;
        pre_mark_aopq2_ = aopq2_n_;
        pre_mark_fogd_ = fogd_n_;
        pre_mark_fogz_ = fogz_n_;
        vu_ok_ = fu_ok_ = 0;
    }
    // the hook at draw_item's top: true when the draw was drawn here
    bool pre_draw(const FrameParams& fp, const DrawItem& it, const float ld[3], const Buf& vb, const Buf& ib, unsigned nrun) {
        pre_arm_ = false;
        if (!pre_live() || nrun > 1 || it.overlay || it.shading == Shading::kCar || vb.dyn || ib.dyn || !(live_pass_ || pre_check_ || pre_refresh_) ||
            !pre_mem()) {
            pre_leave();
            return false;
        }
        if (epoch_ != pre_res_epoch_) pre_reset();
        pre_tick();
        if (!pre_scene_ok_) pre_scene_key(fp, ld);
        ++pre_c_.eligible;
        const std::uint64_t h = pre_hash(it);
        PreRec* r = nullptr;
        auto f = pre_map_.find(h);
        if (f != pre_map_.end()) r = &pre_recs_[f->second];
        if (r && !same_item(r->key, it)) {
            ++pre_c_.collide;
            pre_leave();
            return false;
        }
        bool want = r == nullptr;
        if (r) {
            const Tex& tx = it.texture < textures_.size() ? textures_[it.texture] : white_;
            if (r->vmem != vb.mem || r->imem != ib.mem || r->mode != pre_mode_cur_ || r->dec_epoch != pre_dec_epoch_ ||
                std::memcmp(&tx.t, &r->tex_base, sizeof tx.t) != 0 || tx.amin != r->amin || tx.pre_ver != r->tex_ver) {
                ++pre_c_.stale;
                want = true;
            } else if (r->st_fogd && fog_proved(fp, it) != r->st_fogz) {   // the fog proof's answer for this camera changed
                ++pre_c_.fogflip;
                want = true;
            } else if (frames_ >= r->made + r->max_age) {
                ++pre_c_.aged;
                want = true;
            }
        }
        if (want || pre_refresh_) {
            pre_leave();
            if (want && (pre_refresh_ || (!pre_check_ && live_pass_))) pre_arm(it, r);
            return false;
        }
        const int s = int(frames_ % kPreSlots);
        if (r->slot_frame[s] == frames_ && r->slot_cid[s] != pre_cid_ && r->slot_scene[s] > pre_sync_scene_) {
            ++pre_c_.busy;   // written for another scene of this frame the GPU may not have drawn yet
            pre_leave();
            return false;
        }
        if (r->slot_init[s] && r->slot_cid[s] != pre_cid_ && pkt_live()) {   // PKT: only the changed halves' scene words
            if (!pkt_patch(*r, s, fp, ld)) {
                ++pre_c_.gxm_err;
                pre_leave();
                return false;
            }
            r->slot_cid[s] = pre_cid_;
        } else if (!r->slot_init[s] || r->slot_cid[s] != pre_cid_) {
            if (pkt_on_) ++pkt_whole_;
            VUni u;
            FUni g;
            pre_values(*r, fp, ld, u, g);
            float* vub = reinterpret_cast<float*>(r->chunk + r->slot0 + unsigned(s) * r->slot_bytes + r->vub_at);
            float* fub = reinterpret_cast<float*>(r->chunk + r->slot0 + unsigned(s) * r->slot_bytes + r->fub_at);
            for (unsigned k = 0; k < r->nmv; ++k)
                std::memcpy(vub + r->mv[k].dst, reinterpret_cast<const char*>(&u) + r->mv[k].src, std::size_t(r->mv[k].n) * 4);
            for (unsigned k = 0; k < r->nmf; ++k)
                std::memcpy(fub + r->mf[k].dst, reinterpret_cast<const char*>(&g) + r->mf[k].src, std::size_t(r->mf[k].n) * 4);
            if (r->fog_unit >= 0 && fog_tab_ && sceGxmPrecomputedFragmentStateSetTexture(&r->fs[s], unsigned(r->fog_unit), fog_tab_) < 0) {
                ++pre_c_.gxm_err;
                pre_leave();
                return false;
            }
            r->slot_init[s] = true;
            r->slot_cid[s] = pre_cid_;
            r->slot_cidv[s] = pre_cidv_;   // (PKT)
            r->slot_cidf[s] = pre_cidf_;
        }
        r->slot_frame[s] = frames_;
        r->slot_scene[s] = pre_scene_n_;   // (serials only grow: the latest scene that reads the slot)
        set_vp(r->vp);
        set_fp(r->fp);
        set_depth(SceGxmDepthFunc(r->dfunc), SceGxmDepthWriteMode(r->dwrite));
        set_cull(SceGxmCullMode(r->cull));
        sceGxmSetPrecomputedVertexState(ctx_, &r->vs[s]);
        sceGxmSetPrecomputedFragmentState(ctx_, &r->fs[s]);
        pre_active_ = true;
        if (int e = sceGxmDrawPrecomputed(ctx_, &r->draw); e < 0) {
            ++pre_c_.gxm_err;
            pre_err_code_ = e;
            pre_leave();
            return false;
        }
        r->last = frames_;
        ++pre_c_.hit;
        pre_hit_now_ = true;
        aopq_n_ += r->st_aopq;
        atest_n_ += r->st_atest;
        fogalu_n_ += r->st_falu;
        vtrim_n_ += r->st_vtrim;
        aopq2_n_ += r->st_aopq2;
        fogd_n_ += r->st_fogd;
        fogz_n_ += r->st_fogz;
        ++stats_.draws;
        ++draws_;
        tris_ += it.index_count / 3;
        return true;
    }
    // a program the records can hold: no uniform buffers, samplers only "tex" / "fogtab" (fragment) and none (vertex)
    bool pre_prog_ok(const Prog& p, bool vertex) {
        auto f = pre_prog_ok_.find(&p);
        if (f != pre_prog_ok_.end()) return f->second;
        bool ok = p.prog != nullptr;
        const unsigned n = ok ? sceGxmProgramGetParameterCount(p.prog) : 0;
        for (unsigned i = 0; ok && i < n; ++i) {
            const SceGxmProgramParameter* prm = sceGxmProgramGetParameter(p.prog, i);
            const int c = int(sceGxmProgramParameterGetCategory(prm));
            if (c == SCE_GXM_PARAMETER_CATEGORY_UNIFORM_BUFFER) ok = false;
            else if (c == SCE_GXM_PARAMETER_CATEGORY_SAMPLER) {
                const char* nm = sceGxmProgramParameterGetName(prm);
                ok = !vertex && nm && (std::strcmp(nm, "tex") == 0 || std::strcmp(nm, "fogtab") == 0);
            }
        }
        pre_prog_ok_[&p] = ok;
        return ok;
    }
    // the hook before draw_item's stream / draw: the draw armed at the top is recorded from what draw_item chose
    void pre_capture(const FrameParams& fp, const DrawItem& it, const Buf& vb, const Buf& ib, const VUni& u, const FUni& g, Prog& vprog, Prog& fprog,
                     SceGxmFragmentProgram* f, bool inst) {
        if (!pre_arm_) return;
        pre_arm_ = false;
        PreRec* prev = pre_prev_;
        pre_prev_ = nullptr;
        if (pre_arm_item_ != &it || inst || pre_dead_ || pre_note_over_ || &vprog == &mesh_v_ || &fprog == &mesh_f_ ||
            cur_vp_ != static_cast<const SceGxmVertexProgram*>(u.prog) || cur_fp_ != f || !pre_prog_ok(vprog, true) || !pre_prog_ok(fprog, false)) {
            ++pre_c_.unrec;
            if (prev) pre_retire(std::uint32_t(prev - pre_recs_.data()));
            return;
        }
        // where each uniform write landed
        PreMap mv[kPreMaps], mf[kPreMaps];
        unsigned nmv = 0, nmf = 0, vwords = 0, fwords = 0;
        bool ok = true;
        for (unsigned k = 0; ok && k < pre_nnotes_; ++k) {
            const PreNote& n = pre_notes_[k];
            const std::ptrdiff_t su = reinterpret_cast<const char*>(n.v) - reinterpret_cast<const char*>(&u);
            const std::ptrdiff_t sg = reinterpret_cast<const char*>(n.v) - reinterpret_cast<const char*>(&g);
            if (n.direct < 0 || n.n == 0) ok = false;
            else if (n.p == &vprog && su >= 0 && su + std::ptrdiff_t(n.n) * 4 <= std::ptrdiff_t(sizeof u) && nmv < kPreMaps) {
                mv[nmv++] = PreMap{std::uint16_t(n.direct), std::uint16_t(su), std::uint16_t(n.n)};
                vwords = std::max(vwords, unsigned(n.direct) + n.n);
            } else if (n.p == &fprog && sg >= 0 && sg + std::ptrdiff_t(n.n) * 4 <= std::ptrdiff_t(sizeof g) && nmf < kPreMaps) {
                mf[nmf++] = PreMap{std::uint16_t(n.direct), std::uint16_t(sg), std::uint16_t(n.n)};
                fwords = std::max(fwords, unsigned(n.direct) + n.n);
            } else ok = false;
        }
        // the textures as bound
        int tu = -1, fu = -1;
        SceGxmTexture tex{};
        if (ok) {
            const Prog::Param* q = fprog.slot("tex");
            if (q->p) {
                tu = q->res;
                ok = tu >= 0 && unsigned(tu) < kUnits && bound_ok_[tu];
                if (ok) tex = bound_[tu];
            }
            q = fprog.slot("fogtab");
            if (ok && q->p) {
                fu = q->res;
                ok = fu >= 0 && unsigned(fu) < kUnits && fog_tab_ && bound_ok_[fu] && std::memcmp(&bound_[fu], fog_tab_, sizeof *fog_tab_) == 0;
            }
        }
        if (!ok) {
            ++pre_c_.unrec;
            if (prev) pre_retire(std::uint32_t(prev - pre_recs_.data()));
            return;
        }
        // this file's scene values against draw_item's (the expressions for the scene's part agree)
        PreRec probe;
        probe.key = it;
        probe.st_vfog = vfog_draw_;
        probe.u = u;
        probe.g = g;
        VUni ru;
        FUni rg;
        pre_values(probe, fp, pre_sk_.ld, ru, rg);
        const char* why = std::memcmp(&ru, &u, sizeof u) != 0 || std::memcmp(&rg, &g, sizeof g) != 0 ? "formula" : nullptr;
        const Tex& tx = it.texture < textures_.size() ? textures_[it.texture] : white_;
        const bool same_dec = prev && prev->vp == cur_vp_ && prev->fp == f && prev->dfunc == cur_dfunc_ && prev->dwrite == cur_dwrite_ &&
                              prev->cull == cur_cull_ && prev->tex_unit == tu && prev->fog_unit == fu && prev->st_vfog == vfog_draw_ &&
                              std::memcmp(&prev->tex, &tex, sizeof tex) == 0 && prev->nmv == nmv && prev->nmf == nmf &&
                              std::memcmp(prev->mv, mv, sizeof(PreMap) * nmv) == 0 && std::memcmp(prev->mf, mf, sizeof(PreMap) * nmf) == 0;
        if (!why && same_dec) {   // the old record replayed for this scene: draw_item's fresh values (a value this file misses)
            pre_values(*prev, fp, pre_sk_.ld, ru, rg);
            if (std::memcmp(&ru, &u, sizeof u) != 0 || std::memcmp(&rg, &g, sizeof g) != 0) why = "replay";
        }
        if (why) {
            pre_dead_ = true;
            pre_dead_why_ = why;
            std::printf("[b3gfx] WP-D precomputed draws: a %s uniform differs from draw_item's (frame %llu): precomputed draws off\n",
                        why[0] == 'f' ? "scene" : "replayed", (unsigned long long)frames_);
            std::fflush(stdout);
            if (prev) pre_retire(std::uint32_t(prev - pre_recs_.data()));
            return;
        }
        const bool st_atest = atest_n_ != pre_mark_atest_;
        const std::uint32_t age = (st_atest ? 32u : 120u) + std::uint32_t(std::hash<std::uint64_t>{}(frames_ ^ reinterpret_cast<std::uintptr_t>(&it)) & 63u);
        if (same_dec) {   // the same decision: the record kept as it is (its slots hold the same layout)
            prev->made = frames_;
            prev->max_age = age;
            prev->mode = pre_mode_cur_;
            prev->dec_epoch = pre_dec_epoch_;
            prev->tex_base = tx.t;
            prev->amin = tx.amin;
            prev->tex_ver = tx.pre_ver;
            prev->st_aopq2 = aopq2_n_ != pre_mark_aopq2_;
            prev->st_fogd = fogd_n_ != pre_mark_fogd_;
            prev->st_fogz = fogz_n_ != pre_mark_fogz_;
            prev->st_atest = st_atest;
            prev->st_aopq = aopq_n_ != pre_mark_aopq_;
            prev->st_falu = fogalu_n_ != pre_mark_falu_;
            prev->st_vtrim = vtrim_n_ != pre_mark_vtrim_;
            ++pre_c_.refreshed;
            return;
        }
        if (prev) pre_retire(std::uint32_t(prev - pre_recs_.data()));
        if (pre_free_.empty()) {
            ++pre_c_.full;
            return;
        }
        SceGxmVertexProgram* vp = cur_vp_;
        const unsigned dsz = align_up(sceGxmGetPrecomputedDrawSize(vp), 16), vsz = align_up(sceGxmGetPrecomputedVertexStateSize(vp), 16),
                       fsz = align_up(sceGxmGetPrecomputedFragmentStateSize(f), 16);
        const unsigned vub = align_up(std::max(vwords * 4u, unsigned(sceGxmProgramGetDefaultUniformBufferSize(vprog.prog))), 16);
        const unsigned fub = align_up(std::max(fwords * 4u, unsigned(sceGxmProgramGetDefaultUniformBufferSize(fprog.prog))), 16);
        const unsigned slot_bytes = vsz + fsz + vub + fub;
        if (dsz + kPreSlots * slot_bytes > kPreChunk) {
            ++pre_c_.big;
            return;
        }
        const std::uint32_t idx = pre_free_.back();
        pre_free_.pop_back();
        PreRec& r = pre_recs_[idx];
        r.chunk = static_cast<std::uint8_t*>(pre_mem_.base) + std::size_t(idx) * kPreChunk;
        std::memset(r.chunk, 0, dsz + kPreSlots * slot_bytes);
        r.slot0 = dsz;
        r.slot_bytes = slot_bytes;
        r.vub_at = vsz + fsz;
        r.fub_at = vsz + fsz + vub;
        int e = sceGxmPrecomputedDrawInit(&r.draw, vp, r.chunk);
        if (e >= 0) e = sceGxmPrecomputedDrawSetVertexStream(&r.draw, 0, vb.mem);
        if (e >= 0)
            sceGxmPrecomputedDrawSetParams(&r.draw, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32,
                                           static_cast<const std::uint32_t*>(ib.mem) + it.first_index, it.index_count);
        for (int s = 0; e >= 0 && s < kPreSlots; ++s) {
            std::uint8_t* base = r.chunk + r.slot0 + unsigned(s) * slot_bytes;
            e = sceGxmPrecomputedVertexStateInit(&r.vs[s], vp, base);
            if (e >= 0) sceGxmPrecomputedVertexStateSetDefaultUniformBuffer(&r.vs[s], base + r.vub_at);
            if (e >= 0) e = sceGxmPrecomputedFragmentStateInit(&r.fs[s], f, base + vsz);
            if (e >= 0) sceGxmPrecomputedFragmentStateSetDefaultUniformBuffer(&r.fs[s], base + r.fub_at);
            if (e >= 0 && tu >= 0) e = sceGxmPrecomputedFragmentStateSetTexture(&r.fs[s], unsigned(tu), &tex);
            if (e >= 0 && fu >= 0) e = sceGxmPrecomputedFragmentStateSetTexture(&r.fs[s], unsigned(fu), fog_tab_);
            r.slot_frame[s] = ~0ull;
            r.slot_scene[s] = 0;
            r.slot_cid[s] = 0;
            r.slot_init[s] = false;
        }
        if (e < 0) {
            ++pre_c_.gxm_err;
            if (!pre_err_code_) {
                pre_err_code_ = e;
                std::printf("[b3gfx] WP-D precomputed draws: a record's GXM state refused (0x%08x)\n", unsigned(e));
                std::fflush(stdout);
            }
            pre_free_.push_back(idx);
            return;
        }
        r.key = it;
        r.hash = pre_hash(it);
        r.vp = vp;
        r.fp = f;
        r.dfunc = cur_dfunc_;
        r.dwrite = cur_dwrite_;
        r.cull = cur_cull_;
        r.tex_unit = tu;
        r.fog_unit = fu;
        r.tex = tex;
        r.tex_base = tx.t;
        r.amin = tx.amin;
        r.tex_ver = tx.pre_ver;
        r.st_aopq2 = aopq2_n_ != pre_mark_aopq2_;
        r.st_fogd = fogd_n_ != pre_mark_fogd_;
        r.st_fogz = fogz_n_ != pre_mark_fogz_;
        r.st_vfog = vfog_draw_;
        r.vmem = vb.mem;
        r.imem = ib.mem;
        r.mode = pre_mode_cur_;
        r.dec_epoch = pre_dec_epoch_;
        r.u = u;
        r.g = g;
        std::memcpy(r.mv, mv, sizeof mv);
        std::memcpy(r.mf, mf, sizeof mf);
        r.nmv = std::uint8_t(nmv);
        r.nmf = std::uint8_t(nmf);
        r.made = r.last = frames_;
        r.max_age = age;
        r.st_atest = st_atest;
        r.st_aopq = aopq_n_ != pre_mark_aopq_;
        r.st_falu = fogalu_n_ != pre_mark_falu_;
        r.st_vtrim = vtrim_n_ != pre_mark_vtrim_;
        r.live = true;
        r.retired = false;
        auto old = pre_map_.find(r.hash);
        if (old != pre_map_.end() && old->second != idx) pre_retire(old->second);   // (a collision's older record)
        pre_map_[r.hash] = idx;
        ++pre_live_n_;
        ++pre_c_.captured;
    }
    // the frame offscreen without and with the records, byte for byte (`hits`: draws drawn from records in the second). The
    // first pass draws as before and decides the stale records again (the other checks' offscreen passes this frame made
    // them stale), so the second uses records of this frame's switches.
    bool pre_compare(const FrameParams& fp, const Items& items, std::size_t* differ, std::uint64_t* hits) {
        std::vector<std::uint8_t> s0, s1;
        pre_mine_ = true;
        pre_refresh_ = true;
        const bool c = draw_offscreen(kW, kH, fp, items, s0);
        pre_refresh_ = false;
        pre_check_ = true;
        const std::uint64_t h0 = pre_c_.hit;
        const bool d = draw_offscreen(kW, kH, fp, items, s1);
        *hits = pre_c_.hit - h0;
        pre_check_ = false;
        pre_mine_ = false;
        *differ = 0;
        for (std::size_t i = 0; c && d && i < s0.size() && i < s1.size(); ++i) *differ += s0[i] != s1[i];
        return c && d && s0.size() == s1.size();
    }
    // B3VITA_GXM_PRE_VERIFY: once enough records exist, checked once (see above)
    void pre_verify(const FrameParams& fp, const Items& items) {
        if (pre_verify_ != 1 || !pre_live() || pre_live_n_ < 64) return;
        std::size_t differ = 0;
        std::uint64_t hits = 0;
        const bool ok = pre_compare(fp, items, &differ, &hits);
        if (ok && hits < 32) return;   // (this frame's draws mostly not recorded yet: a later frame)
        ++pre_verify_tries_;
        if (!ok && pre_verify_tries_ < 3) return;
        pre_verify_ = 2;
        if (!ok || differ) pre_on_ = false;
        std::printf("[b3gfx] WP-D precomputed draws check (B3VITA_GXM_PRE_VERIFY) frame %llu: %llu draws from records: %s (%zu bytes differ)%s\n",
                    (unsigned long long)frames_, (unsigned long long)hits, !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ,
                    pre_on_ ? "" : ": precomputed draws off");
        std::fflush(stdout);
    }
    // B3VITA_GXM_SELFTEST's pair (selftest())
    void pre_selftest(const FrameParams& fp, const Items& items) {
        if (!pre_on_ || pre_dead_ || pre_mem_state_ <= 0) return;
        std::size_t differ = 0;
        std::uint64_t hits = 0;
        const bool ok = pre_compare(fp, items, &differ, &hits);
        ++pre_runs_;
        if (!ok || differ) ++pre_bad_;
        std::printf("[b3gfx] selftest frame %llu (WP-D precomputed draws, B3VITA_GXM_PRE): %llu draws from records (%u live): %s (%zu bytes differ; "
                    "%u of %u checks bad)\n",
                    (unsigned long long)frames_, (unsigned long long)hits, pre_live_n_, !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical",
                    differ, pre_bad_, pre_runs_);
    }

    // ---- B3VITA_GXM_DRAWPROF: draw_item's time by class (a live frame in prof_every_) ----
    static constexpr int kProfClasses = 9;
    std::uint64_t prof_us_[kProfClasses][2] = {}, prof_n_[kProfClasses][2] = {};
    std::uint64_t prof_frame_id_ = ~0ull, prof_frames_ = 0;
    bool prof_frame_ = false;
    int prof_depth_ = 0;
    double prof_clock_us_ = -1.0;   // the clock's own cost (us a call)
    static int prof_class(const DrawItem& it, unsigned nrun) {
        if (it.overlay) return 7;
        if (nrun > 1) return 8;
        if (it.shading == Shading::kCar) return 4;
        if (it.effect) return 5;
        if (it.post_fog) return 6;
        if (it.shading == Shading::kSky) return 2;
        if (is_line(it)) return 1;
        return it.shading == Shading::kTrack ? 0 : 3;
    }
    struct PreScope {
        GxmDevice* d;
        std::uint64_t t0 = 0;
        int cls = 0;
        bool counted = false, timed = false;
        PreScope(GxmDevice& dev, const DrawItem& it, unsigned nrun) : d(&dev) {
            if (dev.dbench_on_) {   // the draw bench's class pass (b3gfx_gxm.cpp draw_bench), its own sums
                counted = true;
                timed = dev.prof_depth_++ == 0;
                if (!timed) return;
                cls = prof_class(it, nrun);
                t0 = sceKernelGetProcessTimeWide();
                return;
            }
            if (dev.prof_every_ <= 0 || !dev.live_pass_) return;
            if (dev.prof_frame_id_ != dev.frames_) {
                dev.prof_frame_id_ = dev.frames_;
                dev.prof_frame_ = dev.frames_ % std::uint64_t(dev.prof_every_) == std::uint64_t(dev.prof_every_ / 2);
                if (dev.prof_frame_) {
                    ++dev.prof_frames_;
                    if (dev.prof_clock_us_ < 0) {   // the clock's cost, once
                        const std::uint64_t a = sceKernelGetProcessTimeWide();
                        for (int k = 0; k < 255; ++k) (void)sceKernelGetProcessTimeWide();
                        dev.prof_clock_us_ = double(sceKernelGetProcessTimeWide() - a) / 256.0;
                    }
                }
            }
            if (!dev.prof_frame_) return;
            counted = true;
            timed = dev.prof_depth_++ == 0;
            if (!timed) return;
            cls = prof_class(it, nrun);
            dev.pre_hit_now_ = false;
            t0 = sceKernelGetProcessTimeWide();
        }
        ~PreScope() {
            if (!counted) return;
            --d->prof_depth_;
            if (!timed) return;
            const std::uint64_t us = sceKernelGetProcessTimeWide() - t0;
            if (d->dbench_on_) {
                d->dbench_us_[cls] += us;
                ++d->dbench_n_[cls];
                return;
            }
            d->prof_sum_us_ += us;   // the walk's parts take their draws out
            const int k = d->pre_hit_now_ ? 1 : 0;
            d->prof_us_[cls][k] += us;
            ++d->prof_n_[cls][k];
        }
    };
    void pre_line() {
        const double n = 300.0;
        const PreCount& c = pre_c_;
        std::printf("[b3gfx] WP-D precomputed draws (B3VITA_GXM_PRE %d%s%s) a frame: %.1f drawn from records of %.1f eligible; %.1f recorded, "
                    "%.1f decided again unchanged; misses: %.1f inputs changed, %.1f aged, %.1f fog proof changed, %.1f slot busy, %.1f hash collisions, %.1f no room, "
                    "%.1f not recordable, %.1f too big, %.1f over the capture cap, %.2f GXM refusals (last 0x%08x); %u records; check %s\n",
                    pre_on_ ? 1 : 0, pre_dead_ ? ", OFF: " : "", pre_dead_ ? pre_dead_why_ : "", double(c.hit) / n, double(c.eligible) / n,
                    double(c.captured) / n, double(c.refreshed) / n, double(c.stale) / n, double(c.aged) / n, double(c.fogflip) / n, double(c.busy) / n,
                    double(c.collide) / n, double(c.full) / n, double(c.unrec) / n, double(c.big) / n, double(c.capped) / n, double(c.gxm_err) / n,
                    unsigned(pre_err_code_), pre_live_n_, pre_verify_ == 2 ? "done" : pre_verify_ == 1 ? "pending" : "off");
        pre_c_ = PreCount{};
        if (prof_frames_) {
            static const char* const kName[kProfClasses] = {"track", "lines", "sky", "props / simple", "cars", "effects", "post-fog", "2D",
                                                            "instanced runs"};
            char buf[1024];
            int at = 0;
            double all_us = 0, all_n = 0;
            for (int i = 0; i < kProfClasses; ++i)
                for (int k = 0; k < 2; ++k) {
                    if (!prof_n_[i][k]) continue;
                    const double dn = double(prof_n_[i][k]), us = double(prof_us_[i][k]);
                    all_us += us;
                    all_n += dn;
                    if (at < int(sizeof buf) - 96)
                        at += std::snprintf(buf + at, sizeof buf - std::size_t(at), " %s%s %.1f a frame x %.2f us = %.2f ms;", kName[i],
                                            k ? " (records)" : "", dn / double(prof_frames_), us / dn, us / double(prof_frames_) / 1000.0);
                }
            if (!at) buf[0] = 0;
            std::printf("[b3gfx] WP-D draw CPU (B3VITA_GXM_DRAWPROF 1 in %d frames, %llu frames timed; draws a frame x us a draw, the clock "
                        "%.2f us a call included):%s all %.1f draws = %.2f ms a frame\n",
                        prof_every_, (unsigned long long)prof_frames_, prof_clock_us_ < 0 ? 0.0 : prof_clock_us_, buf, all_n / double(prof_frames_),
                        all_us / double(prof_frames_) / 1000.0);
            dsp_line(prof_frames_);
            std::memset(prof_us_, 0, sizeof prof_us_);
            std::memset(prof_n_, 0, sizeof prof_n_);
            prof_frames_ = 0;
        }
    }

    // ==== B3NATIVE_SIXTY_REPLAY=1 (the 60 mode; not exact): the in-between frame's 3D world drawn again from the tick
    // frame's draws, every pixel shaded at the in-between pose ====
    // A tick frame sent with FrameParams::replay kind 1 records its live scene's world draws (the phases before the effects
    // stage) with their programs, state, textures, buffers, index ranges and own uniform values (car parts: CarSel, CarParams,
    // model matrix, vehicle). An in-between frame (kind 2; its list: effects, post-fog draws and 2D, made fresh) draws those
    // phases from the record with this frame's camera values, each car part moved with its vehicle: no draw_list and no
    // per-draw selection for them. A record is refused (the frame drawn normally) when a draw went another way, it outgrows
    // kRrMaxOps, after a resource change, or 5 frames on. A replayed draw whose buffer was rewritten is left out.
    const bool rr_on_ = [] { const char* e = std::getenv("B3NATIVE_SIXTY_REPLAY"); return e && *e == '1'; }();
    static constexpr std::size_t kRrMaxOps = 4096;
    struct CarSel;   // (b3gfx_gxm.cpp, below)
    struct RrLay {
        int state = 0;              // 1 every value at a plain place, -1 not (set() writes the buffer)
        unsigned words = 0;         // the program's default uniform buffer (floats)
        short off[10] = {};         // each value's place (-1: the program has no such value)
        std::vector<float> img;     // the cached image
    };
    static constexpr int kRrVN = 10, kRrFN = 7;
    static constexpr const char* kRrVName[kRrVN] = {"view_proj", "model", "eye", "right", "sun", "shade", "inst", "flags", "line", "vfog"};
    static constexpr unsigned kRrVLen[kRrVN] = {16, 16, 4, 4, 4, 4, 4, 4, 4, 4};
    static constexpr const char* kRrFName[kRrFN] = {"tint", "light_dir", "params", "gs", "fog", "fog_colour", "atst"};
    struct RrOp {
        std::uint8_t kind = 0;      // 0 a mesh draw (draw_item), 1 a car part (car_emit)
        std::uint8_t seg = 0;       // 0 before the full-screen specular, 1 the blended phase after it
        // GXM's depth enums are bit fields (GREATER_EQUAL 0x01800000, WRITE_DISABLED 0x00100000): held in a byte they
        // became NEVER / ENABLED and every replayed mesh draw failed its depth test (the picture: cars on the clear colour)
        int dfunc = 0, dwrite = 0, cull = 0;
        std::int8_t tex_unit = -1, fog_unit = -1;
        bool fog_cur = false;       // the fog unit held the scene's fog table (bound again from this scene's)
        bool vfog = false;          // the VFOG twin (its vfog uniform is the frame's fog)
        SceGxmVertexProgram* vp = nullptr;
        SceGxmFragmentProgram* f = nullptr;
        Prog* vprog = nullptr;
        Prog* fprog = nullptr;
        RrLay* vlay = nullptr;
        RrLay* flay = nullptr;
        SceGxmTexture tex{}, tex2{};
        BufferId vbuf = kNone, ibuf = kNone;
        std::uint64_t vver = 0, iver = 0;
        std::uint32_t first = 0, count = 0, nrun = 0, car = 0;
        const void* recs = nullptr;  // the instanced run's records (the record frame's ring slot)
        float model[16];
        float shade[4], inst[4], uv;
        float tint[4], params[4], gs[4], atst[4];
    };
    struct RrCar {
        std::shared_ptr<CarParams> c;   // held: the part's values stay as drawn
        const CarParams* cp = nullptr;  // car_select's (the item's own or the default one)
        TextureId texture = kNone;
        std::uint16_t veh = 0;
    };
    std::vector<RrOp> rr_ops_;
    std::vector<RrCar> rr_cars_;
    std::vector<CarSel> rr_sel_;
    std::vector<float> rr_mats_;   // a replayed scene's car part matrices (model, lighting axes): CarVU holds their addresses
    std::unordered_map<const Prog*, RrLay> rr_lays_;
    unsigned rr_lay_epoch_ = ~0u;
    const Prog* rr_lv_p_ = nullptr;   // the last recorded mesh draw's programs, their layouts and the fragment one's sampler units
    const Prog* rr_lf_p_ = nullptr;
    RrLay* rr_lv_ = nullptr;
    RrLay* rr_lf_ = nullptr;
    int rr_lf_tex_ = -1, rr_lf_fog_ = -1;
    std::size_t rr_seg1_ = 0;
    std::uint64_t rr_draws0_ = 0;
    bool rr_rec_ = false;
    int rr_seg_ = 0, rr_play_ = 0;
    const char* rr_rec_bad_ = nullptr;
    struct RrTape {
        bool ok = false;
        std::uint64_t tick = 0, frame = 0;
        unsigned epoch = 0;
        std::size_t mesh = 0, car = 0, inst = 0;
    } rr_tape_;
    struct RrCount {
        std::uint64_t tapes = 0, refused = 0, rec_ops = 0, scenes = 0, ops = 0, mesh = 0, car = 0, moved = 0, still = 0, stale = 0, lost = 0,
                      us = 0;
        const char* why = nullptr;
        // the split timing (one record in 16 and one replayed scene in 16, timed draw by draw): the record's cost a draw; a
        // replayed mesh draw's state (programs, depth, cull, textures), uniforms (values, compare, reserve, image), draw call;
        // a replayed car part whole (car_values + car_emit)
        std::uint64_t rec_us = 0, rec_t = 0, rec_tapes = 0, sp_us[4] = {}, sp_mesh = 0, sp_car = 0;
    } rr_c_;
    bool rr_prof_rec_ = false, rr_prof_play_ = false;
    std::uint64_t rr_tapes_n_ = 0, rr_scenes_n_ = 0;
    struct RrT {   // (a timed record call)
        std::uint64_t& acc;
        std::uint64_t& n;
        std::uint64_t t0;
        ~RrT() {
            if (!t0) return;
            acc += sceKernelGetProcessTimeWide() - t0;
            ++n;
        }
    };
    DrawItem rr_it_;   // a replayed car part's item (texture, index range, model: what car_emit reads of it)

    bool rr_live() const {
        return rr_on_ && fast_ && variants_ && ub_mode_ == 0 && carub_ == 0 && !pre_live() && !cp_live() && probe_lvl_ == 0 && probe_mode_ == 0 &&
               probe3_ == 0 && !p4_filter_ && !p4_half_ && skip_phase_ < 0;
    }
    // live.cpp: the 3D world of `tick`'s tick frame recorded, drawable again now
    bool replay_ready(std::uint64_t tick) const override {
        return rr_live() && rr_tape_.ok && rr_tape_.tick == tick && rr_tape_.epoch == epoch_ && frames_ >= rr_tape_.frame &&
               frames_ - rr_tape_.frame < std::uint64_t(kInstRing - 1);
    }
    RrLay* rr_layout(Prog& p, bool frag) {
        RrLay& L = rr_lays_[&p];
        if (L.state != 0) return &L;
        L.state = 1;
        const int n = frag ? kRrFN : kRrVN;
        L.words = p.prog ? sceGxmProgramGetDefaultUniformBufferSize(p.prog) / 4 : 0;
        for (int i = 0; i < n && L.state > 0; ++i) {
            const unsigned len = frag ? 4u : kRrVLen[i];
            const SceGxmProgramParameter* q = p.slot(frag ? kRrFName[i] : kRrVName[i])->p;
            int off = -1;
            if (q && ((off = direct_offset(q, len)) < 0 || unsigned(off) + len > L.words)) L.state = -1;
            L.off[i] = short(off);
        }
        if (L.state > 0) L.img.assign(L.words, 0.0f);
        return &L;
    }
    // draw_item's vertex / fragment writes (the same places), through the cached image
    void rr_put_v(void* buf, Prog& p, RrLay* L, const VUni& u, bool vfog) {
        if (!buf) return;
        if (L && L->state > 0 && L->words) {
            float* m = L->img.data();
            const float* src[kRrVN] = {u.view_proj, u.model, u.eye, u.right, u.sun, u.shade, u.inst, u.flags, u.line, u.vfog};
            for (int i = 0; i < kRrVN; ++i)
                if (L->off[i] >= 0 && (i < kRrVN - 1 || vfog)) std::memcpy(m + L->off[i], src[i], std::size_t(kRrVLen[i]) * 4);
            std::memcpy(buf, m, std::size_t(L->words) * 4);
            return;
        }
        set(buf, p, "view_proj", u.view_proj, 16);
        set(buf, p, "model", u.model, 16);
        set(buf, p, "eye", u.eye, 4);
        set(buf, p, "right", u.right, 4);
        set(buf, p, "sun", u.sun, 4);
        set(buf, p, "shade", u.shade, 4);
        set(buf, p, "inst", u.inst, 4);
        set(buf, p, "flags", u.flags, 4);
        set(buf, p, "line", u.line, 4);
        if (vfog) set(buf, p, "vfog", u.vfog, 4);
    }
    void rr_put_f(void* buf, Prog& p, RrLay* L, const FUni& g) {
        if (!buf) return;
        if (L && L->state > 0 && L->words) {
            float* m = L->img.data();
            const float* src[kRrFN] = {g.tint, g.light, g.params, g.gs, g.fog, g.fogc, g.atst};
            for (int i = 0; i < kRrFN; ++i)
                if (L->off[i] >= 0) std::memcpy(m + L->off[i], src[i], 16);
            std::memcpy(buf, m, std::size_t(L->words) * 4);
            return;
        }
        set(buf, p, "tint", g.tint, 4);
        set(buf, p, "light_dir", g.light, 4);
        set(buf, p, "params", g.params, 4);
        set(buf, p, "gs", g.gs, 4);
        set(buf, p, "fog", g.fog, 4);
        set(buf, p, "fog_colour", g.fogc, 4);
        set(buf, p, "atst", g.atst, 4);
    }
    // bind_tex's rule on a unit
    void rr_bind(unsigned unit, const SceGxmTexture& t) {
        if (unit >= kUnits) return;
        if (bound_ok_[unit] && std::memcmp(&bound_[unit], &t, sizeof t) == 0) return;
        sceGxmSetFragmentTexture(ctx_, unit, &t);
        ++b1c_.tex;
        bound_[unit] = t;
        bound_ok_[unit] = true;
    }
    RrOp* rr_new(const DrawItem& it) {
        if (rr_ops_.size() >= kRrMaxOps) {
            if (!rr_rec_bad_) rr_rec_bad_ = "more draws than the record holds";
            return nullptr;
        }
        if (it.overlay || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) {
            if (!rr_rec_bad_) rr_rec_bad_ = "a 2D draw in the 3D phases";
            return nullptr;
        }
        rr_ops_.emplace_back();
        RrOp& o = rr_ops_.back();
        o.seg = std::uint8_t(rr_seg_);
        o.vbuf = it.vertices;
        o.ibuf = it.indices;
        o.vver = buffers_[it.vertices].ver;
        o.iver = buffers_[it.indices].ver;
        o.first = it.first_index;
        o.count = it.index_count;
        std::memcpy(o.model, it.model, sizeof o.model);
        return &o;
    }
    // draw_item's hook (before its stream and draw): the draw as chosen
    void rr_rec_mesh(const DrawItem& it, const VUni& u, const FUni& g, Prog& vprog, Prog& fprog, const void* recs, unsigned nrun) {
        RrT rt{rr_c_.rec_us, rr_c_.rec_t, rr_prof_rec_ ? std::uint64_t(sceKernelGetProcessTimeWide()) : 0};
        RrOp* p = rr_new(it);
        if (!p) return;
        RrOp& o = *p;
        o.kind = 0;
        o.vp = cur_vp_;
        o.f = cur_fp_;
        o.vprog = &vprog;
        o.fprog = &fprog;
        if (&vprog != rr_lv_p_) {   // (the last programs' layouts and sampler units kept: neighbours share them)
            rr_lv_ = rr_layout(vprog, false);
            rr_lv_p_ = &vprog;
        }
        if (&fprog != rr_lf_p_) {
            rr_lf_ = rr_layout(fprog, true);
            rr_lf_p_ = &fprog;
            const Prog::Param* q = fprog.slot("tex");
            rr_lf_tex_ = q->p && q->res >= 0 && unsigned(q->res) < kUnits ? q->res : -1;
            q = fprog.slot("fogtab");
            rr_lf_fog_ = q->p && q->res >= 0 && unsigned(q->res) < kUnits ? q->res : -1;
        }
        o.vlay = rr_lv_;
        o.flay = rr_lf_;
        o.dfunc = cur_dfunc_;
        o.dwrite = cur_dwrite_;
        o.cull = cur_cull_;
        if (rr_lf_tex_ >= 0 && bound_ok_[rr_lf_tex_]) {
            o.tex_unit = std::int8_t(rr_lf_tex_);
            o.tex = bound_[rr_lf_tex_];
        }
        if (rr_lf_fog_ >= 0 && bound_ok_[rr_lf_fog_]) {
            o.fog_unit = std::int8_t(rr_lf_fog_);
            o.tex2 = bound_[rr_lf_fog_];
            o.fog_cur = fog_tab_ && std::memcmp(&bound_[rr_lf_fog_], fog_tab_, sizeof *fog_tab_) == 0;
        }
        o.vfog = vfog_draw_;
        o.recs = recs;
        o.nrun = recs ? nrun : 0;
        std::memcpy(o.model, u.model, sizeof o.model);
        std::memcpy(o.shade, u.shade, sizeof o.shade);
        std::memcpy(o.inst, u.inst, sizeof o.inst);
        o.uv = u.flags[1];
        std::memcpy(o.tint, g.tint, sizeof o.tint);
        std::memcpy(o.params, g.params, sizeof o.params);
        std::memcpy(o.gs, g.gs, sizeof o.gs);
        std::memcpy(o.atst, g.atst, sizeof o.atst);
    }
    // car_emit's hook (before its stream and draw)
    void rr_rec_car(const DrawItem& it, const CarSel& s) {
        RrT rt{rr_c_.rec_us, rr_c_.rec_t, rr_prof_rec_ ? std::uint64_t(sceKernelGetProcessTimeWide()) : 0};
        RrOp* p = rr_new(it);
        if (!p) return;
        p->kind = 1;
        p->car = std::uint32_t(rr_cars_.size());
        RrCar rc;
        rc.c = it.car_;
        rc.cp = s.c;
        rc.texture = it.texture;
        rc.veh = s.c ? s.c->rp_vehicle : 0;
        rr_cars_.push_back(std::move(rc));
        rr_sel_.push_back(s);
    }
    void rr_rec_end() {
        rr_rec_ = false;
        if (rr_seg_ == 0) rr_seg1_ = rr_ops_.size();
        if (!rr_rec_bad_ && draws_ - rr_draws0_ != rr_ops_.size()) rr_rec_bad_ = "a draw of the 3D phases not recorded (another draw path)";
        if (rr_rec_bad_) {
            rr_tape_.ok = false;
            ++rr_c_.refused;
            rr_c_.why = rr_rec_bad_;
            rr_cars_.clear();   // (the CarParams let go)
            rr_sel_.clear();
            return;
        }
        rr_tape_.ok = true;
        rr_tape_.mesh = rr_tape_.car = rr_tape_.inst = 0;
        for (const RrOp& o : rr_ops_) {
            ++(o.kind ? rr_tape_.car : rr_tape_.mesh);
            rr_tape_.inst += o.recs != nullptr;
        }
        ++rr_c_.tapes;
        rr_c_.rec_ops += rr_ops_.size();
        rr_c_.rec_tapes += rr_prof_rec_;
    }
    void rr_mesh(const FrameParams& fp, const float ld[3], const RrOp& o, const Buf& vb, const Buf& ib) {
        std::uint64_t pt = rr_prof_play_ ? std::uint64_t(sceKernelGetProcessTimeWide()) : 0;
        auto lap = [&](int k) {
            if (!pt) return;
            const std::uint64_t t = sceKernelGetProcessTimeWide();
            rr_c_.sp_us[k] += t - pt;
            pt = t;
        };
        set_vp(o.vp);
        set_fp(o.f);
        set_depth(SceGxmDepthFunc(o.dfunc), SceGxmDepthWriteMode(o.dwrite));
        set_cull(SceGxmCullMode(o.cull));
        if (o.tex_unit >= 0) rr_bind(unsigned(o.tex_unit), o.tex);
        if (o.fog_unit >= 0) {
            if (!o.fog_cur) rr_bind(unsigned(o.fog_unit), o.tex2);
            else if (fog_tab_) rr_bind(unsigned(o.fog_unit), *fog_tab_);
        }
        lap(0);
        // draw_item's values: the draw's own as recorded, the scene's from this frame (pre_values' expressions)
        VUni u;
        u.prog = o.vp;
        std::memcpy(u.view_proj, fp.view_proj, sizeof u.view_proj);
        std::memcpy(u.model, o.model, sizeof u.model);
        u.eye[0] = fp.eye[0]; u.eye[1] = fp.eye[1]; u.eye[2] = fp.eye[2];
        u.right[0] = fp.right[0]; u.right[1] = fp.right[1]; u.right[2] = fp.right[2];
        u.sun[0] = fp.to_sun[0]; u.sun[1] = fp.to_sun[1]; u.sun[2] = fp.to_sun[2];
        std::memcpy(u.shade, o.shade, sizeof u.shade);
        std::memcpy(u.inst, o.inst, sizeof u.inst);
        u.flags[0] = fp.no_specular ? 1.0f : 0.0f; u.flags[1] = o.uv;
        u.line[0] = float(cur_w_); u.line[1] = float(cur_h_); u.line[2] = line_width_; u.line[3] = fp.line_far;
        if (o.vfog) std::memcpy(u.vfog, fp.fog, sizeof u.vfog);
        if (!(ureuse_ && vu_ok_ == 1 && std::memcmp(&u, &last_vu_, sizeof u) == 0)) {
            void* vu = nullptr;
            reserve_v(&vu);
            rr_put_v(vu, *o.vprog, o.vlay, u, o.vfog);
            last_vu_ = u;
            vu_ok_ = 1;
        } else ++ureused_v_;
        FUni g;
        g.prog = o.f;
        std::memcpy(g.tint, o.tint, sizeof g.tint);
        g.light[0] = ld[0]; g.light[1] = ld[1]; g.light[2] = ld[2]; g.light[3] = 0.0f;
        std::memcpy(g.params, o.params, sizeof g.params);
        std::memcpy(g.gs, o.gs, sizeof g.gs);
        std::memcpy(g.fog, fp.fog, sizeof g.fog);
        std::memcpy(g.fogc, fp.fog_colour, sizeof g.fogc);   // (no post-fog draw in these phases: alpha as the frame's)
        std::memcpy(g.atst, o.atst, sizeof g.atst);
        if (!(ureuse_ && fu_ok_ == 1 && std::memcmp(&g, &last_fu_, sizeof g) == 0)) {
            void* fu = nullptr;
            reserve_f(&fu);
            rr_put_f(fu, *o.fprog, o.flay, g);
            last_fu_ = g;
            fu_ok_ = 1;
        } else ++ureused_f_;
        lap(1);
        set_stream(vb.mem);
        ++stats_.draws;
        ++draws_;
        const std::uint32_t* idx = static_cast<const std::uint32_t*>(ib.mem) + o.first;
        if (o.recs) {   // the run's records as drawn at the tick frame (static props: their matrices the same)
            sceGxmSetVertexStream(ctx_, 1, o.recs);
            tris_ += o.count / 3 * o.nrun;
            sceGxmDrawInstanced(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, idx, o.count * o.nrun, o.count);
        } else {
            tris_ += o.count / 3;
            sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, idx, o.count);
        }
        lap(2);
        if (rr_prof_play_) ++rr_c_.sp_mesh;
        ++rr_c_.mesh;
    }
    void rr_car(const FrameParams& fp, const RrOp& o, const Buf& vb, const Buf& ib) {
        CarSel s = rr_sel_[o.car];
        const RrCar& rc = rr_cars_[o.car];
        s.c = rc.cp;
        rr_it_.texture = rc.texture;
        rr_it_.first_index = o.first;
        rr_it_.index_count = o.count;
        float* mm = rr_mats_.data() + std::size_t(o.car) * 32;   // the part's model, then its lighting axes
        const FrameParams::Replay::Car* mv = nullptr;
        if (rc.veh && fp.replay.cars && int(rc.veh) <= fp.replay.ncars && fp.replay.cars[rc.veh - 1].valid) mv = &fp.replay.cars[rc.veh - 1];
        if (mv) mat4_mul(mv->delta, o.model, mm);   // the body's motion since the tick frame, then the part as it was
        else std::memcpy(mm, o.model, sizeof o.model);
        std::memcpy(rr_it_.model, mm, sizeof rr_it_.model);
        CarVU u;
        CarFU g;
        car_values(fp, rr_it_, s, u, g);
        u.model = mm;
        if (mv) {   // the lighting axes turned with the body; the view direction from the vehicle now (add_car_draws' rule)
            float r[16];
            std::memcpy(r, mv->delta, sizeof r);
            r[12] = r[13] = r[14] = 0.0f;
            mat4_mul(r, s.c->light, mm + 16);
            u.light = mm + 16;
            float v[3] = {mv->pos[0] - fp.eye[0], mv->pos[1] - fp.eye[1], mv->pos[2] - fp.eye[2]};
            const float vl = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (vl > 0) for (float& c : v) c /= vl;
            u.vd[0] = v[0]; u.vd[1] = v[1]; u.vd[2] = v[2];
            ++rr_c_.moved;
        } else ++rr_c_.still;
        b3rmark::M rm_dc(b3rmark::kDcState);
        car_emit(fp, rr_it_, vb, ib, s, &u, &g, rm_dc);
        ++rr_c_.car;
    }
    // the record's draws [b, e) for this scene
    void rr_draw(const FrameParams& fp, const float ld[3], std::size_t b, std::size_t e) {
        const std::uint64_t t0 = sceKernelGetProcessTimeWide();
        for (std::size_t k = b; k < e && k < rr_ops_.size(); ++k) {
            const RrOp& o = rr_ops_[k];
            const Buf* vb = o.vbuf < buffers_.size() ? &buffers_[o.vbuf] : nullptr;
            const Buf* ib = o.ibuf < buffers_.size() ? &buffers_[o.ibuf] : nullptr;
            if (!vb || !ib || !vb->mem || !ib->mem || vb->ver != o.vver || ib->ver != o.iver ||
                std::size_t(o.first + o.count) * 4 > ib->cap) {
                ++rr_c_.stale;
                continue;
            }
            if (o.kind == 0) rr_mesh(fp, ld, o, *vb, *ib);
            else if (!rr_prof_play_) rr_car(fp, o, *vb, *ib);
            else {
                const std::uint64_t ct = sceKernelGetProcessTimeWide();
                rr_car(fp, o, *vb, *ib);
                rr_c_.sp_us[3] += sceKernelGetProcessTimeWide() - ct;
                ++rr_c_.sp_car;
            }
            ++rr_c_.ops;
            if (msf_scene_) msf_tick();
        }
        rr_c_.us += sceKernelGetProcessTimeWide() - t0;
    }
    void rr_line() {
        const RrCount& c = rr_c_;
        const double n = c.scenes ? double(c.scenes) : 1.0;
        std::printf("[b3gfx] WP-R1 replay (B3NATIVE_SIXTY_REPLAY 1): %llu scenes replayed: %.1f draws a scene (%.1f mesh, %.1f car parts: "
                    "%.1f moved with their vehicle, %.1f as recorded), %.3f ms CPU a scene (%.2f us a draw), %.2f a scene left out (buffer "
                    "written since); %llu tick frames recorded (%.1f draws each; the last %zu mesh, %zu car, %zu instanced runs), %llu "
                    "refused (last: %s); %llu in-between scenes without a record\n",
                    (unsigned long long)c.scenes, double(c.ops) / n, double(c.mesh) / n, double(c.car) / n, double(c.moved) / n,
                    double(c.still) / n, double(c.us) / n / 1000.0, c.ops ? double(c.us) / double(c.ops) : 0.0, double(c.stale) / n,
                    (unsigned long long)c.tapes, c.tapes ? double(c.rec_ops) / double(c.tapes) : 0.0, rr_tape_.mesh, rr_tape_.car, rr_tape_.inst,
                    (unsigned long long)c.refused, c.why ? c.why : "none", (unsigned long long)c.lost);
        auto us = [](std::uint64_t a, std::uint64_t n) { return n ? double(a) / double(n) : 0.0; };
        std::printf("[b3gfx] WP-R1 replay split (1 record / replayed scene in 16 timed, a clock read ~0.75 us in each part): record %.2f us a "
                    "draw (%.2f ms a tick frame); replayed mesh draw: state %.2f + uniforms %.2f + draw call %.2f us (%llu timed); car part "
                    "%.2f us (%llu timed)\n",
                    us(c.rec_us, c.rec_t), c.rec_tapes ? double(c.rec_us) / double(c.rec_tapes) / 1000.0 : 0.0, us(c.sp_us[0], c.sp_mesh),
                    us(c.sp_us[1], c.sp_mesh), us(c.sp_us[2], c.sp_mesh), (unsigned long long)c.sp_mesh, us(c.sp_us[3], c.sp_car),
                    (unsigned long long)c.sp_car);
        std::fflush(stdout);
        rr_c_ = RrCount{};
    }
    // scene_pass's phase walk, after the run flush at each phase's top: true when the phase was drawn here (replayed)
    bool rr_phase(const FrameParams& fp, const float ld[3], int phase, int mode) {
        if (phase == 0) {   // the scene's start
            rr_rec_ = false;
            rr_play_ = 0;
            if (mode != 0 && mode != 1 && mode != 4) return false;   // (a 2D-only scene)
            if (fp.replay.kind == 1 && live_pass_ && rr_live()) {   // a tick frame's live 3D scene: recorded
                if (rr_lay_epoch_ != epoch_) {   // (resources made again: the layouts found again, by program)
                    rr_lays_.clear();
                    rr_lay_epoch_ = epoch_;
                }
                rr_lv_p_ = rr_lf_p_ = nullptr;
                rr_ops_.clear();
                rr_cars_.clear();
                rr_sel_.clear();
                rr_seg_ = 0;
                rr_seg1_ = 0;
                rr_draws0_ = draws_;
                rr_rec_bad_ = nullptr;
                rr_rec_ = true;
                rr_prof_rec_ = ++rr_tapes_n_ % 16 == 8;
                rr_tape_.ok = false;
                rr_tape_.tick = fp.replay.tick;
                rr_tape_.frame = frames_;
                rr_tape_.epoch = epoch_;
            } else if (fp.replay.kind == 2) {
                if (replay_ready(fp.replay.tick)) {
                    rr_play_ = 1;
                    rr_mats_.resize(rr_cars_.size() * 32);
                    rr_prof_play_ = ++rr_scenes_n_ % 16 == 8;
                } else if (!rr_c_.lost++) {
                    std::printf("[b3gfx] WP-R1 replay: an in-between scene sent for replay has no record (tick %llu): its 3D world is "
                                "missing\n", (unsigned long long)fp.replay.tick);
                }
            }
        }
        if (rr_rec_) {
            if (phase == 3 && rr_seg_ == 0) {
                rr_seg_ = 1;
                rr_seg1_ = rr_ops_.size();
            }
            if (phase == 4) {
                rr_rec_end();
                rr_prof_rec_ = false;
            }
            return false;
        }
        if (!rr_play_) return false;
        if (phase == 0) {
            rr_draw(fp, ld, 0, rr_seg1_);
            return true;
        }
        if (phase == 1) return true;
        if (phase == 3) {
            rr_draw(fp, ld, rr_seg1_, rr_ops_.size());
            rr_play_ = 0;
            rr_prof_play_ = false;
            if (++rr_c_.scenes % 600 == 0) rr_line();
            return true;
        }
        return false;
    }
