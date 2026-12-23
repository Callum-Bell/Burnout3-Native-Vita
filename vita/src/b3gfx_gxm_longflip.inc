    // ==== The long-flip line (B3VITA_LONGFLIP=<n>, default 0; PLAY's kDefaults 5; log only) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hook: flip_drain (lfl_scan). Reads only what is stamped anyway: the display
    // thread's flip ring, the dynamic-buffer fence wait total, and b3live/longflip.h's rings (the game frames' REALTIME k and
    // busy ms from catchup.h, the render passes' stages from live.cpp, the game thread's GTFS reads of 1 ms or more). A flip n
    // or more VBlanks after the previous prints "[b3gfx] LONG-FLIP frame F ..." over its window (its own span plus 4 VBlanks):
    // game frames, render passes (T tick, I in-between, R other race pass, F front end), dynbuf waits, GTFS reads. "ms before
    // the flip": negative = after it. Also "lflip ..." in B3VITA_FLIP_LOG. Lines capped at B3VITA_LONGFLIP_MAX (default 400).
    // With B3NATIVE_PHASES=1 the line ends with each race frame's phases (phase_meter.h, b3live::longflip_phases), and always
    // with each listed pass's loop sequence number ("; pass seqs ..."), so vita/tools/late_classify.py joins the LONG-1
    // split's per-pass records.
    const int lfl_min_ = b3live::longflip_min();
    const std::uint64_t lfl_max_ = [] { const char* e = std::getenv("B3VITA_LONGFLIP_MAX"); return e && *e ? std::uint64_t(std::max(0, std::atoi(e))) : 400ull; }();
    unsigned lfl_tail_ = 0;
    bool lfl_tail_set_ = false;
    std::uint64_t lfl_last_flip_ns_ = 0, lfl_long_ = 0, lfl_lines_ = 0;
    struct LflDyn {
        std::uint64_t t = 0, ns = 0, n = 0;   // clock_ns at a flip_drain, db_fence's totals then
    };
    static constexpr unsigned kLflDyn = 64;
    LflDyn lfl_dyn_[kLflDyn];
    unsigned lfl_dyn_head_ = 0;
    void lfl_scan() {
        if (!lfl_min_) return;
        const std::uint64_t cnow = b3live::clock_ns(), dnow = now_ns();
        lfl_dyn_[lfl_dyn_head_++ % kLflDyn] = LflDyn{cnow, lf_dyn_ns_, lf_dyn_n_};
        const unsigned head = g_flip_head.load(std::memory_order_acquire);
        if (!lfl_tail_set_ || head - lfl_tail_ > kFlipRing) {
            lfl_tail_ = head > kFlipRing ? head - kFlipRing : 0;
            lfl_tail_set_ = true;
        }
        for (; lfl_tail_ != head; ++lfl_tail_) {
            const FlipRec fr = g_flip_ring[lfl_tail_ % kFlipRing];
            const std::uint64_t prev = lfl_last_flip_ns_;
            lfl_last_flip_ns_ = fr.flip_ns;
            if (fr.interval < unsigned(lfl_min_)) continue;
            lfl_line(fr, prev, cnow, dnow);
        }
    }
    void lfl_line(const FlipRec& fr, std::uint64_t prev_flip, std::uint64_t cnow, std::uint64_t dnow) {
        ++lfl_long_;
        if (lfl_lines_ >= lfl_max_) return;
        ++lfl_lines_;
        const double ms = 1e-6;
        const std::uint64_t vb = 16683000ull;   // (a VBlank at 59.94 Hz)
        // the flip in clock_ns (the rings' clock): now less the flip's age on the device clock
        const std::uint64_t age = dnow > fr.flip_ns ? dnow - fr.flip_ns : 0;
        const std::uint64_t cflip = cnow > age ? cnow - age : 0;
        const std::uint64_t span = std::uint64_t(fr.interval + 4u) * vb;
        const std::uint64_t from = cflip > span ? cflip - span : 0;
        auto before = [cflip](std::uint64_t t) { return (double(cflip) - double(t)) * 1e-6; };
        std::string line;
        char b[256];
        std::snprintf(b, sizeof b, "frame %llu vc %u int %u (game VBlank %llu): gap %.1f ms, q->f %.1f ms; game frames (newest first: k, busy ms, "
                      "ended ms before the flip):", (unsigned long long)fr.frame, fr.vcount, fr.interval, (unsigned long long)b3vita_vblank(),
                      prev_flip && fr.flip_ns > prev_flip ? double(fr.flip_ns - prev_flip) * ms : 0.0,
                      fr.flip_ns > fr.submit_ns ? double(fr.flip_ns - fr.submit_ns) * ms : 0.0);
        line = b;
        {   // the game frames ended in the window (or after the flip)
            auto& ring = b3live::longflip_steps();
            const unsigned h = ring.head.load(std::memory_order_acquire);
            int shown = 0;
            for (unsigned i = 0; i < 16u && i < h; ++i) {
                const b3live::LongflipStep s = ring.rec[(h - 1u - i) % 16u];
                if (s.end_ns < from) break;
                std::snprintf(b, sizeof b, "%s k%d %.1f %.0f", shown ? "," : "", s.k, double(s.busy_ns) * ms, before(s.end_ns));
                line += b;
                ++shown;
            }
            if (!shown) line += " none";
        }
        line += "; render passes (newest first: kind pass = swapchain + list + rest + draw_frame ms, ended ms before the flip):";
        std::string seqs;   // the shown passes' seqs, in their order (appended at the line's end)
        {
            static const char kKind[4] = {'T', 'I', 'R', 'F'};
            auto& ring = b3live::longflip_passes();
            const unsigned h = ring.head.load(std::memory_order_acquire);
            int shown = 0;
            for (unsigned i = 0; i < 16u && i < h; ++i) {
                const b3live::LongflipPass p = ring.rec[(h - 1u - i) % 16u];
                if (p.end_ns < from) break;
                const std::uint64_t parts = p.swap_ns + p.list_ns + p.draw_ns;
                std::snprintf(b, sizeof b, "%s %c %.1f = %.1f + %.1f + %.1f + %.1f %.0f", shown ? "," : "", kKind[std::clamp(p.kind, 0, 3)],
                              double(p.pass_ns) * ms, double(p.swap_ns) * ms, double(p.list_ns) * ms,
                              double(p.pass_ns > parts ? p.pass_ns - parts : 0) * ms, double(p.draw_ns) * ms, before(p.end_ns));
                line += b;
                std::snprintf(b, sizeof b, "%s %llu", shown ? "," : "", (unsigned long long)p.seq);
                seqs += b;
                ++shown;
            }
            if (!shown) line += " none";
        }
        {   // the dynbuf fence waits over the window (from the newest drain at or before its start)
            const unsigned n = std::min(lfl_dyn_head_, kLflDyn);
            const LflDyn& last = lfl_dyn_[(lfl_dyn_head_ - 1u) % kLflDyn];
            const LflDyn* base = &lfl_dyn_[(lfl_dyn_head_ - n) % kLflDyn];
            for (unsigned i = 1; i < n; ++i) {
                const LflDyn& d = lfl_dyn_[(lfl_dyn_head_ - 1u - i) % kLflDyn];
                if (d.t <= from) { base = &d; break; }
            }
            std::snprintf(b, sizeof b, "; dynbuf waits %.1f ms (%llu)", double(last.ns - base->ns) * ms, (unsigned long long)(last.n - base->n));
            line += b;
        }
        line += "; GTFS reads:";
        {
            auto& ring = b3live::longflip_reads();
            const unsigned h = ring.head.load(std::memory_order_acquire);
            int shown = 0;
            for (unsigned i = 0; i < 16u && i < h; ++i) {
                const b3live::LongflipRead r = ring.rec[(h - 1u - i) % 16u];
                if (r.end_ns < from) break;
                std::snprintf(b, sizeof b, "%s %s %.1f ms %llu KB at %llu %.0f", shown ? "," : "", r.kind == 2 ? "read-ahead wait" : "own",
                              double(r.ns) * ms, (unsigned long long)r.kb, (unsigned long long)r.at, before(r.end_ns));
                line += b;
                ++shown;
            }
            if (!shown) line += " none";
        }
        std::snprintf(b, sizeof b, "; long flips %llu", (unsigned long long)lfl_long_);
        line += b;
        {   // the race frames' phases (tools/native/phase_meter.h; only with B3NATIVE_PHASES=1)
            auto& ring = b3live::longflip_phases();
            const unsigned h = ring.head.load(std::memory_order_acquire);
            if (h) {
                line += "; game phases (newest first: pre/step/post/kick/draw ms, steps, out before ms, ended ms before the flip):";
                int shown = 0;
                for (unsigned i = 0; i < 16u && i < h; ++i) {
                    const b3live::LongflipPhases p = ring.rec[(h - 1u - i) % 16u];
                    if (p.end_ns < from) break;
                    std::snprintf(b, sizeof b, "%s %.1f/%.1f/%.1f/%.1f/%.1f %u %.1f %.0f", shown ? "," : "", p.us[0] * 1e-3, p.us[1] * 1e-3,
                                  p.us[2] * 1e-3, p.us[3] * 1e-3, p.us[4] * 1e-3, unsigned(p.steps), p.us[5] * 1e-3, before(p.end_ns));
                    line += b;
                    ++shown;
                }
                if (!shown) line += " none";
            }
        }
        if (!seqs.empty()) line += "; pass seqs (newest first, as the render passes):" + seqs;   // (last: readers of the line before it still match)
        if (flip_log_) flip_log_->printf("lflip %s\n", line.c_str());
        std::printf("[b3gfx] LONG-FLIP (B3VITA_LONGFLIP %d) %s\n", lfl_min_, line.c_str());
        std::fflush(stdout);
    }
