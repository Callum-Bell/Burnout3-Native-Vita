    // ==== Car vertex uniforms in a block once a car (B3VITA_GXM_CARBLK=1, default 0) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: compile_variant / adopt_done / warm_allowed (the twins), the start's
    // requests, car_emit, selftest() and the 300-frame log.
    // Each car vertex form has a CV_BLK twin (key kCbKey + the form's key) that reads what one car's parts share (view_proj,
    // sh, eye, the 128 zone floats, vfog) from uniform buffer 0. Per part:
    //   - the twin's block (16-byte aligned, in this file's uncached frame ring) is written when the part's shared values
    //     differ from the twin's last block (frame, scene serial, view_proj / vfog by address, sh / eye / zones by value),
    //     else the last block is bound again;
    //   - the default buffer holds only the part's own values (model, light, view_dir, base, full, deform: ~192 bytes);
    //   - sceGxmSetVertexUniformBuffer(0, block); the fragment program is the patcher's pairing with the twin.
    // Until a twin is compiled, or its layout is not one direct buffer, a pairing is refused or the ring is full, the part
    // draws the usual way. Exact. B3VITA_GXM_CARBLK_CHECK=<n> (default 300): reused blocks re-laid and compared; a difference
    // turns it off.
    const bool cb_on_ = [] { const char* e = std::getenv("B3VITA_GXM_CARBLK"); return e && *e == '1'; }();
    const int cb_check_ = [] { const char* e = std::getenv("B3VITA_GXM_CARBLK_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 300; }();
    bool cb_force_off_ = false;   // the self-test's reference
    bool cb_dead_ = false;        // a check differed: off for the run
    static constexpr int kCbKey = 0x10000;   // + the car vertex form's key (outside every other variant range)
    static constexpr int kCbN = 5;   // the block's values
    static constexpr const char* kCbName[kCbN] = {"view_proj", "sh", "eye", "zone", "vfog"};
    static constexpr unsigned kCbLen[kCbN] = {16, 16, 4, 8 * 16, 4};
    static constexpr int kCbD = 6;   // the default buffer's values
    static constexpr const char* kCbDName[kCbD] = {"model", "light", "view_dir", "base", "full", "deform"};
    static constexpr unsigned kCbDLen[kCbD] = {16, 16, 4, 4, 4, 4};
    static constexpr unsigned kCbMaxWords = 512;
    struct CbLay {   // a twin's layout: the block's places (floats, -1 absent) and the default buffer's model place
        int cont = -1;
        short off[kCbN] = {};
        unsigned words = 0;   // the block's floats (a multiple of 4)
        short doff[kCbD] = {};   // the default buffer's places (floats, -1 absent)
    };
    std::unordered_map<const Variant*, CbLay> cb_lays_;
    struct CbEnt {   // a car vertex form met in car_emit (by its vertex program)
        const void* src_vp = nullptr;
        int key = -1;                  // the form's key (kCarVV + 0: car_v.cg itself); -1 not a twin form
        int state = 0;                 // 0 twin not ready, 1 ready, -1 none (not a form / twin failed)
        std::uint64_t asked = ~0ull;   // the frame its twin was last looked up
        Variant* twin = nullptr;
        const CbLay* lay = nullptr;
        // the patcher's pairings (car_select's fragment program, MSAA mode) -> the twin's
        const SceGxmFragmentProgram* fin[8] = {};
        SceGxmFragmentProgram* fout[8] = {};
        int fms[8] = {};
        unsigned fnext = 0;
        // the last block written for this twin and its sources
        void* blk = nullptr;
        std::uint64_t frame = ~0ull, scene = 0;
        const float *view_proj = nullptr, *vfog = nullptr;
        float sh[16] = {}, eye[4] = {}, zone[8 * 16] = {};
        int m = -1;
        float img[kCbMaxWords];   // what the block holds
    };
    std::vector<std::unique_ptr<CbEnt>> cb_ents_;
    std::size_t cb_last_ = 0;
    static constexpr int kCbRing = 4;
    static constexpr unsigned kCbRingBytes = 128u * 1024u;   // a slot: ~160 blocks of ~800 bytes a frame
    Block cb_ring_;
    unsigned cb_used_[kCbRing] = {};
    std::uint64_t cb_frame_[kCbRing] = {~0ull, ~0ull, ~0ull, ~0ull};
    int cb_ring_state_ = 0;   // 0 not made, 1 ok, -1 failed
    float cb_scratch_[kCbMaxWords];
    std::uint64_t cb_parts_ = 0, cb_blocks_ = 0, cb_reused_ = 0, cb_bytes_ = 0, cb_notwin_ = 0, cb_full_ = 0, cb_refused_ = 0, cb_cmp_n_ = 0,
                  cb_cmp_bad_ = 0, cb_peak_ = 0;
    std::uint64_t cb_last_n_[7] = {};
    unsigned cb_runs_ = 0, cb_bad_ = 0;

    bool cb_live() const { return cb_on_ && !cb_force_off_ && !cb_dead_ && fast_ && variants_ && carslim_on() && carub_ == 0 && !pre_live(); }
    static bool cb_key(int key) { return key >= kCbKey && key < kCbKey + 0x5000; }
    // the car vertex form's defines (compile_variant's for that key); false: not a form with a twin
    bool cb_defs(int k, std::string& d) const {
        auto add = [&](int b) {
            if (b & 1) d += "#define CV_NOENH 1\n";
            if (b & 2) d += "#define CV_NODEFORM 1\n";
        };
        if (k >= kCarVV && k < kCarVV + 4) { add(k - kCarVV); return true; }   // car_v.cg itself (+ 0) and its trimmed twins
        if (k >= kVfogCarV && k < kVfogCarV + 4) { d += "#define CV_VFOG 1\n"; add(k - kVfogCarV); return true; }
        if (k >= kVenvCarV && k < kVenvCarV + 8) {
            d += "#define CV_VENV 1\n";
            if ((k - kVenvCarV) & 4) d += "#define CV_VFOG 1\n";
            add(k - kVenvCarV);
            return true;
        }
        if (k >= kSkyNdV && k < kSkyNdV + 8) {   // SKYND (+ VFOG 4)
            d += "#define CV_VENV 1\n#define CV_SKYND 1\n";
            if ((k - kSkyNdV) & 4) d += "#define CV_VFOG 1\n";
            add(k - kSkyNdV);
            return true;
        }
        return false;
    }
    SceGxmProgram* cb_compile(int key) {
        std::string d = "#define CV_BLK 1\n";
        if (!cb_defs(key - kCbKey, d)) return nullptr;
        const std::string src = d + kCg_car_v;
        char nm[40];
        std::snprintf(nm, sizeof nm, "car_v_blk%x.cg", unsigned(key - kCbKey));
        return compile(nm, src.c_str(), true);
    }
    // adopt_done: the twin's layout (every block value in one non-default container at direct offsets, the model at a
    // direct offset of the default buffer); false: not usable
    bool cb_adopt(Variant& v, int key) {
        CbLay L;
        const SceGxmProgramParameter* mp = v.prog.param("model");
        const int dcont = mp ? int(sceGxmProgramParameterGetContainerIndex(mp)) : -1;
        const char* why = nullptr;
        if (!mp) why = "no model";
        for (int i = 0; i < kCbD && !why; ++i) {
            L.doff[i] = -1;
            const SceGxmProgramParameter* p = v.prog.param(kCbDName[i]);
            if (!p) continue;
            if (int(sceGxmProgramParameterGetContainerIndex(p)) != dcont) why = "a part value not in the default buffer";
            else if ((L.doff[i] = short(direct_offset(p, kCbDLen[i]))) < 0) why = "a part value not at a direct offset";
        }
        unsigned top = 0;
        for (int i = 0; i < kCbN && !why; ++i) {
            L.off[i] = -1;
            const SceGxmProgramParameter* p = v.prog.param(kCbName[i]);
            if (!p) continue;   // unused (the compiler removed it) or not in this form
            const int c = int(sceGxmProgramParameterGetContainerIndex(p));
            if (sceGxmProgramParameterGetCategory(p) != SCE_GXM_PARAMETER_CATEGORY_UNIFORM || c == dcont || (L.cont >= 0 && c != L.cont)) {
                why = "a value not in one uniform buffer";
                break;
            }
            L.cont = c;
            const int off = direct_offset(p, kCbLen[i]);
            if (off < 0) {
                why = "a value not at a direct offset";
                break;
            }
            L.off[i] = short(off);
            top = std::max(top, unsigned(off) + kCbLen[i]);
        }
        L.words = (top + 3u) & ~3u;
        if (!why && (L.cont < 0 || L.words == 0 || L.words > kCbMaxWords)) why = "no block / too large";
        std::printf("[b3gfx] RCPU-1 CARBLK: car_v_blk%x buffer %d (%u bytes), default %u bytes: %s%s\n", unsigned(key - kCbKey), L.cont, L.words * 4u,
                    v.prog.prog ? unsigned(sceGxmProgramGetDefaultUniformBufferSize(v.prog.prog)) : 0u, why ? "NOT USED: " : "ready", why ? why : "");
        if (why) return false;
        cb_lays_[&v] = L;
        return true;
    }
    // the start (with the switch): every twin of the forms whose switches are on
    void cb_request() {
        if (!cb_on_) return;
        int n = 0;
        auto req = [&](int k) { request(true, kCbKey + k); ++n; };
        req(kCarVV);
        if (carvv_) for (int k = 1; k < 4; ++k) req(kCarVV + k);
        if (vfog_) for (int k = 0; k < 4; ++k) req(kVfogCarV + k);
        if (cvenv_env_)
            for (int k = 0; k < 8; ++k)
                if (vfog_ || !(k & 4)) req(kVenvCarV + k);
        if (cvenv_env_ && (sh_bits_ & 2))
            for (int k = 0; k < 8; ++k)
                if (vfog_ || !(k & 4)) req(kSkyNdV + k);
        std::printf("[b3gfx] RCPU-1 CARBLK (B3VITA_GXM_CARBLK 1, CARBLK_CHECK %d): %d car vertex twins requested at the start\n", cb_check_, n);
    }
    void* cb_alloc(unsigned bytes) {
        if (cb_ring_state_ == 0) {
            GpuTag gt_mem1_car(kGpuTagCar);   // the census's tag
            cb_ring_state_ = gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kCbRing * kCbRingBytes, SCE_GXM_MEMORY_ATTRIB_READ, cb_ring_) ? 1 : -1;
            std::printf("[b3gfx] RCPU-1 CARBLK: car blocks (%d x %u KB ring) %s\n", kCbRing, kCbRingBytes / 1024, cb_ring_state_ > 0 ? "ready" : "NOT MADE (off)");
            std::fflush(stdout);
        }
        if (cb_ring_state_ < 0) return nullptr;
        const int s = int(frames_ % kCbRing);
        if (cb_frame_[s] != frames_) {   // the slot's last frame is kCbRing frames old: the GPU is done with it
            ring_reuse(1, cb_frame_[s]);
            cb_frame_[s] = frames_;
            cb_used_[s] = 0;
        }
        if (bytes == 0 || cb_used_[s] + bytes > kCbRingBytes) return nullptr;
        void* p = static_cast<std::uint8_t*>(cb_ring_.base) + std::size_t(s) * kCbRingBytes + cb_used_[s];
        cb_used_[s] += align_up(bytes, 16);
        cb_peak_ = std::max<std::uint64_t>(cb_peak_, cb_used_[s]);
        return p;
    }
    // the part's vertex form's entry (by its vertex program)
    CbEnt* cb_ent(const CarSel& s) {
        const void* vp = s.cvv ? static_cast<const void*>(s.cvv->vp) : static_cast<const void*>(car_vp_);
        if (cb_last_ < cb_ents_.size() && cb_ents_[cb_last_]->src_vp == vp) return cb_ents_[cb_last_].get();
        for (std::size_t i = 0; i < cb_ents_.size(); ++i)
            if (cb_ents_[i]->src_vp == vp) {
                cb_last_ = i;
                return cb_ents_[i].get();
            }
        auto e = std::make_unique<CbEnt>();
        e->src_vp = vp;
        if (!s.cvv) e->key = kCarVV;
        else
            for (auto& kv : vvars_)
                if (&kv.second == s.cvv) {
                    e->key = kv.first;
                    break;
                }
        std::string d;
        if (e->key < 0 || !cb_defs(e->key, d)) e->state = -1;
        cb_ents_.push_back(std::move(e));
        cb_last_ = cb_ents_.size() - 1;
        return cb_ents_.back().get();
    }
    // car_emit: the part's twin and fragment program (`f`), or nullptr (the usual way)
    CbEnt* cb_pick(const CarSel& s, SceGxmFragmentProgram*& f) {
        CbEnt* e = cb_ent(s);
        if (e->state == 0 && e->asked != frames_) {   // (at most one lookup a frame while it compiles)
            e->asked = frames_;
            if (Variant* t = variant(true, kCbKey + e->key)) {
                const auto it = cb_lays_.find(t);
                if (it == cb_lays_.end()) e->state = -1;   // (compiled, layout not usable)
                else {
                    e->twin = t;
                    e->lay = &it->second;
                    e->state = 1;
                }
            } else {
                const auto it = vvars_.find(kCbKey + e->key);
                if (it != vvars_.end() && !it->second.ok && it->second.prog.prog) e->state = -1;   // (adopted, not ok)
            }
        }
        if (e->state != 1) {
            ++cb_notwin_;
            return nullptr;
        }
        const int ms = int(fp_msaa_);
        for (unsigned i = 0; i < 8; ++i)
            if (e->fin[i] == s.f && e->fms[i] == ms) {
                f = e->fout[i];
                if (!f) ++cb_refused_;
                return f ? e : nullptr;
            }
        f = fragment_program(*s.cfp, e->twin->prog, s.cb);
        const unsigned i = e->fnext++ % 8u;
        e->fin[i] = s.f;
        e->fms[i] = ms;
        e->fout[i] = f;
        if (!f) {
            ++cb_refused_;
            return nullptr;
        }
        return e;
    }
    static bool cb_same(const CbEnt& e, const CarVU& u, int m) {
        return e.m == m && e.view_proj == u.view_proj && e.vfog == ((m & 2) ? u.vfog : nullptr) && std::memcmp(e.eye, u.eye, sizeof e.eye) == 0 &&
               std::memcmp(e.sh, u.sh, sizeof e.sh) == 0 && (!(m & 1) || std::memcmp(e.zone, u.zone, sizeof e.zone) == 0);
    }
    // the block's image from the part's values (car_put_v's values at the twin's places)
    static void cb_lay_img(float* b, const CbLay& L, const CarVU& u, bool zones, bool vfog) {
        std::memset(b, 0, std::size_t(L.words) * 4);
        const float* src[kCbN] = {u.view_proj, u.sh, u.eye, zones ? u.zone : nullptr, vfog ? u.vfog : nullptr};
        for (int i = 0; i < kCbN; ++i)
            if (L.off[i] >= 0 && src[i]) std::memcpy(b + L.off[i], src[i], std::size_t(kCbLen[i]) * 4);
    }
    // car_emit: the part's vertex uniforms through its twin's block; false: not now (the caller draws the usual way)
    bool cb_write(CbEnt& e, const CarVU& u, bool zones, bool vfog) {
        const CbLay& L = *e.lay;
        const int m = (zones ? 1 : 0) | (vfog ? 2 : 0);
        if (e.blk && e.frame == frames_ && e.scene == chs_scene_ && cb_same(e, u, m)) {
            if (cb_check_ > 0 && check_due(cb_check_, 1)) {
                cb_lay_img(cb_scratch_, L, u, zones, vfog);
                ++cb_cmp_n_;
                if (std::memcmp(cb_scratch_, e.img, std::size_t(L.words) * 4) != 0) {
                    if (!cb_cmp_bad_++) {
                        std::printf("[b3gfx] RCPU-1 CARBLK frame %llu: a reused car block DIFFERS from the part's values: CARBLK off\n",
                                    (unsigned long long)frames_);
                        std::fflush(stdout);
                    }
                    cb_dead_ = true;
                    return false;
                }
            }
            ++cb_reused_;
        } else {
            void* b = cb_alloc(L.words * 4u);
            if (!b) {
                ++cb_full_;
                return false;
            }
            cb_lay_img(e.img, L, u, zones, vfog);
            uni_copy(static_cast<float*>(b), e.img, L.words);
            e.blk = b;
            e.frame = frames_;
            e.scene = chs_scene_;
            e.view_proj = u.view_proj;
            e.vfog = vfog ? u.vfog : nullptr;
            std::memcpy(e.sh, u.sh, sizeof e.sh);
            std::memcpy(e.eye, u.eye, sizeof e.eye);
            if (zones) std::memcpy(e.zone, u.zone, sizeof e.zone);
            e.m = m;
            ++cb_blocks_;
            cb_bytes_ += L.words * 4u;
        }
        void* vu = nullptr;
        reserve_v(&vu);
        if (vu) {   // the part's own values at the twin's places (car_put_v's values)
            const float* src[kCbD] = {u.model, u.light, u.vd, u.base, u.full, u.deform};
            float* d = static_cast<float*>(vu);
            for (int i = 0; i < kCbD; ++i)
                if (L.doff[i] >= 0) uni_copy(d + L.doff[i], src[i], kCbDLen[i]);
        }
        sceGxmSetVertexUniformBuffer(ctx_, unsigned(L.cont), e.blk);
        ub_bound_ = nullptr;   // its camera buffer bound again at the next mesh draw
        vu_ok_ = 0;            // (the default buffer holds the part's values alone: never reused for another draw_car)
        cb_bytes_ += 192;
        ++cb_parts_;
        return true;
    }
    // the self-test's pair: the frame drawn with CARBLK off and on (every other switch as live: the same variant forms on
    // both sides), byte for byte
    void cb_selftest(const FrameParams& fp, const Items& items) {
        if (!cb_on_ || cb_dead_) return;
        std::vector<std::uint8_t> ref, cu;
        cb_force_off_ = true;
        const bool b = draw_offscreen(kW, kH, fp, items, ref);
        cb_force_off_ = false;
        const std::uint64_t p0 = cb_parts_, k0 = cb_blocks_;
        const bool c = draw_offscreen(kW, kH, fp, items, cu);
        std::size_t cd = 0;
        for (std::size_t i = 0; b && c && i < ref.size() && i < cu.size(); ++i) cd += ref[i] != cu[i];
        ++cb_runs_;
        if (cd || !b || !c) ++cb_bad_;
        std::printf("[b3gfx] selftest frame %llu (RCPU-1 CARBLK): %llu car parts through %llu blocks: %s (%zu bytes differ; %u of %u checks bad)\n",
                    (unsigned long long)frames_, (unsigned long long)(cb_parts_ - p0), (unsigned long long)(cb_blocks_ - k0),
                    !b || !c ? "NOT CHECKED" : cd ? "DIFFER" : "identical", cd, cb_bad_, cb_runs_);
    }
    void cb_line() {
        if (!cb_on_) return;
        const std::uint64_t now[7] = {cb_parts_, cb_blocks_, cb_reused_, cb_bytes_, cb_notwin_, cb_full_, cb_refused_};
        double d[7];
        for (int i = 0; i < 7; ++i) {
            d[i] = double(now[i] - cb_last_n_[i]) / 300.0;
            cb_last_n_[i] = now[i];
        }
        int ready = 0, made = 0;
        for (const auto& e : cb_ents_)
            if (e->state >= 0) {
                ++made;
                ready += e->state == 1;
            }
        std::printf("[b3gfx] RCPU-1 CARBLK (B3VITA_GXM_CARBLK 1) a frame: %.1f parts through blocks (%.1f blocks written, %.1f reused; %.0f bytes), "
                    "%.1f parts the usual way (no twin %.1f, ring full %.1f, pairing refused %.1f); twins ready %d of %d forms met (%zu layouts), "
                    "ring peak %llu bytes; checked %llu (CARBLK_CHECK %d): %s%s\n",
                    d[0], d[1], d[2], d[3], d[4] + d[5] + d[6], d[4], d[5], d[6], ready, made, cb_lays_.size(), (unsigned long long)cb_peak_,
                    (unsigned long long)cb_cmp_n_, cb_check_, cb_cmp_bad_ ? "DIFFER" : cb_cmp_n_ ? "identical" : "none checked",
                    cb_dead_ ? " (off for the run)" : "");
    }
