    // ==== The play log (B3VITA_PLAYLOG=1, default 0; the owner play-log eboot's PLAY default; log only) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: draw_frame's end (pl_frame, the render thread, once a frame) and
    // gpu_watch (pl_gpu_note). What a frame is made of comes from what is stamped anyway: the render passes' stages
    // (b3live/longflip.h's pass ring: pass, swapchain wait, draw list; live.cpp pushes them with B3VITA_LONGFLIP, PLAY's
    // kDefaults 5), draw_frame's own stamps (t0 / t1 / t2: the recording and the display-queue wait), the game frames' busy
    // (the longflip step ring, catchup.h), each frame's GPU busy (gpu_watch: present done minus its start, the display wait
    // out) and the flips (the display thread's ring: each shown frame's VBlanks on screen). The game's state (race, cars,
    // traffic, crashes) and the meter's (memory, clocks, battery) come through b3live/playlog.h.
    // A frame record (64 in a ring, by draw_frame's frame id = the flip's) takes the frame's stamps; each flip of a racing
    // frame counts its VBlanks; a flip of 2+ VBlanks is a missed frame, its owner from its record: GAME (the newest game
    // frame's busy over 33.4 ms, the 30 Hz step's period), GPU (its GPU busy over 16.7 ms), CPU (the render thread's own time
    // for it, its swapchain / display-queue waits out, over 16.7 ms), the largest over its budget; else WAIT (none over).
    // Racing = the game says racing and not paused. Every ~5 s of race a window, at the race's end the race's totals, are
    // handed (a try-lock: never a wait) to the log's own thread "playlog" (the lowest priority), which formats and writes
    // them ("I" / "E" lines) once a second; the file stops at 2 MB. The render thread's own cost: pl_frame's two process-time
    // reads around its work (self= in the lines).
    const bool pl_on_ = b3live::playlog::on();
    static constexpr unsigned kPlGpu = 64, kPlRec = 64;
    std::atomic<std::uint64_t> pl_gpu_ring_[kPlGpu] = {};   // (frame << 32) | GPU busy us; gpu_watch the one writer
    std::atomic<unsigned> pl_gpu_head_{0};
    unsigned pl_gpu_tail_ = 0, pl_flip_tail_ = 0, pl_pass_tail_ = 0, pl_step_tail_ = 0;
    bool pl_started_ = false;
    struct PlRec {
        std::uint64_t frame = ~0ull;
        float rc = 0, qw = 0, cp = -1, sw = 0, li = 0, st = 0, gp = -1;
        bool racing = false, crash = false;
    };
    PlRec pl_rec_[kPlRec];
    std::uint64_t pl_prev_frame_ = ~0ull;
    double pl_step_last_ms_ = 0;
    unsigned pl_idle_ = 0, pl_race_n_ = 0;
    bool pl_in_race_ = false;
    struct PlWin {
        std::uint64_t t0 = 0;                          // now_ns() at its start
        std::uint64_t flips = 0, vbsum = 0, vb[4] = {}, vb4sum = 0;   // racing flips: count, VBlanks, by 1/2/3/4+ VBlanks
        std::uint64_t frz = 0, frz_vb = 0;             // flips of 60+ VBlanks (a stall of a second or more): apart from the above
        std::uint64_t miss = 0, miss_crash = 0, own[4] = {}, crash_flips = 0, crash_vb = 0;
        double m_st = 0, m_gp = 0, m_cp = 0, m_sw = 0, m_qw = 0, m_li = 0, m_rc = 0;   // over missed frames with a record (ms)
        std::uint64_t m_n = 0;
        double a_cp = 0, a_sw = 0, a_qw = 0, a_li = 0, a_rc = 0;   // over racing passes
        std::uint64_t a_n = 0;
        double a_st = 0, a_gp = 0, st_max = 0, gp_max = 0;
        std::uint64_t st_n = 0, gp_n = 0, st_late = 0, st_k = 0;
        std::uint64_t traffic_sum = 0, wreck_sum = 0, tr_n = 0;
        std::uint32_t traffic_max = 0, cars = 0;
        std::uint32_t ev0[4] = {};                     // pcr / rcr / tcr / tdc at its start
        std::uint64_t self_ns = 0, self_n = 0, self_max = 0;
    };
    PlWin pl_w_, pl_r_;
    // handed to the writer thread
    struct PlOut {
        char kind;
        unsigned race;
        std::uint64_t at_ns;
        PlWin w;
        std::uint32_t ev[4];
    };
    // the writer's queue: allocated once and never freed, so the writer never meets a destroyed mutex at the process's exit
    // (the device's own mutex, destroyed at the exit, would throw in the writer: std::terminate)
    struct PlQ {
        std::mutex mu;
        std::vector<PlOut> q;   // (mu) for the writer
    };
    PlQ* const pl_qs_ = pl_on_ ? new PlQ : nullptr;
    std::vector<PlOut> pl_pend_;     // (render thread) not handed yet (the lock was busy)

    void pl_gpu_note(std::uint64_t frame, std::uint64_t busy_ns) {   // gpu_watch
        if (!pl_on_) return;
        const unsigned h = pl_gpu_head_.load(std::memory_order_relaxed);
        pl_gpu_ring_[h % kPlGpu].store((frame << 32) | std::min<std::uint64_t>(busy_ns / 1000u, 0xFFFFFFFFu), std::memory_order_relaxed);
        pl_gpu_head_.store(h + 1, std::memory_order_release);
    }
    // ---- the writer thread (touches only the leaked queue, the shared atomics and its file; any exception ends it quietly) ----
    static void pl_writer(PlQ* qs) {
        try {
            pl_write_loop(qs);
        } catch (...) {
        }
    }
    static void pl_write_loop(PlQ* qs) {
        b3vita_thread_label("playlog");
        sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 191);   // the lowest user priority: it never takes a game / render slot
        const char* path = std::getenv("B3VITA_PLAYLOG_FILE");
        if (!path || !*path) path = "ux0:data/burnout3/logs/playlog_0.txt";
        std::FILE* f = std::fopen(path, "w");
        std::printf("[b3gfx] PLAYLOG: %s %s\n", path, f ? "open (a line every ~5 s of race, one at each race's end; thread playlog, priority 191)"
                                                        : "NOT OPENED: no play log");
        std::fflush(stdout);
        if (!f) return;
        std::uint64_t bytes = 0;
        bool capped = false;
        auto put = [&](const char* b, int n) {
            if (capped || n <= 0) return;
            std::fwrite(b, 1, std::size_t(n), f);
            bytes += std::uint64_t(n);
            if (bytes >= (2ull << 20)) {
                static const char cap[] = "# playlog: this file reached 2 MB; the rest of the session is not logged\n";
                std::fwrite(cap, 1, sizeof cap - 1, f);
                capped = true;
            }
        };
        {
            const char* info = std::getenv("B3VITA_PLAYLOG_INFO");
            static char b[2600];
            const int n = std::snprintf(
                b, sizeof b,
                "# playlog 3 %s\n"
                "# I = ~5 s of race, E = a race's end (its totals). t: s since boot; r: race number; rt: the route (area/route); m: the menu's top/mode "
                "(top 0 World Tour 1 Single Event 2 Multiplayer; mode 0 race 1 time attack 2 road rage 3 crash); ai: the stage's AI cars; cars: race "
                "cars; tr: traffic active avg/max, wr: traffic crashing avg\n"
                "# from the flips of racing frames: s racing seconds (VBlanks / 59.94), f frames shown, fps, low1 (the slowest 1 %% of frames as fps), "
                "vb frames on screen 1/2/3/4+ VBlanks, miss frames of 2+ VBlanks (c: of them in a crash), own the missed frames' owner "
                "GAME/GPU/CPU/WAIT\n"
                "# mms: the missed frames' means (ms): st the newest game frame's busy, gp its GPU busy, cp the render thread's own time for it, "
                "sw swapchain wait, qw display-queue wait, li draw list, rc draw_frame recording; avg: the same over all racing frames (st over game "
                "frames, gp over GPU frames); stl: game frames over 33.4 ms / with k > 1; pk: the longest game frame / GPU frame ms; frz: flips of 1 s or more (the race's first frame after its load, a freeze) / their seconds, kept out of s / f / fps / vb\n"
                "# ev: player crashes / rival crashes / traffic crashed / takedown cameras started; crf: %% frames in a crash (the player's car "
                "crashing); fnc: fps of the frames not in a crash; mem: user free MB now / lowest / heap MB; clk: arm/bus/gpu/xbar MHz; bt: "
                "battery C x100; bat: %%; self: this log's render-thread us a frame (mean/max)\n",
                info ? info : "-");
            put(b, std::min<int>(n, int(sizeof b) - 1));
            std::fflush(f);
        }
        std::vector<PlOut> mine;
        int low = -1;
        for (;;) {
            sceKernelDelayThread(1000000);
            {
                std::lock_guard<std::mutex> lk(qs->mu);
                mine.swap(qs->q);
            }
            const int l = b3live::playlog::take_low_mb();
            if (l >= 0) low = low < 0 ? l : std::min(low, l);
            if (mine.empty()) continue;
            std::string area, route;
            {
                b3live::route_hint::State& rh = b3live::route_hint::state();
                std::lock_guard<std::mutex> lk(rh.m);
                area = rh.area;
                route = rh.route;
            }
            for (const PlOut& o : mine) {
                char b[1100];
                const int n = pl_format(b, sizeof b, o, area, route, low);
                put(b, std::min<int>(n, int(sizeof b) - 1));
                if (o.kind == 'I') low = -1;
            }
            mine.clear();
            std::fflush(f);
        }
    }
    static double pl_low1(const PlWin& w) {   // the slowest 1 % of the flips as fps (the A/B scorers' 1 % low)
        if (!w.flips) return 0.0;
        std::uint64_t k = std::max<std::uint64_t>(1, w.flips / 100), left = k;
        double vbs = 0;
        const double v4 = w.vb[3] ? double(w.vb4sum) / double(w.vb[3]) : 4.0;
        const double per[4] = {1.0, 2.0, 3.0, v4};
        for (int i = 3; i >= 0 && left; --i) {
            const std::uint64_t t = std::min<std::uint64_t>(left, w.vb[i]);
            vbs += double(t) * per[i];
            left -= t;
        }
        return vbs > 0 ? 59.94 * double(k - left) / vbs : 0.0;
    }
    static int pl_format(char* b, std::size_t size, const PlOut& o, const std::string& area, const std::string& route, int low) {
        const PlWin& w = o.w;
        const b3live::playlog::Shared& s = b3live::playlog::shared();
        const double secs = double(w.vbsum) / 59.94, na = double(w.a_n ? w.a_n : 1), nm = double(w.m_n ? w.m_n : 1);
        const double nf = double(w.flips ? w.flips : 1), ntr = double(w.tr_n ? w.tr_n : 1);
        const std::uint64_t ncf = w.flips - w.crash_flips, ncv = w.vbsum - w.crash_vb;
        return std::snprintf(
            b, size,
            "%c %.1f r=%u rt=%s/%s m=%d/%d ai=%d cars=%u tr=%.0f/%u wr=%.1f s=%.1f f=%llu fps=%.2f low1=%.1f vb=%llu/%llu/%llu/%llu miss=%llu "
            "c%llu own=%llu/%llu/%llu/%llu mms=st%.1f/gp%.1f/cp%.1f/sw%.1f/qw%.1f/li%.1f/rc%.1f avg=st%.1f/gp%.1f/cp%.1f/sw%.1f/qw%.1f/li%.1f/rc%.1f "
            "stl=%llu/%llu pk=st%.1f/gp%.1f frz=%llu/%.1f ev=%u/%u/%u/%u crf=%.1f fnc=%.2f mem=%d/%d/%d clk=%d/%d/%d/%d bt=%d bat=%d self=%.1f/%.0f\n",
            o.kind, double(o.at_ns) * 1e-9, o.race, area.empty() ? "-" : area.c_str(), route.empty() ? "-" : route.c_str(),
            s.top.load(std::memory_order_relaxed), s.mode.load(std::memory_order_relaxed), s.ai.load(std::memory_order_relaxed), w.cars,
            double(w.traffic_sum) / ntr, w.traffic_max, double(w.wreck_sum) / ntr, secs, (unsigned long long)w.flips,
            w.vbsum ? 59.94 * double(w.flips) / double(w.vbsum) : 0.0, pl_low1(w), (unsigned long long)w.vb[0], (unsigned long long)w.vb[1],
            (unsigned long long)w.vb[2], (unsigned long long)w.vb[3], (unsigned long long)w.miss, (unsigned long long)w.miss_crash,
            (unsigned long long)w.own[0], (unsigned long long)w.own[1], (unsigned long long)w.own[2], (unsigned long long)w.own[3], w.m_st / nm,
            w.m_gp / nm, w.m_cp / nm, w.m_sw / nm, w.m_qw / nm, w.m_li / nm, w.m_rc / nm, w.st_n ? w.a_st / double(w.st_n) : 0.0,
            w.gp_n ? w.a_gp / double(w.gp_n) : 0.0, w.a_cp / na, w.a_sw / na, w.a_qw / na, w.a_li / na, w.a_rc / na, (unsigned long long)w.st_late,
            (unsigned long long)w.st_k, w.st_max, w.gp_max, (unsigned long long)w.frz, double(w.frz_vb) / 59.94, o.ev[0] - w.ev0[0], o.ev[1] - w.ev0[1], o.ev[2] - w.ev0[2], o.ev[3] - w.ev0[3],
            100.0 * double(w.crash_flips) / nf, ncv ? 59.94 * double(ncf) / double(ncv) : 0.0, s.free_mb.load(std::memory_order_relaxed), low,
            s.heap_mb.load(std::memory_order_relaxed), s.arm.load(std::memory_order_relaxed), s.bus.load(std::memory_order_relaxed),
            s.gpu.load(std::memory_order_relaxed), s.xbar.load(std::memory_order_relaxed), s.bat_temp.load(std::memory_order_relaxed),
            s.bat_pct.load(std::memory_order_relaxed), w.self_n ? double(w.self_ns) / double(w.self_n) / 1e3 : 0.0, double(w.self_max) / 1e3);
    }
    // ---- the render thread ----
    static void pl_ev(std::uint32_t* ev) {
        const b3live::playlog::Shared& s = b3live::playlog::shared();
        ev[0] = s.pcr.load(std::memory_order_relaxed);
        ev[1] = s.rcr.load(std::memory_order_relaxed);
        ev[2] = s.tcr.load(std::memory_order_relaxed);
        ev[3] = s.tdc.load(std::memory_order_relaxed);
    }
    void pl_win_start(PlWin& w, std::uint64_t now) {
        w = PlWin{};
        w.t0 = now;
        pl_ev(w.ev0);
    }
    void pl_hand(char kind, const PlWin& w, std::uint64_t now) {   // to the writer; never waits
        PlOut o;
        o.kind = kind;
        o.race = pl_race_n_;
        o.at_ns = now;
        o.w = w;
        pl_ev(o.ev);
        if (pl_pend_.size() < 64) pl_pend_.push_back(o);
    }
    void pl_flush_pend() {
        if (pl_pend_.empty() || !pl_qs_->mu.try_lock()) return;
        for (const PlOut& o : pl_pend_) pl_qs_->q.push_back(o);
        pl_qs_->mu.unlock();
        pl_pend_.clear();
    }
    // draw_frame's end: rec = t1 - t0 (the recording), qwait = t2 - t1 (the display-queue wait), frames_ = this frame's flip id
    void pl_frame(std::uint64_t rec_ns, std::uint64_t qwait_ns) {
        if (!pl_on_) return;
        const std::uint64_t c0 = now_ns();
        const b3live::playlog::Shared& s = b3live::playlog::shared();
        auto& passes = b3live::longflip_passes();
        auto& steps = b3live::longflip_steps();
        const unsigned gh = pl_gpu_head_.load(std::memory_order_acquire), fh = g_flip_head.load(std::memory_order_acquire);
        const unsigned ph = passes.head.load(std::memory_order_acquire), sh = steps.head.load(std::memory_order_acquire);
        const std::uint64_t cur = frames_;
        if (!pl_started_) {
            pl_started_ = true;
            pl_gpu_tail_ = gh;
            pl_flip_tail_ = fh;
            pl_pass_tail_ = ph;
            pl_step_tail_ = sh;
            pl_win_start(pl_w_, c0);
            pl_win_start(pl_r_, c0);
            pl_pend_.reserve(64);
            pl_qs_->q.reserve(64);
            std::thread([qs = pl_qs_] { pl_writer(qs); }).detach();
        }
        const unsigned race = s.race.load(std::memory_order_relaxed);
        const bool crash = (s.crash_now.load(std::memory_order_relaxed) & 1u) != 0;   // the player's (a rival's flag read would be set all race)
        // the race's start / end (racing again within 30 frames: the same race; a pause keeps it)
        if (race == 1 && !pl_in_race_) {
            pl_in_race_ = true;
            ++pl_race_n_;
            pl_win_start(pl_w_, c0);
            pl_win_start(pl_r_, c0);
        }
        if (race == 0) {
            if (pl_in_race_ && ++pl_idle_ >= 30) {
                pl_in_race_ = false;
                pl_idle_ = 0;
                if (pl_w_.flips) pl_hand('I', pl_w_, c0);
                if (pl_r_.flips) pl_hand('E', pl_r_, c0);
            }
        } else {
            pl_idle_ = 0;
        }
        const bool counting = pl_in_race_ && race == 1;
        PlWin* const both[2] = {&pl_w_, &pl_r_};
        // the GPU frames finished since the last call: into their records
        if (gh - pl_gpu_tail_ > kPlGpu) pl_gpu_tail_ = gh - kPlGpu;
        for (; pl_gpu_tail_ != gh; ++pl_gpu_tail_) {
            const std::uint64_t x = pl_gpu_ring_[pl_gpu_tail_ % kPlGpu].load(std::memory_order_relaxed);
            const std::uint64_t fr = x >> 32;
            const double g = double(x & 0xFFFFFFFFu) * 1e-3;
            PlRec& r = pl_rec_[fr % kPlRec];
            if ((r.frame & 0xFFFFFFFFull) == fr) r.gp = float(g);
            if (counting)
                for (PlWin* w : both) {
                    w->a_gp += g;
                    ++w->gp_n;
                    w->gp_max = std::max(w->gp_max, g);
                }
        }
        // the game frames ended since the last call
        double smax = -1;
        if (sh - pl_step_tail_ > 16) pl_step_tail_ = sh - 16;
        for (; pl_step_tail_ != sh; ++pl_step_tail_) {
            const b3live::LongflipStep st = steps.rec[pl_step_tail_ % 16];
            const double ms = double(st.busy_ns) * 1e-6;
            smax = std::max(smax, ms);
            if (counting)
                for (PlWin* w : both) {
                    w->a_st += ms;
                    ++w->st_n;
                    if (ms > 33.4) ++w->st_late;
                    if (st.k > 1) ++w->st_k;
                    w->st_max = std::max(w->st_max, ms);
                }
        }
        // the render passes recorded since the last call: the previous frame's (live.cpp pushes after draw_frame returns)
        if (ph - pl_pass_tail_ > 16) pl_pass_tail_ = ph - 16;
        for (; pl_pass_tail_ != ph; ++pl_pass_tail_) {
            const b3live::LongflipPass p = passes.rec[pl_pass_tail_ % 16];
            if (pl_prev_frame_ == ~0ull) continue;
            PlRec& r = pl_rec_[pl_prev_frame_ % kPlRec];
            if (r.frame != pl_prev_frame_ || p.kind == 3) continue;
            r.sw = float(double(p.swap_ns) * 1e-6);
            r.li = float(double(p.list_ns) * 1e-6);
            r.cp = float(std::max(0.0, double(p.pass_ns) * 1e-6 - double(r.sw) - double(r.qw)));
            if (r.racing)
                for (PlWin* w : both) {
                    w->a_cp += r.cp;
                    w->a_sw += r.sw;
                    w->a_qw += r.qw;
                    w->a_li += r.li;
                    w->a_rc += r.rc;
                    ++w->a_n;
                }
        }
        if (smax >= 0) pl_step_last_ms_ = smax;
        {   // this frame's record
            PlRec& r = pl_rec_[cur % kPlRec];
            r = PlRec{};
            r.frame = cur;
            r.rc = float(double(rec_ns) * 1e-6);
            r.qw = float(double(qwait_ns) * 1e-6);
            r.st = float(pl_step_last_ms_);
            r.racing = counting;
            r.crash = crash;
            pl_prev_frame_ = cur;
        }
        if (counting) {
            const std::uint32_t tr = s.traffic.load(std::memory_order_relaxed), wr = s.wrecks.load(std::memory_order_relaxed);
            const std::uint32_t cars = s.cars.load(std::memory_order_relaxed);
            for (PlWin* w : both) {
                w->traffic_sum += tr;
                w->wreck_sum += wr;
                ++w->tr_n;
                w->traffic_max = std::max(w->traffic_max, tr);
                w->cars = std::max(w->cars, cars);
            }
        }
        // the flips of frames 4+ behind this one (their GPU busy is in by then)
        if (fh - pl_flip_tail_ > kFlipRing) pl_flip_tail_ = fh - kFlipRing;
        for (; pl_flip_tail_ != fh; ++pl_flip_tail_) {
            const FlipRec& fr = g_flip_ring[pl_flip_tail_ % kFlipRing];
            if (fr.frame + 4 > cur && fr.frame <= cur) break;   // (too new: the next call)
            const PlRec& r = pl_rec_[fr.frame % kPlRec];
            const bool have = r.frame == fr.frame;
            if (!(have ? r.racing : counting) || fr.interval == 0) continue;
            const unsigned it = fr.interval, k = std::min(it, 4u) - 1u;
            const bool cr = have ? r.crash : crash;
            if (it >= 60) {   // a stall of a second or more (the race's first frames after its load, a freeze): counted apart
                for (PlWin* w : both) {
                    ++w->frz;
                    w->frz_vb += it;
                }
                continue;
            }
            for (PlWin* w : both) {
                ++w->flips;
                w->vbsum += it;
                ++w->vb[k];
                if (k == 3) w->vb4sum += it;
                if (cr) {
                    ++w->crash_flips;
                    w->crash_vb += it;
                }
            }
            if (it < 2) continue;
            int owner = 3;
            if (have && r.cp >= 0) {
                const double gp = r.gp >= 0 ? r.gp : 0.0;
                double best = 1.0;
                const double q[3] = {r.st / 33.4, gp / 16.7, r.cp / 16.7};
                for (int j = 0; j < 3; ++j)
                    if (q[j] > best) { best = q[j]; owner = j; }
            }
            for (PlWin* w : both) {
                ++w->miss;
                if (cr) ++w->miss_crash;
                ++w->own[owner];
                if (!have || r.cp < 0) continue;
                w->m_st += r.st;
                w->m_gp += r.gp >= 0 ? r.gp : 0.0;
                w->m_cp += r.cp;
                w->m_sw += r.sw;
                w->m_qw += r.qw;
                w->m_li += r.li;
                w->m_rc += r.rc;
                ++w->m_n;
            }
        }
        if (counting && pl_w_.flips && c0 - pl_w_.t0 >= 5000000000ull) {
            pl_hand('I', pl_w_, c0);
            pl_win_start(pl_w_, c0);
        }
        pl_flush_pend();
        const std::uint64_t self = now_ns() - c0;
        for (PlWin* w : both) {
            w->self_ns += self;
            ++w->self_n;
            w->self_max = std::max(w->self_max, self);
        }
    }
