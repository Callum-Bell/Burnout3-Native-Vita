    // ==== The crash frame's GPU time by class at 960x544, and the effects' discard cut ====
    // (included in the GXM backend's class body; b3live::audio_scene::crash() is the player's crash flag)
    // (1) B3VITA_GPU_CRASHSPLIT=1 (timing only: a measured frame lacks one class): frame n leaves out class n % 14 (slot 0:
    //     the reference); each frame's GPU busy is added to its slot, apart for crash / driving and blurred frames. A class's
    //     cost = reference mean - slot mean. Classes: 1 track, 2 instances / props, 3 lines, 4 sky, 5 blended track, 6 car
    //     parts unblended, 7 car parts blended, 8 the effects stage, 9 post-fog objects, 10 post-fog alpha effects, 11
    //     post-fog additive effects, 12 the zoom blur, 13 the HUD.
    //   - B3VITA_GPU_CRASHSPLIT_FX=1: 14 popcorn, 15 particles / smoke / debris, 16 sparks, 17 the flash (b3live/fx_vb.h).
    //   - B3VITA_GPU_CRASHSPLIT_SET=<slot>,...: only the reference and these slots in turn.
    //   - B3VITA_GPU_CRASHSPLIT_INST=1 (via SET): class 2 in parts 18-21 (opaque / alpha-tested x instancable or not).
    // The tag: slot (0-21) | crash 0x20 | blurred 0x40.
    const bool cg_on_ = [] { const char* e = std::getenv("B3VITA_GPU_CRASHSPLIT"); return e && *e == '1'; }();
    const bool cg_fx_ = cg_on_ && b3live::fx_vb_on() && [] { const char* e = std::getenv("B3VITA_GPU_CRASHSPLIT_FX"); return e && *e == '1'; }();   // (fx_vb_on is also on for B3NATIVE_FX_HALFRES)
    const bool cg_inst_ = cg_on_ && [] { const char* e = std::getenv("B3VITA_GPU_CRASHSPLIT_INST"); return e && *e == '1'; }();
    // SET only: 22 the present's x present_scale blend, 23 the full-screen specular pass (wrong brightness: timing only);
    // 24 the whole frame vertex-only (b3gfx_gxm_gpuvx.inc); B3VITA_GPU_CRASHSPLIT_VONLY=1: a left-out class drawn vertex-only.
    static constexpr int kCgSlots = 25;
    const std::vector<int> cg_set_ = [this] {
        std::vector<int> v;
        if (const char* e = std::getenv("B3VITA_GPU_CRASHSPLIT_SET"))
            for (const char* q = e; *q;) {
                char* end = nullptr;
                const long w = std::strtol(q, &end, 10);
                if (end == q) break;
                if ((w > 0 && w < (cg_fx_ ? 18 : 14)) || (cg_inst_ && w >= 18 && w < 22) || w == 22 || w == 23 || w == 24) v.push_back(int(w));   // (22 / 23: the full-screen passes; 24: vertex-only)
                q = *end ? end + 1 : end;
            }
        return v;
    }();
    // B3VITA_GPU_CRASHSPLIT_GV=lo:hi[,lo:hi...] (with CRASHSPLIT 1; up to 4 windows of the game's VBlank count): only
    // driving frames inside a window are measured, each window with its own sums and line.
    static constexpr int kCgWin = 4;
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> cg_gv_ = [] {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> v;
        if (const char* e = std::getenv("B3VITA_GPU_CRASHSPLIT_GV"))
            for (const char* q = e; *q && int(v.size()) < kCgWin;) {
                char* end = nullptr;
                const unsigned long long lo = std::strtoull(q, &end, 10);
                if (end == q || *end != ':') break;
                const char* q2 = end + 1;
                const unsigned long long hi = std::strtoull(q2, &end, 10);
                if (end == q2) break;
                if (hi > lo) v.emplace_back(std::uint64_t(lo), std::uint64_t(hi));
                q = *end ? end + 1 : end;
            }
        return v;
    }();
    std::int8_t cg_win_ = -1;    // this frame's gv window (-1: none / CRASHSPLIT_GV unset)
    int cg_slot_ = 0;            // this frame's left-out class (0: none)
    std::int8_t cg_tag_ = -1;    // this frame's tag for its Pending: slot | crash 0x20 | blurred 0x40; -1 none
    struct CgAcc { std::atomic<std::uint64_t> ns{0}, n{0}; };
    CgAcc cg_acc_[2][2][kCgSlots];   // [crash][blurred][slot]
    CgAcc cg_acc_w_[kCgWin][kCgSlots];   // [gv window][slot] (driving frames only)
    std::atomic<std::uint32_t> cg_ref_hist_w_[kCgWin][64] = {};   // each window's reference, 1 ms bins
    static constexpr int kCgBins = 64;   // the reference's 1 ms bins (the last: 63 ms and more)
    std::atomic<std::uint32_t> cg_ref_hist_[2][kCgBins] = {};   // [crash][bin]
    std::uint64_t cg_seen_ = 0, cg_printed_n_ = 0;
    int cg_class(const DrawItem& it) const {
        if (it.overlay) return 13;
        if (cg_fx_ && it.vertices != kNone) {   // the effects' own buffers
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
    bool cg_skip_pass(int slot) const { return cg_slot_ == slot && live_pass_; }   // slot 22 / 23 (scene_pass)
    bool cg_skip(const DrawItem& it) {
        if (!(cg_slot_ > 0 && cg_slot_ != 12 && live_pass_)) return false;
        const int k = cg_class(it);
        if (k == cg_slot_) return true;
        return cg_slot_ >= 18 && k == 2 && cg_inst_part(it) == cg_slot_;   // a part of class 2
    }
    int cg_inst_part(const DrawItem& it) {   // class 2's part (18-21)
        return 18 + (item_discards(it) ? 2 : 0) + (b3gfx::batch::instance_candidate(it) ? 0 : 1);
    }
    // draw_frame, before the path's choice: this frame's slot; returns true when the zoom blur is left out this frame
    bool cg_frame(bool blur) {
        cg_slot_ = 0;
        cg_tag_ = -1;
        cg_win_ = -1;
        if (!cg_on_) return false;
        if (!cg_gv_.empty()) {   // only driving frames inside a gv window
            const std::uint64_t gv = b3vita_vblank();
            for (std::size_t w = 0; w < cg_gv_.size(); ++w)
                if (gv >= cg_gv_[w].first && gv < cg_gv_[w].second) { cg_win_ = std::int8_t(w); break; }
            if (cg_win_ < 0 || b3live::audio_scene::crash().load(std::memory_order_relaxed)) {
                cg_win_ = -1;
                cg_vx_slot();   // (slot 0: drawn whole; a frame out of slot 24 sets its clip mode again)
                return false;
            }
        }
        if (!cg_set_.empty()) {   // the reference and the listed slots in turn
            const std::uint64_t g = cg_seen_++;
            cg_slot_ = g % 2 == 0 ? 0 : cg_set_[(g / 2) % cg_set_.size()];
        } else {
            cg_slot_ = int(cg_seen_++ % std::uint64_t(cg_fx_ ? 18 : 14));
        }
        cg_vx_slot();   // slot 24's clip mode
        const bool crash = b3live::audio_scene::crash().load(std::memory_order_relaxed);
        if (cg_slot_ == 12 && !blur) {   // (no blur to leave out: drawn whole, not counted: the reference keeps its blur share)
            cg_slot_ = 0;
            return false;
        }
        cg_tag_ = std::int8_t(cg_slot_ | (crash ? 0x20 : 0) | (blur ? 0x40 : 0));
        return cg_slot_ == 12;
    }
    void cg_add(std::int8_t tag, std::int8_t win, std::uint64_t busy) {   // the GPU watcher: the frame's busy time (win: the gv window)
        if (tag < 0) return;
        const int slot = tag & 31;
        if (slot >= kCgSlots) return;
        if (win >= 0 && win < kCgWin && !(tag & 0x20)) {
            CgAcc& w = cg_acc_w_[win][slot];
            w.ns.fetch_add(busy, std::memory_order_relaxed);
            w.n.fetch_add(1, std::memory_order_relaxed);
            if (slot == 0) cg_ref_hist_w_[win][std::min<std::uint64_t>(busy / 1000000u, 63)].fetch_add(1, std::memory_order_relaxed);
        }
        CgAcc& a = cg_acc_[(tag >> 5) & 1][(tag >> 6) & 1][slot];
        a.ns.fetch_add(busy, std::memory_order_relaxed);
        a.n.fetch_add(1, std::memory_order_relaxed);
        if (slot == 0) cg_ref_hist_[(tag >> 5) & 1][std::min<std::uint64_t>(busy / 1000000u, kCgBins - 1)].fetch_add(1, std::memory_order_relaxed);
    }
    void cg_line() {
        if (!cg_on_) return;
        static const char* const kName[kCgSlots] = {"ref", "track", "instances", "lines", "sky", "blended track", "cars unblended",
                                                    "cars blended", "effects stage", "post-fog objects", "post-fog fx alpha",
                                                    "post-fog fx additive", "zoom blur", "HUD", "popcorn", "particles / smoke",
                                                    "sparks", "flash", "inst opaque instancable", "inst opaque single",
                                                    "inst alpha-tested instancable", "inst alpha-tested single", "present x k", "specular pass",
                                                    "all vertex-only"};
        for (int c = 0; c < 2; ++c) {
            std::uint64_t ns[kCgSlots] = {}, n[kCgSlots] = {}, tot = 0;
            for (int s = 0; s < kCgSlots; ++s)
                for (int b = 0; b < 2; ++b) {
                    if (s == 12 && b == 0) continue;
                    ns[s] += cg_acc_[c][b][s].ns.load(std::memory_order_relaxed);
                    n[s] += cg_acc_[c][b][s].n.load(std::memory_order_relaxed);
                }
            for (int s = 0; s < kCgSlots; ++s) tot += n[s];
            if (!n[0]) continue;
            const double ref = double(ns[0]) / double(n[0]) / 1e6;
            std::string line;
            char buf[192];
            {   // the reference's median / p95 (1 ms bins: the bin's upper edge)
                std::uint64_t hn = 0, acc = 0;
                for (int b = 0; b < kCgBins; ++b) hn += cg_ref_hist_[c][b].load(std::memory_order_relaxed);
                int p50 = -1, p95 = -1;
                for (int b = 0; b < kCgBins && hn; ++b) {
                    acc += cg_ref_hist_[c][b].load(std::memory_order_relaxed);
                    if (p50 < 0 && acc * 2 >= hn) p50 = b + 1;
                    if (p95 < 0 && acc * 100 >= hn * 95) p95 = b + 1;
                }
                std::snprintf(buf, sizeof buf, "ref %.2f ms (%llu; p50 <= %d, p95 <= %d ms)", ref, (unsigned long long)n[0], p50, p95);
            }
            line += buf;
            for (int s = 1; s < kCgSlots; ++s) {
                if (s == 12) continue;
                if (s >= 14 && s < 18 && !cg_fx_) continue;
                if (s >= 18 && s < 22 && !cg_inst_) continue;
                if (s >= 22 && !n[s]) continue;               // only through the SET
                if (!cg_set_.empty() && !n[s]) continue;   // (not in B3VITA_GPU_CRASHSPLIT_SET)
                if (n[s]) std::snprintf(buf, sizeof buf, "; %s %+.2f (%llu)", kName[s], double(ns[s]) / double(n[s]) / 1e6 - ref, (unsigned long long)n[s]);
                else std::snprintf(buf, sizeof buf, "; %s -", kName[s]);
                line += buf;
            }
            // the blur: blurred reference frames against blurred frames drawn without it
            const std::uint64_t rn = cg_acc_[c][1][0].n.load(), bn = cg_acc_[c][1][12].n.load();
            if (rn && bn) {
                const double rb = double(cg_acc_[c][1][0].ns.load()) / double(rn) / 1e6;
                std::snprintf(buf, sizeof buf, " | blurred frames: ref %.2f ms (%llu), without the blur %+.2f (%llu)", rb, (unsigned long long)rn,
                              double(cg_acc_[c][1][12].ns.load()) / double(bn) / 1e6 - rb, (unsigned long long)bn);
                line += buf;
            }
            std::printf("[b3gfx] CRASH-GPU class split (B3VITA_GPU_CRASHSPLIT 1%s%s%s%s, cumulative; ms a frame against the reference, "
                        "negative = the class's cost%s) %s frames %llu: %s\n", cg_fx_ ? ", FX 1" : "", cg_inst_ ? ", INST 1" : "", cg_set_.empty() ? "" : ", SET", cg_vonly_ ? ", VONLY 1" : "",
                        cg_vonly_ ? "; VONLY: the class drawn vertex-only, so its tiling + fragment cost" : "",
                        c ? "crash" : "driving", (unsigned long long)tot, line.c_str());
        }
        for (std::size_t w = 0; w < cg_gv_.size(); ++w) {   // one line per gv window (driving frames)
            std::uint64_t ns[kCgSlots] = {}, n[kCgSlots] = {}, tot = 0;
            for (int s = 0; s < kCgSlots; ++s) {
                ns[s] = cg_acc_w_[w][s].ns.load(std::memory_order_relaxed);
                n[s] = cg_acc_w_[w][s].n.load(std::memory_order_relaxed);
                tot += n[s];
            }
            if (!n[0]) continue;
            const double ref = double(ns[0]) / double(n[0]) / 1e6;
            std::uint64_t hn = 0, acc = 0;
            for (int b = 0; b < 64; ++b) hn += cg_ref_hist_w_[w][b].load(std::memory_order_relaxed);
            int p50 = -1, p95 = -1;
            for (int b = 0; b < 64 && hn; ++b) {
                acc += cg_ref_hist_w_[w][b].load(std::memory_order_relaxed);
                if (p50 < 0 && acc * 2 >= hn) p50 = b + 1;
                if (p95 < 0 && acc * 100 >= hn * 95) p95 = b + 1;
            }
            std::string line;
            char buf[192];
            std::snprintf(buf, sizeof buf, "ref %.2f ms (%llu; p50 <= %d, p95 <= %d ms)", ref, (unsigned long long)n[0], p50, p95);
            line += buf;
            for (int s = 1; s < kCgSlots; ++s) {
                if (s == 12 || !n[s]) continue;
                std::snprintf(buf, sizeof buf, "; %s %+.2f (%llu)", kName[s], double(ns[s]) / double(n[s]) / 1e6 - ref, (unsigned long long)n[s]);
                line += buf;
            }
            std::printf("[b3gfx] CRASH-GPU gv window %zu (%llu:%llu; B3VITA_GPU_CRASHSPLIT_GV, cumulative; ms a frame against the reference, "
                        "negative = the class's cost) driving frames %llu: %s\n", w, (unsigned long long)cg_gv_[w].first,
                        (unsigned long long)cg_gv_[w].second, (unsigned long long)tot, line.c_str());
        }
    }

    // (2) B3VITA_GPU_FXNODISC=1 (exact): an effect draw whose alpha test fails only where alpha is 0 draws without the discard:
    //     such a fragment's output alpha is 0 and the effect blends leave the pixel as it was. B3VITA_GPU_FXNODISC_VERIFY=<n>:
    //     the first such frame and every n-th compared both ways; a difference turns it off.
    const bool fxnd_on_ = [] { const char* e = std::getenv("B3VITA_GPU_FXNODISC"); return e && *e == '1'; }();
    int fxnd_verify_ = [] { const char* e = std::getenv("B3VITA_GPU_FXNODISC_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    bool fxnd_live_ = true, fxnd_force_off_ = false;
    std::uint64_t fxnd_n_ = 0, fxnd_tested_ = 0, fxnd_seen_ = 0, fxnd_checks_ = 0, fxnd_bad_ = 0;
    // draw_item's alpha test choice: this draw's discard may go (model: mesh_f's; test: its TEST_1)
    bool fxnd_ok(const DrawItem& it, int model, unsigned test) {
        if (!it.effect || it.overlay || model != 1) return false;
        ++fxnd_tested_;
        if (!fxnd_on_ || !fxnd_live_ || fxnd_force_off_) return false;
        if (it.blend_fix >= 0.0f || it.track_type != 0 || it.instance[3] >= 0.0f || effect_mode(it.gs_alpha) == 2) return false;
        if (((test >> 12) & 3u) != 0) return false;   // AFAIL not KEEP (the variants' test applies only then)
        const unsigned atst = (test >> 1) & 7u, aref = (test >> 4) & 0xFFu;
        const bool zero_only = (atst == 5 && aref <= 1) || (atst == 6 && aref == 0) || (atst == 7 && aref == 0);
        if (!zero_only) return false;
        ++fxnd_n_;
        return true;
    }
    // draw_frame, before the live scenes (as inst_verify)
    void fxnd_frame(const FrameParams& fp, const Items& items) {
        if (!fxnd_on_ || !fxnd_live_ || fxnd_verify_ <= 0 || !variants_) return;
        bool any = false;
        for (const DrawItem& it : items) {
            if (!it.effect || it.overlay) continue;
            const unsigned t = it.gs_test, atst = (t >> 1) & 7u, aref = (t >> 4) & 0xFFu;
            if ((t & 1u) && ((t >> 12) & 3u) == 0 && ((atst == 5 && aref <= 1) || ((atst == 6 || atst == 7) && aref == 0))) { any = true; break; }
        }
        if (!any) return;
        const bool crash = b3live::audio_scene::crash().load(std::memory_order_relaxed);
        if (fxnd_checks_ == 0 && !crash && fxnd_seen_ < 600) { ++fxnd_seen_; return; }   // (the first check on a crash frame if one comes soon)
        if (fxnd_checks_ > 0 && ++fxnd_seen_ % std::uint64_t(fxnd_verify_) != 0) return;
        std::vector<std::uint8_t> s0, s1;
        fxnd_force_off_ = true;
        const bool a = draw_offscreen(kW, kH, fp, items, s0);
        fxnd_force_off_ = false;
        const std::uint64_t n0 = fxnd_n_;
        const bool b = draw_offscreen(kW, kH, fp, items, s1);
        const std::uint64_t used = fxnd_n_ - n0;
        fxnd_n_ = n0;
        std::size_t differ = 0;
        int mx = 0;
        for (std::size_t i = 0; a && b && i < s0.size() && i < s1.size(); ++i)
            if (s0[i] != s1[i]) {
                ++differ;
                mx = std::max(mx, std::abs(int(s0[i]) - int(s1[i])));
            }
        const bool ok = a && b && s0.size() == s1.size();
        ++fxnd_checks_;
        if (ok && differ) {
            ++fxnd_bad_;
            fxnd_live_ = false;
        }
        std::printf("[b3gfx] CRASH-GPU FXNODISC check (B3VITA_GPU_FXNODISC_VERIFY %d) frame %llu (%s): %llu draws without their discard: %s "
                    "(%zu bytes differ, max %d)%s\n",
                    fxnd_verify_, (unsigned long long)frames_, crash ? "a crash frame" : "a driving frame", (unsigned long long)used,
                    !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ, mx, fxnd_live_ ? "" : ": FXNODISC off");
        std::fflush(stdout);
    }
    std::uint64_t fxnd_last_n_ = 0, fxnd_last_t_ = 0;
    void fxnd_line() {
        if (!fxnd_on_ && !cg_on_) return;
        std::printf("[b3gfx] CRASH-GPU FXNODISC (B3VITA_GPU_FXNODISC %d%s): %.1f effect draws a frame without their discard (of %.1f effect "
                    "draws with a test); checks %llu, %llu differed\n",
                    fxnd_on_ ? 1 : 0, fxnd_live_ ? "" : ", off after a check", double(fxnd_n_ - fxnd_last_n_) / 300.0,
                    double(fxnd_tested_ - fxnd_last_t_) / 300.0, (unsigned long long)fxnd_checks_, (unsigned long long)fxnd_bad_);
        fxnd_last_n_ = fxnd_n_;
        fxnd_last_t_ = fxnd_tested_;
    }

    // (3) B3VITA_FX_TRIM_VERIFY=<n> (with B3VITA_FX_TRIM=1; b3replay sparks.h): a frame with a verify build's particle draws
    //     (each trimmed draw followed by its untrimmed twin) is drawn offscreen both ways and compared; a difference sets
    //     b3live::g_fx_trim_dead (no more trimming this run). The live frame is drawn as listed.
    std::uint64_t fxt_checks_ = 0, fxt_bad_ = 0;
    void fxtrim_frame(const FrameParams& fp, const Items& items) {
        if (b3live::fx_trim_verify_every() <= 0 || fp.reproj.kind == 2 || b3live::g_fx_trim_dead.load(std::memory_order_relaxed)) return;
        std::size_t n = 0;
        items.each([&n](std::size_t, const DrawItem& it) { n += it.fx_alt ? 1 : 0; });
        if (!n) return;
        std::vector<DrawItem> twin = items.joined();
        for (DrawItem& it : twin)
            if (it.fx_alt) it.first_index += it.index_count;
        std::vector<std::uint8_t> s0, s1;
        const bool a = draw_offscreen(kW, kH, fp, items, s1);   // as listed: trimmed
        const bool b = draw_offscreen(kW, kH, fp, twin, s0);    // the untrimmed twins
        std::size_t differ = 0;
        int mx = 0;
        const bool ok = a && b && s0.size() == s1.size();
        for (std::size_t i = 0; ok && i < s0.size(); ++i)
            if (s0[i] != s1[i]) {
                ++differ;
                mx = std::max(mx, std::abs(int(s0[i]) - int(s1[i])));
            }
        ++fxt_checks_;
        if (ok && differ) {
            ++fxt_bad_;
            b3live::g_fx_trim_dead.store(true, std::memory_order_relaxed);
        }
        const bool crash = b3live::audio_scene::crash().load(std::memory_order_relaxed);
        std::printf("[b3gfx] RACE-60 FX-TRIM check (B3VITA_FX_TRIM_VERIFY %d) frame %llu (%s): %zu trimmed draws: %s (%zu bytes differ, max %d); "
                    "checks %llu, bad %llu%s\n",
                    b3live::fx_trim_verify_every(), (unsigned long long)frames_, crash ? "a crash frame" : "a driving frame", n,
                    !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ, mx, (unsigned long long)fxt_checks_,
                    (unsigned long long)fxt_bad_, b3live::g_fx_trim_dead.load() ? ": FX_TRIM off" : "");
        std::fflush(stdout);
    }
