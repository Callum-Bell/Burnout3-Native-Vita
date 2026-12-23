    // ==== The crash frame's vertex side (every switch defaults to 0: nothing here runs and no GXM call changes) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: gpu_watch (vx_vnote, vx_frame), the 300-frame block (vx_line), q_draw
    // (vx_count, cg_vonly_draw), scene_pass's phase loop (msfp_phase) and 2D stage, set_clip (cg_clip_mode), car_select /
    // draw_car (CARZ0: CarSel::z0), draw_frame (vx_draw_frame).
    // gpu_watch waits for notes in order, so a vertex note is looked at only after the previous frame's fragments are done:
    // the raw "vertex tail" is mostly queueing. What costs a GPU-bound frame is the vertex / tiling work its fragments had to
    // wait for, plus the next frame's vertex shading sharing the USSEs.
    // (1) B3VITA_GPU_VEXPOSE=1 (measurement): per frame the exposed vertex time (for each vertex note not yet passed when
    //     looked at: its end - max(its EndScene call, the previous frame's last fragment done)); a passed note counts 0.
    //     Every 300 frames, crash and driving apart: "[b3gfx] GPU-VX exposed vertex ...".
    const bool vx_on_ = [] { const char* e = std::getenv("B3VITA_GPU_VEXPOSE"); return e && *e == '1'; }();
    struct VxAcc {
        std::atomic<std::uint64_t> n{0}, busy{0}, exp{0}, vn{0}, hid{0}, tail{0}, tail_n{0}, over_n{0}, over_busy{0}, over_exp{0};
        std::atomic<std::uint32_t> bins[6] = {};
    };
    VxAcc vx_acc_[2];                     // [crash]
    std::uint64_t vx_frame_exp_ = 0;      // (watch thread) this frame's exposed vertex ns so far
    std::uint32_t vx_frame_vn_ = 0, vx_frame_hid_ = 0;
    std::uint64_t vx_frame_tail_ = 0;
    std::uint32_t vx_frame_tail_n_ = 0;
    void vx_vnote(bool passed, std::uint64_t done, std::uint64_t prev_any, std::uint64_t call_ns) {   // gpu_watch (kind 4)
        ++vx_frame_vn_;
        if (passed) {
            ++vx_frame_hid_;
            return;
        }
        const std::uint64_t from = std::max(prev_any, call_ns);
        if (done > from) vx_frame_exp_ += done - from;
        if (done > call_ns) {
            vx_frame_tail_ += done - call_ns;
            ++vx_frame_tail_n_;
        }
    }
    void vx_frame(std::uint64_t busy, bool crash) {   // gpu_watch: the frame's busy time (display wait apart)
        VxAcc& a = vx_acc_[crash ? 1 : 0];
        const std::uint64_t e = std::min(vx_frame_exp_, busy);
        a.n.fetch_add(1, std::memory_order_relaxed);
        a.busy.fetch_add(busy, std::memory_order_relaxed);
        a.exp.fetch_add(e, std::memory_order_relaxed);
        a.vn.fetch_add(vx_frame_vn_, std::memory_order_relaxed);
        a.hid.fetch_add(vx_frame_hid_, std::memory_order_relaxed);
        a.tail.fetch_add(vx_frame_tail_, std::memory_order_relaxed);
        a.tail_n.fetch_add(vx_frame_tail_n_, std::memory_order_relaxed);
        if (busy > 16683000u) {
            a.over_n.fetch_add(1, std::memory_order_relaxed);
            a.over_busy.fetch_add(busy, std::memory_order_relaxed);
            a.over_exp.fetch_add(e, std::memory_order_relaxed);
        }
        const std::uint64_t ms = e / 1000000u;
        const int b = e == 0 ? 0 : ms < 1 ? 1 : ms < 2 ? 2 : ms < 4 ? 3 : ms < 8 ? 4 : 5;
        a.bins[b].fetch_add(1, std::memory_order_relaxed);
        vx_frame_exp_ = vx_frame_tail_ = 0;
        vx_frame_vn_ = vx_frame_hid_ = vx_frame_tail_n_ = 0;
    }

    // (2) B3VITA_GPU_CRASHSPLIT_VONLY=1 (with B3VITA_GPU_CRASHSPLIT 1; measurement): the class a frame leaves out is drawn
    //     with its vertex work kept and no tile touched (SCE_GXM_REGION_CLIP_ALL), so ref - vonly is its tiling + fragment
    //     cost and vonly - skip its vertex shading. Slot 24: the whole frame clipped (the frame's vertex floor; wrong picture).
    const bool cg_vonly_ = cg_on_ && [] { const char* e = std::getenv("B3VITA_GPU_CRASHSPLIT_VONLY"); return e && *e == '1'; }();
    std::uint64_t cg_vonly_n_ = 0;
    int cg_prev_slot_ = 0;
    SceGxmRegionClipMode cg_clip_mode() const { return cg_slot_ == 24 && live_pass_ ? SCE_GXM_REGION_CLIP_ALL : SCE_GXM_REGION_CLIP_OUTSIDE; }
    void cg_vonly_draw(const FrameParams& fp, const DrawItem& it, const float ld[3]) {
        if (!run_.empty()) q_flush(fp, ld);
        if (!carq_.empty()) cp_flush(fp, ld);
        sceGxmSetRegionClip(ctx_, SCE_GXM_REGION_CLIP_ALL, 0, 0, unsigned(cur_w_ - 1), unsigned(cur_h_ - 1));
        draw_item(fp, it, ld);
        if (clip_ok_) sceGxmSetRegionClip(ctx_, cg_clip_mode(), clip_[0], clip_[1], clip_[2], clip_[3]);
        else set_clip(0, 0, unsigned(cur_w_ - 1), unsigned(cur_h_ - 1));
        ++cg_vonly_n_;
    }
    void cg_vx_slot() {   // cg_frame: a frame into / out of slot 24 sets its clip mode again
        if ((cg_slot_ == 24) != (cg_prev_slot_ == 24)) clip_ok_ = false;
        cg_prev_slot_ = cg_slot_;
    }

    // (3) B3VITA_GPU_VCENSUS=1 (measurement): the live 3D draws by class (draws and indices a frame) and the car parts by
    //     vertex form (deformed, CARZ0, z0-able, undeformed; with / without CARVENV), with the mean vertex program size.
    const bool vx_census_ = [] { const char* e = std::getenv("B3VITA_GPU_VCENSUS"); return e && *e == '1'; }();
    static constexpr int kVxClasses = 18;
    std::uint64_t vxc_d_[kVxClasses] = {}, vxc_i_[kVxClasses] = {}, vxc_frames_ = 0;
    std::uint64_t vxc_car_n_[4][2] = {}, vxc_car_i_[4][2] = {}, vxc_car_b_[4][2] = {};   // [deformed, z0 drawn, z0-able, undeformed][venv]
    int vx_class(const DrawItem& it) const {   // cg_class's classes, the effects' buffers whenever b3live notes them
        if (it.overlay) return 13;
        if (it.vertices != kNone && b3live::fx_vb_on()) {
            const BufferId v = it.vertices;
            if (v == b3live::g_fx_vb[b3live::kFxVbPopcorn].load(std::memory_order_relaxed)) return 14;
            if (v == b3live::g_fx_vb[b3live::kFxVbParticles].load(std::memory_order_relaxed)) return 15;
            if (v == b3live::g_fx_vb[b3live::kFxVbSparks].load(std::memory_order_relaxed) ||
                v == b3live::g_fx_vb[b3live::kFxVbSparksHalf].load(std::memory_order_relaxed)) return 16;
            if (v == b3live::g_fx_vb[b3live::kFxVbFlash].load(std::memory_order_relaxed)) return 17;
        }
        if (it.post_fog && !it.effect) return 9;
        if (it.post_fog) return effect_mode(it.gs_alpha) == 1 ? 11 : 10;
        if (it.effect) return 8;
        if (it.shading == Shading::kCar) return car_blended(it) ? 7 : 6;
        if (it.shading == Shading::kSky) return 4;
        if (is_line(it)) return 3;
        if (it.blend == Blend::kAlpha) return 5;
        if (it.instance[3] >= 0.0f) return 2;
        return 1;
    }
    void vx_count(const DrawItem& it) {   // q_draw (a live pass)
        const int k = vx_class(it);
        ++vxc_d_[k];
        vxc_i_[k] += it.index_count;
    }
    void vx_car(const CarSel& s, const DrawItem& it) {   // draw_car, as the part is drawn
        const CarParams& c = *s.c;
        const int form = c.zones <= 0 ? 3 : s.z0 ? 1 : cz0_part(it) ? 2 : 0;
        const int v = s.venv ? 1 : 0;
        const SceGxmProgram* p = s.cvv ? s.cvv->prog.prog : car_v_.prog;
        ++vxc_car_n_[form][v];
        vxc_car_i_[form][v] += it.index_count;
        vxc_car_b_[form][v] += p ? sceGxmProgramGetSize(p) : 0;
    }

    // (4) B3VITA_GPU_CARZ0=1 (exact): a car part listed with zones whose every vertex carries the influences (0, 0) is drawn
    //     as an undeformed part (no zone[8], the "no zones" vertex twin): car_v.cg's zone blend gives such a vertex exactly its
    //     own position and normal (zone_share(0) is a zero matrix, rest = 1). A vertex with weight 0 but zone bits set is not
    //     such a vertex. The scan is made once per (buffers, write serials, range). Off with the car palette or CARUB.
    //     B3VITA_GPU_CARZ0_VERIFY=<n> (default 1): the frame drawn without / with, byte-compared; a difference turns it off.
    const bool cz0_on_ = [] { const char* e = std::getenv("B3VITA_GPU_CARZ0"); return e && *e == '1'; }();
    const int cz0_verify_ = [] { const char* e = std::getenv("B3VITA_GPU_CARZ0_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 1; }();
    bool cz0_force_off_ = false, cz0_dead_ = false;
    bool cz0_part_ = false;   // car_select: this part takes CARZ0 (cs_key's bit 7 with it)
    struct Cz0Key {
        std::uint32_t vb, ib, first, count;
        std::uint64_t vver, iver;
        bool operator==(const Cz0Key& o) const {
            return vb == o.vb && ib == o.ib && first == o.first && count == o.count && vver == o.vver && iver == o.iver;
        }
    };
    struct Cz0Hash {
        std::size_t operator()(const Cz0Key& k) const {
            std::uint64_t h = 1469598103934665603ull;
            for (std::uint64_t v : {std::uint64_t(k.vb), std::uint64_t(k.ib), std::uint64_t(k.first), std::uint64_t(k.count), k.vver, k.iver})
                h = (h ^ v) * 1099511628211ull;
            return std::size_t(h ^ (h >> 32));
        }
    };
    std::unordered_map<Cz0Key, bool, Cz0Hash> cz0_tab_;
    std::uint64_t cz0_scans_ = 0, cz0_scans_yes_ = 0, cz0_n_ = 0, cz0_idx_ = 0, cz0_zoned_ = 0, cz0_checks_ = 0, cz0_bad_ = 0, cz0_seen_ = 0;
    bool cz0_live() const { return cz0_on_ && !cz0_force_off_ && !cz0_dead_ && fast_ && carub_ == 0 && !cp_live(); }
    // the part's every vertex (index range) has the influences (0, 0); false when it cannot be told (dynamic, out of range)
    bool cz0_part(const DrawItem& it) {
        if (!it.index_count || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) return false;
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (!vb.mem || !ib.mem || vb.dyn || ib.dyn) return false;
        if ((std::size_t(it.first_index) + it.index_count) * 4 > ib.cap) return false;
        const Cz0Key k{std::uint32_t(it.vertices), std::uint32_t(it.indices), it.first_index, it.index_count, vb.ver, ib.ver};
        const auto f = cz0_tab_.find(k);
        if (f != cz0_tab_.end()) return f->second;
        if (cz0_tab_.size() >= 16384) cz0_tab_.clear();
        const std::uint32_t* x = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
        const Vertex* vv = static_cast<const Vertex*>(vb.mem);
        const std::size_t nv = vb.cap / sizeof(Vertex);
        bool ok = true;
        for (std::uint32_t i = 0; i < it.index_count && ok; ++i) {
            const std::uint32_t q = x[i];
            ok = q < nv && vv[q].extra[0] == 0 && vv[q].extra[1] == 0;
        }
        ++cz0_scans_;
        cz0_scans_yes_ += ok;
        cz0_tab_.emplace(k, ok);
        return ok;
    }
    // car_select: whether this part is drawn without its zone blend
    void cz0_select(const DrawItem& it) {
        cz0_part_ = false;
        if (it.car().zones <= 0 || !cz0_live()) return;
        cz0_part_ = cz0_part(it);
    }
    void cz0_count(const CarSel& s, const DrawItem& it) {   // draw_car
        if (!cz0_on_ || s.c->zones <= 0) return;
        ++cz0_zoned_;
        if (s.z0) {
            ++cz0_n_;
            cz0_idx_ += it.index_count;
        }
    }
    void cz0_verify(const FrameParams& fp, const Items& items) {
        if (!cz0_live() || cz0_verify_ <= 0 || !variants_) return;
        if (cz0_checks_ > 0 && (cz0_verify_ == 1 || ++cz0_seen_ % std::uint64_t(cz0_verify_) != 0)) return;
        std::uint64_t any = 0;
        for (const DrawItem& it : items)
            if (!it.overlay && it.shading == Shading::kCar && it.car().zones > 0 && cz0_part(it)) ++any;
        if (!any) return;
        std::vector<std::uint8_t> s0, s1;
        cz0_force_off_ = true;
        ++cs_epoch_;   // (the car_select memo: the parts chosen again both ways)
        const bool a = draw_offscreen(kW, kH, fp, items, s0);
        cz0_force_off_ = false;
        ++cs_epoch_;
        const bool b = draw_offscreen(kW, kH, fp, items, s1);
        std::size_t differ = 0;
        int mx = 0;
        const bool ok = a && b && s0.size() == s1.size();
        for (std::size_t i = 0; ok && i < s0.size(); ++i)
            if (s0[i] != s1[i]) {
                ++differ;
                mx = std::max(mx, std::abs(int(s0[i]) - int(s1[i])));
            }
        ++cz0_checks_;
        if (ok && differ) {
            ++cz0_bad_;
            cz0_dead_ = true;
            ++cs_epoch_;
        }
        const bool crash = b3live::audio_scene::crash().load(std::memory_order_relaxed);
        std::printf("[b3gfx] GPU-VX CARZ0 check (B3VITA_GPU_CARZ0_VERIFY %d) frame %llu (%s): %llu parts without the zone blend: %s (%zu bytes "
                    "differ, max %d); checks %llu, bad %llu%s\n",
                    cz0_verify_, (unsigned long long)frames_, crash ? "a crash frame" : "a driving frame", (unsigned long long)any,
                    !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ, mx, (unsigned long long)cz0_checks_,
                    (unsigned long long)cz0_bad_, cz0_dead_ ? ": CARZ0 off" : "");
        std::fflush(stdout);
    }

    // (5) B3VITA_GPU_MSFLUSH_PHASE=<mask> (exact; with B3VITA_GPU_MSFLUSH > 0): a mid-scene flush also at the start of each
    //     scene phase whose bit is set (3 blended, 4 effects, 5 post-fog, 6 the 2D stage; e.g. 120 = 3..6), so the frame's
    //     last heavy sprites are tiled while the rest is recorded. Covered by B3VITA_GPU_MSFLUSH_VERIFY.
    const unsigned msfp_mask_ = [] { const char* e = std::getenv("B3VITA_GPU_MSFLUSH_PHASE"); return e && *e ? unsigned(std::max(0, std::atoi(e))) & 0x7Eu : 0u; }();
    std::uint64_t msfp_n_ = 0;
    void msfp_phase(int phase) {   // scene_pass, at a phase's start (after q_flush)
        if (!msfp_mask_ || !msf_scene_ || !((msfp_mask_ >> phase) & 1u) || draws_ == msf_at_) return;
        if (msf_state_ == 0 && live_pass_ && msf_verify_ > 0) return;   // (live flushes only after the flush check, as msf_tick)
        msf_at_ = draws_;
        const int r = sceGxmMidSceneFlush(ctx_, SCE_GXM_MIDSCENE_PRESERVE_DEFAULT_UNIFORM_BUFFERS, nullptr, nullptr);
        if (r < 0) {
            ++msf_err_;
            if (msf_state_ != 2) {
                msf_state_ = 2;
                std::printf("[b3gfx] WP-A mid-scene flush refused (0x%08X, GPU-VX phase %d): off\n", unsigned(r), phase);
            }
            msf_scene_ = false;
            return;
        }
        ++msf_count_;
        ++msfp_n_;
        gt_kick(false);   // vertex work kicked
        msfk_forget();
        st_reassert();    // PUNCH 3 exact
    }

    // draw_frame (as fxnd_frame): the census's frame count and CARZ0's check
    void vx_draw_frame(const FrameParams& fp, const Items& items) {
        if (vx_census_) ++vxc_frames_;
        if (cz0_on_) cz0_verify(fp, items);
    }
    std::uint64_t msfp_last_ = 0, cz0_last_n_ = 0, cz0_last_idx_ = 0, cz0_last_zoned_ = 0, vx_lines_ = 0;
    void vx_line() {   // the 300-frame block
        ++vx_lines_;
        for (int c = 0; vx_on_ && c < 2; ++c) {
            VxAcc& a = vx_acc_[c];
            const std::uint64_t n = a.n.exchange(0), busy = a.busy.exchange(0), ex = a.exp.exchange(0), vn = a.vn.exchange(0),
                                hid = a.hid.exchange(0), tail = a.tail.exchange(0), tn = a.tail_n.exchange(0), on = a.over_n.exchange(0),
                                ob = a.over_busy.exchange(0), oe = a.over_exp.exchange(0);
            std::uint32_t bins[6];
            for (int b = 0; b < 6; ++b) bins[b] = a.bins[b].exchange(0);
            if (!n) continue;
            std::printf("[b3gfx] GPU-VX exposed vertex (B3VITA_GPU_VEXPOSE 1) %s %llu frames: busy %.2f ms, exposed %.2f ms (hidden %llu of %llu "
                        "vertex notes; true tail %.2f ms over the not-hidden), fragment ~%.2f; over 16.7 ms: %llu frames, busy %.2f, exposed %.2f "
                        "(%.0f %% of their busy); exposed bins 0 / <1 / <2 / <4 / <8 / >=8 ms: %u / %u / %u / %u / %u / %u\n",
                        c ? "crash" : "driving", (unsigned long long)n, double(busy) / double(n) / 1e6, double(ex) / double(n) / 1e6,
                        (unsigned long long)hid, (unsigned long long)vn, tn ? double(tail) / double(tn) / 1e6 : 0.0,
                        double(busy - std::min(busy, ex)) / double(n) / 1e6, (unsigned long long)on, on ? double(ob) / double(on) / 1e6 : 0.0,
                        on ? double(oe) / double(on) / 1e6 : 0.0, ob ? 100.0 * double(oe) / double(ob) : 0.0, bins[0], bins[1], bins[2], bins[3],
                        bins[4], bins[5]);
        }
        if (vx_census_ && vxc_frames_) {
            static const char* const kName[kVxClasses] = {"-", "track", "instances", "lines", "sky", "blended track", "cars unblended",
                                                          "cars blended", "effects stage", "post-fog objects", "post-fog fx alpha",
                                                          "post-fog fx additive", "-", "HUD", "popcorn", "particles / smoke", "sparks", "flash"};
            const double fr = double(vxc_frames_);
            std::string line;
            char buf[160];
            for (int k = 1; k < kVxClasses; ++k) {
                if (!vxc_d_[k]) continue;
                std::snprintf(buf, sizeof buf, "%s%s %.1f d %.1f k idx", line.empty() ? "" : "; ", kName[k], double(vxc_d_[k]) / fr,
                              double(vxc_i_[k]) / fr / 1e3);
                line += buf;
            }
            static const char* const kForm[4] = {"deformed", "z0 (CARZ0)", "z0-able (CARZ0 off)", "undeformed"};
            std::string cars;
            for (int f = 0; f < 4; ++f) {
                const std::uint64_t n = vxc_car_n_[f][0] + vxc_car_n_[f][1];
                if (!n) continue;
                std::snprintf(buf, sizeof buf, "%s%s %.1f (%.1f k idx, venv %.1f, prog %.0f bytes)", cars.empty() ? "" : ", ", kForm[f], double(n) / fr,
                              double(vxc_car_i_[f][0] + vxc_car_i_[f][1]) / fr / 1e3, double(vxc_car_n_[f][1]) / fr,
                              double(vxc_car_b_[f][0] + vxc_car_b_[f][1]) / double(n));
                cars += buf;
            }
            std::printf("[b3gfx] GPU-VX vertex census (B3VITA_GPU_VCENSUS 1) %llu frames: %s | car parts a frame: %s\n", (unsigned long long)vxc_frames_,
                        line.c_str(), cars.empty() ? "none" : cars.c_str());
            std::memset(vxc_d_, 0, sizeof vxc_d_);
            std::memset(vxc_i_, 0, sizeof vxc_i_);
            std::memset(vxc_car_n_, 0, sizeof vxc_car_n_);
            std::memset(vxc_car_i_, 0, sizeof vxc_car_i_);
            std::memset(vxc_car_b_, 0, sizeof vxc_car_b_);
            vxc_frames_ = 0;
        }
        if (cz0_on_) {
            std::printf("[b3gfx] GPU-VX CARZ0 (B3VITA_GPU_CARZ0 1%s): %.1f car parts a frame drawn without the zone blend (%.1f k indices) of %.1f "
                        "with zones; scans %llu (%llu taken), kept %zu; checks %llu, bad %llu\n",
                        cz0_live() ? "" : ", not live", double(cz0_n_ - cz0_last_n_) / 300.0, double(cz0_idx_ - cz0_last_idx_) / 300.0 / 1e3,
                        double(cz0_zoned_ - cz0_last_zoned_) / 300.0, (unsigned long long)cz0_scans_, (unsigned long long)cz0_scans_yes_,
                        cz0_tab_.size(), (unsigned long long)cz0_checks_, (unsigned long long)cz0_bad_);
            cz0_last_n_ = cz0_n_;
            cz0_last_idx_ = cz0_idx_;
            cz0_last_zoned_ = cz0_zoned_;
        }
        if (msfp_mask_) {
            std::printf("[b3gfx] GPU-VX MSFLUSH_PHASE %u: %.2f phase flushes a frame (WP-A's MSFLUSH %u, state %d)\n", msfp_mask_,
                        double(msfp_n_ - msfp_last_) / 300.0, msf_n_, msf_state_);
            msfp_last_ = msfp_n_;
        }
        if (cg_vonly_) std::printf("[b3gfx] GPU-VX CRASHSPLIT_VONLY: %llu draws made vertex-only so far\n", (unsigned long long)cg_vonly_n_);
    }
