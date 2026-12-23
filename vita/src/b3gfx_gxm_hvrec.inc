    // ==== The submitter's draw_frame, CPU against wall (B3VITA_GXM_HVSUB=1, default 0; a measurement) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: draw_frame_items' entry (hvs_begin) and end (hvs_end), lf_long
    // (hvs_long: under each LONG-1 line), the 300-frame log (hvs_line).
    // The submitter shares cores 2 / 3 with the audio worker, the effects helpers and the capture worker. Each frame reads the
    // thread's own record (sceKernelGetThreadInfo: runClocks, thread / interrupt preemption counts) at draw_frame's entry and
    // after its scenes, kept with the frame's draws and car parts; printed under each LONG-1 line ("hvsub ..." in the flip log)
    // and every 300 frames by draw_frame wall band (under 12 / 12-16 / 16+ ms).
    // Read: preemptions in the 16+ ms band (and a run share well under 1) = the cores, not the draws; equal draws with a longer
    // wall = per-draw cost; draws rising with the wall = the scene.
    const bool hvs_on_ = [] { const char* e = std::getenv("B3VITA_GXM_HVSUB"); return e && *e == '1'; }();
    struct HvsSnap {
        std::uint64_t run = 0, t = 0;   // runClocks (us), the clock (ns)
        std::uint32_t pt = 0, pi = 0;   // thread / interrupt preemptions
        bool ok = false;
    };
    struct HvsRec {
        std::uint64_t frame = 0;
        std::uint32_t pt = 0, pi = 0, draws = 0, cars = 0;
        std::uint64_t run_us = 0, wall_ns = 0, frun_us = 0, fwall_ns = 0;
        bool ok = false;
    };
    static constexpr unsigned kHvsRing = 128;
    HvsRec hvs_ring_[kHvsRing];
    HvsSnap hvs_in_{}, hvs_prev_in_{};
    std::uint64_t hvs_car0_ = 0;
    struct HvsBand {
        std::uint64_t n = 0, wall_ns = 0, draws = 0, cars = 0, pre_frames = 0, pt = 0, pi = 0, frun_us = 0, fwall_ns = 0;
    } hvs_band_[3];
    static HvsSnap hvs_snap() {
        HvsSnap s;
        SceKernelThreadInfo info{};
        info.size = sizeof info;
        if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) >= 0) {
            s.run = std::uint64_t(info.runClocks);
            s.pt = info.threadPreemptCount;
            s.pi = info.intrPreemptCount;
            s.ok = true;
        }
        s.t = now_ns();
        return s;
    }
    void hvs_begin() {
        if (!hvs_on_) return;
        hvs_prev_in_ = hvs_in_;
        hvs_in_ = hvs_snap();
        hvs_car0_ = car_n_;
    }
    // after ++frames_ (the number the frame's flip carries, as lf_frame's record)
    void hvs_end(std::uint64_t draws) {
        if (!hvs_on_ || !hvs_in_.ok) return;
        const HvsSnap e = hvs_snap();
        HvsRec r;
        r.frame = frames_;
        r.ok = e.ok;
        r.pt = e.pt - hvs_in_.pt;
        r.pi = e.pi - hvs_in_.pi;
        r.run_us = e.run - hvs_in_.run;
        r.wall_ns = e.t - hvs_in_.t;
        r.draws = std::uint32_t(draws);
        r.cars = std::uint32_t(car_n_ - hvs_car0_);
        if (hvs_prev_in_.ok) {
            r.frun_us = hvs_in_.run - hvs_prev_in_.run;
            r.fwall_ns = hvs_in_.t - hvs_prev_in_.t;
        }
        hvs_ring_[r.frame % kHvsRing] = r;
        HvsBand& b = hvs_band_[r.wall_ns < 12000000ull ? 0 : r.wall_ns < 16000000ull ? 1 : 2];
        ++b.n;
        b.wall_ns += r.wall_ns;
        b.draws += r.draws;
        b.cars += r.cars;
        b.pre_frames += r.pt ? 1 : 0;
        b.pt += r.pt;
        b.pi += r.pi;
        if (r.fwall_ns && r.frun_us * 1000ull <= r.fwall_ns * 2ull) {   // (a sane window only)
            b.frun_us += r.frun_us;
            b.fwall_ns += r.fwall_ns;
        }
    }
    void hvs_long(std::uint64_t frame) {
        if (!hvs_on_) return;
        const HvsRec& r = hvs_ring_[frame % kHvsRing];
        if (r.frame != frame || !r.ok) return;
        char line[400];
        std::snprintf(line, sizeof line,
                      "frame %llu: draw_frame %.1f ms to the scenes' end, %u draws (%u car parts); preempted %u times by threads, %u by "
                      "interrupts; thread run %.1f ms in it (runClocks: up to its last switch); since the last frame's start: run %.1f of %.1f ms",
                      (unsigned long long)frame, double(r.wall_ns) * 1e-6, r.draws, r.cars, r.pt, r.pi, double(r.run_us) * 1e-3,
                      double(r.frun_us) * 1e-3, double(r.fwall_ns) * 1e-6);
        if (flip_log_) flip_log_->printf("hvsub %s\n", line);
        if (lf_lines_ <= 2500) {
            std::printf("[b3gfx] HV-REC M0 %s\n", line);
            std::fflush(stdout);
        }
    }
    void hvs_line() {
        if (!hvs_on_) return;
        static const char* const kBand[3] = {"under 12 ms", "12-16 ms", "16 ms+"};
        std::string out;
        char b[320];
        for (int i = 0; i < 3; ++i) {
            const HvsBand& h = hvs_band_[i];
            if (!h.n) {
                std::snprintf(b, sizeof b, " %s 0;", kBand[i]);
                out += b;
                continue;
            }
            const double n = double(h.n);
            std::snprintf(b, sizeof b,
                          " %s %llu (wall %.1f ms, %.0f draws, %.0f car parts; preempted in %.0f%% of them, %.2f thread / %.2f interrupt "
                          "preemptions a frame; run share frame to frame %.2f);",
                          kBand[i], (unsigned long long)h.n, double(h.wall_ns) / n * 1e-6, double(h.draws) / n, double(h.cars) / n,
                          100.0 * double(h.pre_frames) / n, double(h.pt) / n, double(h.pi) / n,
                          h.fwall_ns ? double(h.frun_us) * 1000.0 / double(h.fwall_ns) : 0.0);
            out += b;
        }
        std::printf("[b3gfx] HV-REC M0 submitter (B3VITA_GXM_HVSUB 1) 300 frames by draw_frame wall:%s\n", out.c_str());
        for (HvsBand& h : hvs_band_) h = HvsBand{};
    }
