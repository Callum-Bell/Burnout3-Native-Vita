    // ==== The recording's exact cuts (B3VITA_GXM_REC_DEDUP=1, default 0) ====
    // (included in the GXM backend's class body; hooks: cs_key, item_discards, draw_item's alpha test choice, scene_pass's
    // phase loop, draw_frame_items (rd_verify), the 300-frame lines (rd_line))
    // B3VITA_GXM_REC_DEDUP_PARTS=<mask> (default 7):
    //   1 CARSEL key: car_select's memo keys a part by the three tests car_select_fresh makes of its FIX and fade (not their
    //     raw bits; tagged by flags bit 21), so a fading car's parts hit the memo. Covered by B3VITA_GXM_CARSEL_CHECK.
    //   2 ALATE: phase 1's walk keeps each draw's atest_passes result (with its inputs) for the scene; draw_item's choice for
    //     the same item and inputs takes it (atest_passes' tables only grow within a frame).
    //   4 PF: the phase walks prefetch the item two on and the next CarParams (a hint).
    // Exact. B3VITA_GXM_REC_DEDUP_VERIFY=<n>: every n-th frame drawn offscreen with the cuts off and on and compared; a
    // difference turns them off.
    const bool rd_on_ = [] { const char* e = std::getenv("B3VITA_GXM_REC_DEDUP"); return e && *e == '1'; }();
    const int rd_parts_ = [] { const char* e = std::getenv("B3VITA_GXM_REC_DEDUP_PARTS"); return e && *e ? std::clamp(std::atoi(e), 0, 7) : 7; }();
    const int rd_verify_ = [] { const char* e = std::getenv("B3VITA_GXM_REC_DEDUP_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    bool rd_force_off_ = false;   // the check's reference pass
    bool rd_dead_ = false;        // a check differed: off for the run
    bool rd_live(int part) const { return rd_on_ && (rd_parts_ & part) && !rd_force_off_ && !rd_dead_ && fast_; }
    mutable std::uint64_t rd_cs_n_ = 0;   // (cs_key is const)
    std::uint64_t rd_at_rec_ = 0, rd_at_hit_ = 0, rd_at_miss_ = 0, rd_checks_ = 0, rd_bad_ = 0;

    // (1) cs_key: the part's FIX / fade as car_select_fresh's tests; false: the raw bits
    bool rd_cs_key(const CarParams& c, std::uint32_t& flags, std::uint32_t& fix, std::uint32_t& fade) const {
        if (!rd_live(1)) return false;
        flags |= 1u << 21;
        fix = (c.fix == 128.0f ? 1u : 0u) | (c.fix / 128.0f < 0.99f ? 2u : 0u);
        fade = c.fade == 1.0f ? 1u : 0u;
        ++rd_cs_n_;
        return true;
    }

    // (2) ALATE: atest_passes' answers kept for phase 1's scope (an entry is valid in the scope that wrote it: rd_gen_)
    struct RdAt {
        const DrawItem* it = nullptr;
        const Tex* tx = nullptr;
        std::uint32_t gen = 0, test = 0, t3 = 0, p0 = 0;
        int model = 0;
        bool textured = false, pass = false, box = false;
    };
    static constexpr unsigned kRdSlots = 256;
    std::vector<RdAt> rd_at_;   // (made at the first scope with the cut on)
    std::uint32_t rd_gen_ = 0;
    bool rd_scope_ = false;
    static unsigned rd_slot(const DrawItem* p) { return unsigned((reinterpret_cast<std::uintptr_t>(p) / sizeof(DrawItem)) % kRdSlots); }
    // scene_pass: phase 1's walk starts (ALATE on); the scope ends at the next phase's q_flush (rd_scope_end)
    void rd_scope_begin() {
        if (!rd_on_) return;
        rd_scope_ = rd_live(2);
        if (!rd_scope_) return;
        if (rd_at_.empty()) rd_at_.resize(kRdSlots);
        if (++rd_gen_ == 0) ++rd_gen_;
    }
    void rd_scope_end() { rd_scope_ = false; }
    // item_discards inside the scope: atest_passes, its answer kept
    bool rd_atest_rec(const DrawItem& it, int model, unsigned test, bool textured, const Tex& tx, const float tint[4], const float params[4]) {
        const bool box0 = last_box_;
        last_box_ = false;
        const bool pass = atest_passes(it, model, test, textured, tx, tint, params);
        RdAt& e = rd_at_[rd_slot(&it)];
        e.it = &it;
        e.tx = &tx;
        e.gen = rd_gen_;
        e.test = test;
        std::memcpy(&e.t3, &tint[3], 4);
        std::memcpy(&e.p0, &params[0], 4);
        e.model = model;
        e.textured = textured;
        e.pass = pass;
        e.box = last_box_;
        last_box_ = box0;
        ++rd_at_rec_;
        return pass;
    }
    // draw_item's alpha-test choice: the kept answer for the same item and inputs, else atest_passes
    bool rd_atest(const DrawItem& it, int model, unsigned test, bool textured, const Tex& tx, const float tint[4], const float params[4]) {
        if (rd_scope_) {
            const RdAt& e = rd_at_[rd_slot(&it)];
            std::uint32_t t3, p0;
            std::memcpy(&t3, &tint[3], 4);
            std::memcpy(&p0, &params[0], 4);
            if (e.it == &it && e.gen == rd_gen_ && e.tx == &tx && e.test == test && e.t3 == t3 && e.p0 == p0 && e.model == model &&
                e.textured == textured) {
                ++rd_at_hit_;
                if (e.box) last_box_ = true;   // (atest_passes' UV-box flag, as the call would have set it)
                return e.pass;
            }
            ++rd_at_miss_;
        }
        return atest_passes(it, model, test, textured, tx, tint, params);
    }

    // (4) the phase walks: the item two on (walk order) and the next item's CarParams prefetched; `at` is the walk's element
    void rd_pf(const Items& items, const std::vector<std::uint32_t>& b, const std::uint32_t& at) {
        if (!rd_on_ || !(rd_parts_ & 4) || rd_dead_) return;
        WalkScope ws(this, kDspWPf);
        const std::size_t k = std::size_t(&at - b.data());
        if (k + 2 < b.size()) {
            const char* p = reinterpret_cast<const char*>(&items[b[k + 2]]);
            for (std::size_t o = 0; o < sizeof(DrawItem); o += 32) __builtin_prefetch(p + o);
        }
        if (k + 1 < b.size()) {
            const DrawItem& n = items[b[k + 1]];
            if (n.shading == Shading::kCar && n.car_) {
                const char* c = reinterpret_cast<const char*>(n.car_.get());
                for (std::size_t o = 0; o < 256; o += 32) __builtin_prefetch(c + o);
                // its zone matrices too (car_put_v / uni_car_v copy 512 bytes of them for a deformed part) when the
                // part drawn now has zones (a vehicle's parts come together); the rest of what it reads
                if (hvpf_) {
                    const DrawItem& cur = items[at];
                    if (cur.shading == Shading::kCar && cur.car_ && cur.car_->zones > 0)
                        for (std::size_t o = offsetof(CarParams, zone); o < offsetof(CarParams, zone) + sizeof(CarParams::zone); o += 32)
                            __builtin_prefetch(c + o);
                }
            }
            if (hvpf_) hvpf_item(n);
        }
    }
    // ---- The next draw's device records prefetched (B3VITA_GXM_HV_PF, default 0) ----
    // draw_item / draw_car read each draw's Tex and Buf records, scattered (a cold line each is ~1-3 us a draw). 1: with the
    // walk prefetch (PARTS bit 4), the next draw's Tex lines, Buf entries and a deformed part's next zone matrices are
    // prefetched (PLD: never faults). Exact.
    const bool hvpf_ = [] { const char* e = std::getenv("B3VITA_GXM_HV_PF"); return e && *e == '1'; }();
    std::uint64_t hvpf_n_ = 0, hvpf_last_ = 0;
    void hvpf_item(const DrawItem& n) {
        ++hvpf_n_;
        if (n.texture < textures_.size()) {   // (addresses only: nothing of the entry is read here)
            const Tex& x = textures_[n.texture];
            __builtin_prefetch(&x);                                                 // the descriptor (t), mem, w / h
            __builtin_prefetch(&x.var_made);                                        // var_made, amin, pre_ver, car_var
            __builtin_prefetch(reinterpret_cast<const char*>(&x.car_var) + 16);     // car_made, car_varn
        }
        if (n.vertices < buffers_.size()) __builtin_prefetch(&buffers_[n.vertices]);
        if (n.indices < buffers_.size()) __builtin_prefetch(&buffers_[n.indices]);
    }
    void hvpf_line() {
        if (!hvpf_) return;
        std::printf("[b3gfx] HV-REC M2 prefetch (B3VITA_GXM_HV_PF 1) a frame: %.1f draws' records prefetched (their Tex / Buf lines; deformed parts' "
                    "next zone matrices)\n",
                    double(hvpf_n_ - hvpf_last_) / 300.0);
        hvpf_last_ = hvpf_n_;
    }

    // draw_frame_items, before the live scenes: the check (both ways offscreen)
    void rd_verify(const FrameParams& fp, const Items& items) {
        if (!rd_on_ || rd_dead_ || rd_verify_ <= 0 || !fast_ || fp.reproj.kind == 2) return;
        if (frames_ % std::uint64_t(rd_verify_) != 0) return;
        const std::uint64_t keep[4] = {rd_cs_n_, rd_at_rec_, rd_at_hit_, rd_at_miss_};
        std::vector<std::uint8_t> s0, s1;
        rd_force_off_ = true;
        ++cs_epoch_;   // (the car memo's entries made under the other key form are not looked up)
        const bool a = draw_offscreen(kW, kH, fp, items, s0);
        rd_force_off_ = false;
        ++cs_epoch_;
        const std::uint64_t h0 = rd_at_hit_, k0 = rd_cs_n_;
        const bool b = draw_offscreen(kW, kH, fp, items, s1);
        const std::uint64_t reused = rd_at_hit_ - h0, keyed = rd_cs_n_ - k0;
        rd_cs_n_ = keep[0];
        rd_at_rec_ = keep[1];
        rd_at_hit_ = keep[2];
        rd_at_miss_ = keep[3];
        std::size_t differ = 0;
        int mx = 0;
        const bool ok = a && b && s0.size() == s1.size();
        for (std::size_t i = 0; ok && i < s0.size(); ++i)
            if (s0[i] != s1[i]) {
                ++differ;
                mx = std::max(mx, std::abs(int(s0[i]) - int(s1[i])));
            }
        ++rd_checks_;
        if (ok && differ) {
            ++rd_bad_;
            rd_dead_ = true;
            ++cs_epoch_;
        }
        const bool crash = b3live::audio_scene::crash().load(std::memory_order_relaxed);
        std::printf("[b3gfx] RACE-60 REC-DEDUP check (B3VITA_GXM_REC_DEDUP_VERIFY %d) frame %llu (%s): %llu alpha-test results reused, %llu car "
                    "choices keyed by their tests: %s (%zu bytes differ, max %d); checks %llu, bad %llu%s\n",
                    rd_verify_, (unsigned long long)frames_, crash ? "a crash frame" : "a driving frame", (unsigned long long)reused,
                    (unsigned long long)keyed, !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ, mx, (unsigned long long)rd_checks_,
                    (unsigned long long)rd_bad_, rd_dead_ ? ": REC_DEDUP off" : "");
        std::fflush(stdout);
    }
    std::uint64_t rd_last_[4] = {};
    void rd_line() {
        if (!rd_on_) return;
        const double n = 300.0;
        const std::uint64_t now[4] = {rd_cs_n_, rd_at_rec_, rd_at_hit_, rd_at_miss_};
        std::printf("[b3gfx] RACE-60 REC-DEDUP (B3VITA_GXM_REC_DEDUP 1, parts %d%s) a frame: %.1f car choices keyed by their tests; %.1f "
                    "alpha-test results kept, %.1f reused, %.1f chosen afresh in the scope; checks %llu, bad %llu\n",
                    rd_parts_, rd_dead_ ? ", off after a check" : "", double(now[0] - rd_last_[0]) / n, double(now[1] - rd_last_[1]) / n,
                    double(now[2] - rd_last_[2]) / n, double(now[3] - rd_last_[3]) / n, (unsigned long long)rd_checks_,
                    (unsigned long long)rd_bad_);
        for (int i = 0; i < 4; ++i) rd_last_[i] = now[i];
    }
