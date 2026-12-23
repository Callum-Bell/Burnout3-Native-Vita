    // ==== The long-frame line (B3VITA_LONGFRAME=<n>, default 0: off; timing only) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: draw_frame_items (lf_now stamps, lf_frame at its end), the resource
    // calls (LfRes), db_fence (lf_dyn_*), flip_drain (lf_scan).
    // Every draw_frame leaves a record keyed by its frame number: the device's idle time before it, its own parts (queued
    // uploads, GPU fences, checks and self-tests, adopt_compiled, the scenes, stats / logs / shots, the display queue's
    // AddEntry) and, over the window, resource calls outside draw_frame, dynamic-buffer fence waits, the loop's passes
    // (b3live/longframe.h) and the game's VBlanks advanced. A flip n or more VBlanks after the previous one prints its
    // record with q -> f and the largest part as its cause ("[b3gfx] LONG-1 frame F ..."; also "long ..." in the flip log).
    // Every 25 long frames a causes tally. Lines capped at 2500.
    // B3VITA_LONGFRAME_SPLIT=1: each record also takes the loop's phases over its window (b3live/longframe.h g_loop_phases,
    // a ring allocated once), printed as "[b3gfx] LONG-1 split frame F ..." under the LONG-1 line. The phases nest: read
    // side by side, not added.
    const int lf_min_ = [] { const char* e = std::getenv("B3VITA_LONGFRAME"); return e && *e ? std::clamp(std::atoi(e), 0, 1000) : 0; }();
    // B3VITA_LONG_QF_BASE=<ms>: the "GPU / display" part charged as max(0, q->f - base) + display queue instead of q->f less
    // one VBlank (an on-time frame flips ~23.5 ms after its queue, so that over-billed GPU); base 24 (kOnTimeQf)
    const std::uint64_t lf_qf_base_ = [] { const char* e = std::getenv("B3VITA_LONG_QF_BASE"); return e && *e ? std::uint64_t(std::clamp(std::atoi(e), 0, 1000)) * 1000000ull : 0ull; }();
    struct LfRec {
        std::uint64_t frame = 0, end = 0, gap = 0, up = 0, fence = 0, chk = 0, adopt = 0, scenes = 0, stats = 0, dq = 0;
        std::uint64_t res_ns = 0, res_n = 0, dyn_ns = 0, dyn_n = 0, gv = 0, dgv = 0;
        std::uint64_t lp_n = 0, lp_own = 0, lp_df = 0, lp_prep = 0, lp_car = 0;
    };
    static constexpr unsigned kLfRing = 128;
    LfRec lf_ring_[kLfRing];
    std::uint64_t lf_end_ = 0, lf_gv_ = 0, lf_res0_[2] = {}, lf_dyn0_[2] = {}, lf_lp0_[5] = {};
    std::uint64_t lf_dyn_ns_ = 0, lf_dyn_n_ = 0;   // (db_fence's waits since the start)
    std::atomic<std::uint64_t> lf_res_[2] = {};    // (resource calls since the start: ns, count)
    unsigned lf_tail_ = 0;
    bool lf_tail_set_ = false;
    std::uint64_t lf_long_ = 0, lf_lines_ = 0, lf_by_n_[9] = {}, lf_by_vb_[9] = {}, lf_last_flip_ns_ = 0;
    std::uint64_t lf_now() const { return lf_min_ ? now_ns() : 0; }
    // the split's ring (frame number, the phases' change over the window), the totals at the last record
    const bool lf_split_ = b3live::longframe_split_on();
    struct LfSplit {
        std::uint64_t frame = 0;
        std::uint64_t ph[b3live::kLpCount] = {};
        bool crash = false;   // the player's crash flag at the record (b3live::audio_scene::crash())
        std::uint64_t pass = 0;   // the newest LoopPassRec at the record (seq * 2 + kind; 0: none)
    };
    std::vector<LfSplit> lf_split_ring_;
    std::uint64_t lf_ph0_[b3live::kLpCount] = {};
    // a resource call's time (the outermost one: create_texture's own upq_run inside it not twice; the device's resource
    // calls are made from one thread at a time, as its other state)
    int lf_res_depth_ = 0;
    struct LfRes {
        GxmDevice* d = nullptr;
        std::uint64_t t0 = 0;
        explicit LfRes(GxmDevice* dev) {
            if (!dev->lf_min_) return;
            d = dev;
            if (d->lf_res_depth_++ == 0) t0 = now_ns();
        }
        ~LfRes() {
            if (!d) return;
            if (--d->lf_res_depth_ == 0) {
                d->lf_res_[0].fetch_add(now_ns() - t0, std::memory_order_relaxed);
                d->lf_res_[1].fetch_add(1, std::memory_order_relaxed);
            }
        }
        LfRes(const LfRes&) = delete;
        LfRes& operator=(const LfRes&) = delete;
    };
    // draw_frame_items' end: t_in its entry, t_a after the queued uploads, t_b after the fences, t0 the scenes' start
    // (after the checks), adopt the adopt_compiled time, gs a GPU_TIME sample's drain, e2 the scenes' end, t1 / t2
    // around the display queue's AddEntry; frames_ is the number this frame's flip carries
    void lf_frame(std::uint64_t t_in, std::uint64_t t_a, std::uint64_t t_b, std::uint64_t t0, std::uint64_t adopt, std::uint64_t gs,
                  std::uint64_t e2, std::uint64_t t1, std::uint64_t t2) {
        if (!lf_min_) return;
        LfRec r;
        r.frame = frames_;
        r.end = t2;
        r.gap = lf_end_ && t_in > lf_end_ ? t_in - lf_end_ : 0;
        r.up = t_a - t_in;
        r.fence = t_b - t_a;
        r.chk = t0 - t_b;
        r.adopt = adopt;
        const std::uint64_t sc = e2 - t0;
        r.scenes = sc > adopt + gs ? sc - adopt - gs : 0;
        r.stats = t1 - e2;
        r.dq = t2 - t1;
        const std::uint64_t res[2] = {lf_res_[0].load(std::memory_order_relaxed), lf_res_[1].load(std::memory_order_relaxed)};
        r.res_ns = res[0] - lf_res0_[0];
        r.res_n = res[1] - lf_res0_[1];
        r.res_ns = r.res_ns > r.up ? r.res_ns - r.up : 0;   // (the queued uploads' calls are in `up` already)
        lf_res0_[0] = res[0];
        lf_res0_[1] = res[1];
        r.dyn_ns = lf_dyn_ns_ - lf_dyn0_[0];
        r.dyn_n = lf_dyn_n_ - lf_dyn0_[1];
        lf_dyn0_[0] = lf_dyn_ns_;
        lf_dyn0_[1] = lf_dyn_n_;
        const auto& c = b3live::g_loop_clock;
        const std::uint64_t lp[5] = {c.passes.load(std::memory_order_relaxed), c.own_ns.load(std::memory_order_relaxed),
                                     c.df_ns.load(std::memory_order_relaxed), c.prep_ns.load(std::memory_order_relaxed),
                                     c.car_ns.load(std::memory_order_relaxed)};
        r.lp_n = lp[0] - lf_lp0_[0];
        r.lp_own = lp[1] - lf_lp0_[1];
        r.lp_df = lp[2] - lf_lp0_[2];
        r.lp_prep = lp[3] - lf_lp0_[3];
        r.lp_car = lp[4] - lf_lp0_[4];
        for (int i = 0; i < 5; ++i) lf_lp0_[i] = lp[i];
        r.gv = (std::uint64_t)b3vita_vblank();
        r.dgv = lf_gv_ && r.gv >= lf_gv_ ? r.gv - lf_gv_ : 0;
        lf_gv_ = r.gv;
        lf_end_ = t2;
        lf_ring_[r.frame % kLfRing] = r;
        if (lf_split_) {   // the loop's phases over the same window
            if (lf_split_ring_.empty()) lf_split_ring_.resize(kLfRing);   // (once: no growth after)
            LfSplit& sp = lf_split_ring_[r.frame % kLfRing];
            sp.frame = r.frame;
            sp.crash = b3live::audio_scene::crash().load(std::memory_order_relaxed);
            sp.pass = b3live::g_loop_pass_last.load(std::memory_order_acquire);
            for (int k = 0; k < b3live::kLpCount; ++k) {
                const std::uint64_t v = b3live::g_loop_phases.v[k].load(std::memory_order_relaxed);
                sp.ph[k] = v - lf_ph0_[k];
                lf_ph0_[k] = v;
            }
        }
    }
    // flip_drain: the display thread's flips since the last look, each long one with its frame's record
    void lf_scan() {
        if (!lf_min_) return;
        const unsigned head = g_flip_head.load(std::memory_order_acquire);
        if (!lf_tail_set_ || head - lf_tail_ > kFlipRing) {
            lf_tail_ = head > kFlipRing ? head - kFlipRing : 0;
            lf_tail_set_ = true;
        }
        for (; lf_tail_ != head; ++lf_tail_) {
            const FlipRec fr = g_flip_ring[lf_tail_ % kFlipRing];
            const std::uint64_t prev = lf_last_flip_ns_;
            lf_last_flip_ns_ = fr.flip_ns;
            if (fr.interval < unsigned(lf_min_)) continue;
            lf_long(fr, prev);
        }
    }
    // The split line's tail: the newest pass record at the window's end, then each race pass's own record
    // (b3live/longframe.h LoopPassRec) over the long flip's window as B3VITA_LONGFLIP takes it:
    //   "; pass S tick|mid; passes by seq (newest first: ...): S T a/b/c/d/e/f g/h/.../p q/r/s/t/u/v w, ..."
    // The seqs are the long-flip line's: vita/tools/late_classify.py joins the two by seq.
    std::string lf_split_pass_tail(const FlipRec& fr, std::uint64_t pass) const {
        std::string t;
        char b[320];
        if (pass) {
            std::snprintf(b, sizeof b, "; pass %llu %s", (unsigned long long)(pass >> 1), (pass & 1) ? "mid" : "tick");
            t = b;
        }
        const std::uint64_t vb = 16683000ull;   // (a VBlank at 59.94 Hz)
        const std::uint64_t cnow = b3live::clock_ns(), dnow = now_ns();
        const std::uint64_t age = dnow > fr.flip_ns ? dnow - fr.flip_ns : 0;
        const std::uint64_t cflip = cnow > age ? cnow - age : 0;
        const std::uint64_t span = std::uint64_t(fr.interval + 4u) * vb;
        const std::uint64_t from = cflip > span ? cflip - span : 0;
        t += "; passes by seq (newest first: seq kind swapchain/to the list/HUD arm/draw_list/after the list/draw_frame ms, car lists/popcorn/"
             "particles/static join/dl head/dl effects/dl crash/dl coronas/dl sparks/dl after ms, feed drain/scene update/frame_at/HUD join/post "
             "overlays/synced calls wait ms, ended ms before the flip):";
        using namespace b3live;
        auto& ring = loop_pass_ring();
        const unsigned h = ring.head.load(std::memory_order_acquire);
        const double ms = 1e-6;
        int shown = 0;
        for (unsigned i = 0; i < LoopPassRing::kN && i < h; ++i) {
            const LoopPassRec& r = ring.rec[(h - 1u - i) % LoopPassRing::kN];
            if (r.end_ns < from) break;
            const std::uint64_t* p = r.ph;
            std::snprintf(b, sizeof b,
                          "%s %llu %c %.1f/%.1f/%.1f/%.1f/%.1f/%.1f %.1f/%.1f/%.1f/%.1f/%.1f/%.1f/%.1f/%.1f/%.1f/%.1f %.1f/%.1f/%.1f/%.1f/%.1f/%.1f %.0f",
                          shown ? "," : "", (unsigned long long)r.seq, r.kind == 1 ? 'I' : 'T', double(p[kLpSwap]) * ms, double(p[kLpPre]) * ms,
                          double(p[kLpArm]) * ms, double(p[kLpList]) * ms, double(p[kLpPost]) * ms, double(p[kLpDraw]) * ms, double(p[kLpCars]) * ms,
                          double(p[kLpPopcorn]) * ms, double(p[kLpParticles]) * ms, double(p[kLpStatic]) * ms, double(p[kLpDlHead]) * ms,
                          double(p[kLpDlEffects]) * ms, double(p[kLpDlCrash]) * ms, double(p[kLpDlCorona]) * ms, double(p[kLpDlSparks]) * ms,
                          double(p[kLpDlAfter]) * ms, double(p[kLpFeed]) * ms, double(p[kLpScene]) * ms, double(p[kLpFrameAt]) * ms,
                          double(p[kLpHudJoin]) * ms, double(p[kLpPostOverlays]) * ms, double(p[kLpSync]) * ms,
                          (double(cflip) - double(r.end_ns)) * ms);
            t += b;
            ++shown;
        }
        if (!shown) t += " none";
        return t;
    }
    void lf_long(const FlipRec& fr, std::uint64_t prev_flip) {
        static const char* const kCause[9] = {"GPU / display (q->f)", "loop / game (device idle)", "car models (loop)", "tick-prep waits (loop)",
                                              "checks / self-tests", "uploads / resource calls", "dynbuf fence waits", "scenes (recording)",
                                              "stats / logs / shots"};
        const LfRec* r = &lf_ring_[fr.frame % kLfRing];
        const bool have = r->frame == fr.frame && fr.frame != 0;
        const double ms = 1e-6;
        const std::uint64_t qf = fr.flip_ns > fr.submit_ns ? fr.flip_ns - fr.submit_ns : 0;
        const std::uint64_t vb = 16683000ull;   // (a VBlank at 59.94 Hz)
        int cause = 0;
        if (have) {   // the largest part (q->f beyond one VBlank + the display queue's wait: the GPU's / display's share)
            const std::uint64_t idle = r->gap > r->res_ns + r->dyn_ns ? r->gap - r->res_ns - r->dyn_ns : 0;
            const std::uint64_t loop_car = std::min(idle, r->lp_car), loop_prep = std::min(idle - loop_car, r->lp_prep);
            const std::uint64_t gpu_base = lf_qf_base_ ? lf_qf_base_ : vb;
            const std::uint64_t part[9] = {(qf > gpu_base ? qf - gpu_base : 0) + r->dq, idle - loop_car - loop_prep, loop_car, loop_prep, r->chk,
                                           r->up + r->res_ns, r->dyn_ns, r->scenes + r->adopt + r->fence, r->stats};
            for (int i = 1; i < 9; ++i)
                if (part[i] > part[cause]) cause = i;
        }
        ++lf_long_;
        ++lf_by_n_[cause];
        lf_by_vb_[cause] += fr.interval - 1;
        char line[640];
        if (have)
            std::snprintf(line, sizeof line,
                          "frame %llu vc %u int %u (game VBlank %llu, +%llu in the window): %.1f ms; device idle %.1f (loop: %llu passes, own %.1f "
                          "(tick-prep waits %.1f, car models %.1f), hand-over %.1f); draw_frame %.1f = uploads %.1f + fences %.1f + checks %.1f + "
                          "adopt %.1f + scenes %.1f + stats %.1f + display queue %.1f; outside: resource calls %llu (%.1f ms), dynbuf waits %.1f ms "
                          "(%llu); q->f %.1f ms; cause %s",
                          (unsigned long long)fr.frame, fr.vcount, fr.interval, (unsigned long long)r->gv, (unsigned long long)r->dgv,
                          prev_flip && fr.flip_ns > prev_flip ? double(fr.flip_ns - prev_flip) * ms : 0.0, double(r->gap) * ms,
                          (unsigned long long)r->lp_n, double(r->lp_own) * ms, double(r->lp_prep) * ms, double(r->lp_car) * ms, double(r->lp_df) * ms,
                          double(r->up + r->fence + r->chk + r->adopt + r->scenes + r->stats + r->dq) * ms, double(r->up) * ms, double(r->fence) * ms,
                          double(r->chk) * ms, double(r->adopt) * ms, double(r->scenes) * ms, double(r->stats) * ms, double(r->dq) * ms,
                          (unsigned long long)r->res_n, double(r->res_ns) * ms, double(r->dyn_ns) * ms, (unsigned long long)r->dyn_n, double(qf) * ms,
                          kCause[cause]);
        else
            std::snprintf(line, sizeof line, "frame %llu vc %u int %u: no record (an old frame or the device's first); q->f %.1f ms",
                          (unsigned long long)fr.frame, fr.vcount, fr.interval, double(qf) * ms);
        if (flip_log_) flip_log_->printf("long %s\n", line);
        const bool print = ++lf_lines_ <= 2500;   // (the menus and the loads first: ~400 a run)
        if (print) {
            std::printf("[b3gfx] LONG-1 %s\n", line);
            std::fflush(stdout);
        }
        if (have) hvs_long(fr.frame);
        if (lf_split_ && have && !lf_split_ring_.empty()) {   // the loop's phases over the window
            const LfSplit& sp = lf_split_ring_[fr.frame % kLfRing];
            if (sp.frame == fr.frame) {
                using namespace b3live;
                const std::uint64_t* p = sp.ph;
                char sl[1792];
                std::snprintf(sl, sizeof sl,
                              "frame %llu (B3VITA_LONGFRAME_SPLIT 1; the loop over the window, ms): race passes %llu: swapchain %.1f, to the list %.1f, "
                              "HUD arm %.1f, draw_list %.1f, after the list %.1f, draw_frame %.1f; to the list: feed drain %.1f, scene update %.1f, "
                              "frame_at %.1f; draw_list: car lists %.1f, popcorn %.1f (built on the loop %.1f, helper wait %.1f), particles %.1f "
                              "(helper wait %.1f, built on the loop %.1f), static join %.1f; synced device calls %llu (waits for the submitter %.1f ms); "
                              "resource calls %llu (%.1f ms); feed lock wait %.1f ms; crash %d; draw_list parts: head %.1f, effects %.1f, crash / "
                              "barriers %.1f, coronas %.1f, sparks + flash %.1f (helper wait %.1f, built on the loop %.1f), after %.1f; after the "
                              "list: wire %.1f, static ahead %.1f, labels %.1f, HUD join %.1f (rebuild on the loop %.1f; adopted %llu, fell back "
                              "%llu), HUD ahead %.1f, overlays %.1f; HUD arm: job wait %.1f, ahead wait %.1f; HUD jobs: run on the loop %.1f, "
                              "worker waits %.1f; static job: worker queued %.1f, run %.1f; stolen %llu (%.1f on the loop), wait %.1f, emit %.1f",
                              (unsigned long long)fr.frame, (unsigned long long)p[kLpStages], double(p[kLpSwap]) * ms, double(p[kLpPre]) * ms,
                              double(p[kLpArm]) * ms, double(p[kLpList]) * ms, double(p[kLpPost]) * ms, double(p[kLpDraw]) * ms,
                              double(p[kLpFeed]) * ms, double(p[kLpScene]) * ms, double(p[kLpFrameAt]) * ms, double(p[kLpCars]) * ms,
                              double(p[kLpPopcorn]) * ms, double(p[kLpPopBack]) * ms, double(p[kLpPopWait]) * ms, double(p[kLpParticles]) * ms,
                              double(p[kLpPartWait]) * ms, double(p[kLpPartHere]) * ms, double(p[kLpStatic]) * ms, (unsigned long long)p[kLpSyncN],
                              double(p[kLpSync]) * ms, (unsigned long long)r->res_n, double(r->res_ns) * ms, double(p[kLpFeedLock]) * ms,
                              sp.crash ? 1 : 0, double(p[kLpDlHead]) * ms, double(p[kLpDlEffects]) * ms, double(p[kLpDlCrash]) * ms,
                              double(p[kLpDlCorona]) * ms, double(p[kLpDlSparks]) * ms, double(p[kLpSparkWait]) * ms, double(p[kLpSparkHere]) * ms,
                              double(p[kLpDlAfter]) * ms, double(p[kLpPostWire]) * ms, double(p[kLpPostStaAhead]) * ms, double(p[kLpPostLabels]) * ms,
                              double(p[kLpHudJoin]) * ms, double(p[kLpHudHere]) * ms, (unsigned long long)p[kLpHudAdoptN],
                              (unsigned long long)p[kLpHudFellN], double(p[kLpHudAhead]) * ms, double(p[kLpPostOverlays]) * ms,
                              double(p[kLpArmFutWait]) * ms, double(p[kLpArmSpecWait]) * ms, double(p[kLpHudStealHere]) * ms,
                              double(p[kLpHudWorkWait]) * ms, double(p[kLpStaQueue]) * ms, double(p[kLpStaRun]) * ms,
                              (unsigned long long)p[kLpStaStealN], double(p[kLpStaSteal]) * ms, double(p[kLpStaWait]) * ms, double(p[kLpStaEmit]) * ms);
                const std::string tail = lf_split_pass_tail(fr, sp.pass);   // (appended last: readers of the line before it still match)
                if (flip_log_) flip_log_->printf("split %s%s\n", sl, tail.c_str());
                if (print) {
                    std::printf("[b3gfx] LONG-1 split %s%s\n", sl, tail.c_str());
                    std::fflush(stdout);
                }
            }
        }
        if (lf_long_ % 25 == 0) {
            std::printf("[b3gfx] LONG-1 causes (B3VITA_LONGFRAME %d; since the start, %llu frames of %d+ VBlanks; frames / VBlanks over 1):", lf_min_,
                        (unsigned long long)lf_long_, lf_min_);
            if (lf_qf_base_)
                std::printf(" [GPU / display charged over q->f %llu ms: B3VITA_LONG_QF_BASE]", (unsigned long long)(lf_qf_base_ / 1000000ull));
            for (int i = 0; i < 9; ++i)
                if (lf_by_n_[i]) std::printf(" %s %llu / %llu;", kCause[i], (unsigned long long)lf_by_n_[i], (unsigned long long)lf_by_vb_[i]);
            std::printf("\n");
            std::fflush(stdout);
        }
    }
