    // ==== Alpha-kept blends drawn RGB-only, and the deferred 300-frame stats block ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: scene_pass phase 2 (rl5_spec_key), draw_item (rl5_line_key),
    // draw_frame_items (rl5_frame, rl6_run, rl6_fd), the 300-frame lines (rl5_line). Every switch default 0.
    // A blend whose alpha part is (ADD, ZERO, ONE) writes the frame's own alpha back unchanged, so the colour mask R | G | B
    // gives the same byte:
    //   B3VITA_GPU_SPEC_RGB=1: the full-screen specular (phase 2: Cd + Cs x Ad);
    //   B3VITA_GPU_LINE_RGB=1: the track's line draws (REVERSE_SUBTRACT (ONE, ONE)).
    // Each applies only when the key's alpha part is exactly that (rl5_alpha_kept). B3VITA_GPU_AMASK_VERIFY=<n>: the first
    // qualifying frame and every n-th drawn offscreen off / each on, comparing the picture and the GS frame's alpha; a
    // difference turns that switch off.
    // B3VITA_STATS_DEFER=<m>: 1 the 300-frame stats block (~40 printf lines) runs after the frame's display queue entry, timed;
    // 2 in place, timed. The block's lines are the same. No picture or game-state change.

    // ---- RGB-only alpha-kept blends ----
    const bool rl5_spec_ = [] { const char* e = std::getenv("B3VITA_GPU_SPEC_RGB"); return e && *e == '1'; }();
    const bool rl5_line_ = [] { const char* e = std::getenv("B3VITA_GPU_LINE_RGB"); return e && *e == '1'; }();
    const int rl5_verify_ = [] { const char* e = std::getenv("B3VITA_GPU_AMASK_VERIFY"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    bool rl5_spec_live_ = true, rl5_line_live_ = true;        // (a check that differs turns its switch off)
    bool rl5_spec_force_off_ = false, rl5_line_force_off_ = false;   // (the check's reference passes)
    std::uint64_t rl5_spec_all_ = 0, rl5_spec_n_ = 0, rl5_line_all_ = 0, rl5_line_n_ = 0;
    std::uint64_t rl5_seen_ = 0, rl5_checks_ = 0, rl5_bad_ = 0;
    std::uint64_t rl5_last_[4] = {};
    static bool rl5_alpha_kept(const BlendKey& b) {   // alpha = As x 0 + Ad x 1 (= Ad), the full mask
        return b.on && b.afunc == std::uint8_t(SCE_GXM_BLEND_FUNC_ADD) && b.asrc == std::uint8_t(SCE_GXM_BLEND_FACTOR_ZERO) &&
               b.adst == std::uint8_t(SCE_GXM_BLEND_FACTOR_ONE) && b.mask == std::uint8_t(SCE_GXM_COLOR_MASK_ALL);
    }
    static void rl5_rgb(BlendKey& b) { b.mask = std::uint8_t(SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B); }
    // scene_pass phase 2: the specular's blend key (called only when the pass is drawn)
    void rl5_spec_key(BlendKey& b) {
        if (!rl5_spec_) return;
        ++rl5_spec_all_;
        if (!rl5_spec_live_ || rl5_spec_force_off_ || !rl5_alpha_kept(b)) return;
        rl5_rgb(b);
        ++rl5_spec_n_;
    }
    // draw_item: a line draw's blend key (with rl5_line_ on, not in the punch pre-pass)
    void rl5_line_key(const DrawItem& it, BlendKey& b) {
        if (it.overlay || !is_line(it)) return;
        ++rl5_line_all_;
        if (!rl5_line_live_ || rl5_line_force_off_ || !rl5_alpha_kept(b)) return;
        rl5_rgb(b);
        ++rl5_line_n_;
    }
    // the GS frame under the last draw_offscreen at kW x kH (its scene surface, read after that call's sceGxmFinish)
    bool rl5_frame_bytes(std::vector<std::uint8_t>& out) {
        Off* o = offscreen_target(kW, kH);
        if (!o || !o->scene.base) return false;
        out.resize(std::size_t(kW) * std::size_t(kH) * 4);
        const std::uint8_t* src = static_cast<const std::uint8_t*>(o->scene.base);
        for (int y = 0; y < kH; ++y)
            std::memcpy(out.data() + std::size_t(y) * kW * 4, src + std::size_t(y) * o->stride * 4, std::size_t(kW) * 4);
        return true;
    }
    struct Rl5Diff {
        std::size_t pic = 0, frame = 0, alpha = 0;
        int mx = 0;
        bool ok = false;
    };
    // a (kW x kH, packed) against the offscreen surface at src (kW x kH, row pitch stride pixels), read in place after the
    // draw's sceGxmFinish (CPU reads only; no second heap copy: the check holds 2 frame buffers, as REC_DEDUP_VERIFY)
    static void rl5_cmp(const std::vector<std::uint8_t>& a, const void* src, unsigned stride, std::size_t& n, std::size_t* alpha, int& mx) {
        const std::size_t row = std::size_t(kW) * 4;
        if (!src || a.size() != row * std::size_t(kH)) return;
        for (int y = 0; y < kH; ++y) {
            const std::uint8_t* ra = a.data() + std::size_t(y) * row;
            const std::uint8_t* rb = static_cast<const std::uint8_t*>(src) + std::size_t(y) * stride * 4;
            if (std::memcmp(ra, rb, row) == 0) continue;
            for (std::size_t i = 0; i < row; ++i)
                if (ra[i] != rb[i]) {
                    ++n;
                    if (alpha && (i & 3) == 3) ++*alpha;
                    mx = std::max(mx, std::abs(int(ra[i]) - int(rb[i])));
                }
        }
    }
    // draw_frame_items, before the live scenes (as fxnd_frame)
    void rl5_frame(const FrameParams& fp, const Items& items) {
        if (rl5_verify_ <= 0 || !variants_ || fp.reproj.kind == 2) return;
        const bool spec = rl5_spec_ && rl5_spec_live_ && (fp.specular[0] > 0 || fp.specular[1] > 0 || fp.specular[2] > 0);
        bool line = false;
        if (rl5_line_ && rl5_line_live_)
            for (const DrawItem& it : items)
                if (!it.overlay && is_line(it)) {
                    line = true;
                    break;
                }
        if (!spec && !line) return;
        const bool crash = b3live::audio_scene::crash().load(std::memory_order_relaxed);
        if (rl5_checks_ == 0 && !crash && rl5_seen_ < 600) { ++rl5_seen_; return; }   // (the first check on a crash frame if one comes soon)
        if (rl5_checks_ > 0 && ++rl5_seen_ % std::uint64_t(rl5_verify_) != 0) return;
        const std::uint64_t keep[4] = {rl5_spec_all_, rl5_spec_n_, rl5_line_all_, rl5_line_n_};
        std::vector<std::uint8_t> p0, f0, unused;   // the reference only; each one-switch-on draw is read in place
        rl5_spec_force_off_ = rl5_line_force_off_ = true;
        const bool ref = draw_offscreen(kW, kH, fp, items, p0) && rl5_frame_bytes(f0);
        // one switch on at a time against the reference; returns the diff and the draws through it
        auto one = [&](bool& force_off, std::uint64_t& used_n, Rl5Diff& d) -> std::uint64_t {
            force_off = false;
            const std::uint64_t n0 = used_n;
            d.ok = ref && draw_offscreen(kW, kH, fp, items, unused, false);
            const std::uint64_t used = used_n - n0;
            force_off = true;
            Off* o = d.ok ? offscreen_target(kW, kH) : nullptr;
            d.ok = o && o->out.base && o->scene.base && p0.size() == std::size_t(kW) * kH * 4 && f0.size() == p0.size();
            if (d.ok) {
                rl5_cmp(p0, o->out.base, o->stride, d.pic, nullptr, d.mx);
                rl5_cmp(f0, o->scene.base, o->stride, d.frame, &d.alpha, d.mx);
            }
            return used;
        };
        Rl5Diff ds, dl;
        const std::uint64_t us = spec ? one(rl5_spec_force_off_, rl5_spec_n_, ds) : 0;
        const std::uint64_t ul = line ? one(rl5_line_force_off_, rl5_line_n_, dl) : 0;
        rl5_spec_force_off_ = rl5_line_force_off_ = false;
        rl5_spec_all_ = keep[0];
        rl5_spec_n_ = keep[1];
        rl5_line_all_ = keep[2];
        rl5_line_n_ = keep[3];
        ++rl5_checks_;
        bool bad = false;
        if (spec && ds.ok && (ds.pic || ds.frame)) {
            rl5_spec_live_ = false;
            bad = true;
        }
        if (line && dl.ok && (dl.pic || dl.frame)) {
            rl5_line_live_ = false;
            bad = true;
        }
        rl5_bad_ += bad;
        auto said = [](bool on, const Rl5Diff& d) {
            return !on ? "not in this frame" : !d.ok ? "NOT CHECKED" : (d.pic || d.frame) ? "DIFFER" : "identical";
        };
        std::printf("[b3gfx] RACE-LIMIT WP-5 amask check (B3VITA_GPU_AMASK_VERIFY %d) frame %llu (%s): spec %llu passes: %s (%zu picture "
                    "bytes, %zu frame bytes, %zu alpha, max %d)%s; line %llu draws: %s (%zu picture bytes, %zu frame bytes, %zu alpha, max "
                    "%d)%s; checks %llu, bad %llu\n",
                    rl5_verify_, (unsigned long long)frames_, crash ? "a crash frame" : "a driving frame", (unsigned long long)us, said(spec, ds),
                    ds.pic, ds.frame, ds.alpha, ds.mx, rl5_spec_ && !rl5_spec_live_ ? ": SPEC_RGB off" : "", (unsigned long long)ul,
                    said(line, dl), dl.pic, dl.frame, dl.alpha, dl.mx, rl5_line_ && !rl5_line_live_ ? ": LINE_RGB off" : "",
                    (unsigned long long)rl5_checks_, (unsigned long long)rl5_bad_);
        std::fflush(stdout);
    }
    void rl5_line() {
        if (!rl5_spec_ && !rl5_line_) return;
        const std::uint64_t now[4] = {rl5_spec_all_, rl5_spec_n_, rl5_line_all_, rl5_line_n_};
        double d[4];
        for (int i = 0; i < 4; ++i) {
            d[i] = double(now[i] - rl5_last_[i]) / 300.0;
            rl5_last_[i] = now[i];
        }
        std::printf("[b3gfx] RACE-LIMIT WP-5 amask (B3VITA_GPU_SPEC_RGB %d%s, LINE_RGB %d%s): specular passes a frame %.2f (RGB only %.2f), "
                    "line draws a frame %.1f (RGB only %.1f); checks %llu, bad %llu\n",
                    rl5_spec_ ? 1 : 0, rl5_spec_ && !rl5_spec_live_ ? " off after a check" : "", rl5_line_ ? 1 : 0,
                    rl5_line_ && !rl5_line_live_ ? " off after a check" : "", d[0], d[1], d[2], d[3], (unsigned long long)rl5_checks_,
                    (unsigned long long)rl5_bad_);
    }

    // ---- the deferred stats block ----
    const int rl6_mode_ = [] { const char* e = std::getenv("B3VITA_STATS_DEFER"); return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0; }();
    bool rl6_defer() const { return rl6_mode_ == 1; }
    std::uint64_t rl6_last_ns_ = 0, rl6_max_ns_ = 0, rl6_blocks_ = 0;
    std::uint64_t rl6_fd_ns_ = 0, rl6_fd_max_ = 0, rl6_fd_n_ = 0;
    // flip_drain's time this frame (B3VITA_STATS_DEFER != 0 only)
    void rl6_fd(std::uint64_t ns) {
        rl6_fd_ns_ += ns;
        rl6_fd_max_ = std::max(rl6_fd_max_, ns);
        ++rl6_fd_n_;
    }
    // the 300-frame block (draw_frame_items' stats300); its own line first (the block before this one: a block's time is
    // known only after it)
    template <class Block> void rl6_run(Block&& block) {
        if (!rl6_mode_) {
            block();
            return;
        }
        const std::uint64_t t0 = now_ns();
        std::printf("[b3gfx] RACE-LIMIT WP-6 stats block (B3VITA_STATS_DEFER %d: %s): the last block %.2f ms (max %.2f, %llu blocks); "
                    "flip_drain (the flips file's lines) %.1f us a frame avg, max %.1f us, over %llu frames\n",
                    rl6_mode_, rl6_mode_ == 1 ? "after the display queue" : "in place", double(rl6_last_ns_) / 1e6, double(rl6_max_ns_) / 1e6,
                    (unsigned long long)rl6_blocks_, rl6_fd_n_ ? double(rl6_fd_ns_) / double(rl6_fd_n_) / 1e3 : 0.0, double(rl6_fd_max_) / 1e3,
                    (unsigned long long)rl6_fd_n_);
        rl6_fd_ns_ = rl6_fd_max_ = rl6_fd_n_ = 0;
        block();
        rl6_last_ns_ = now_ns() - t0;
        rl6_max_ns_ = std::max(rl6_max_ns_, rl6_last_ns_);
        ++rl6_blocks_;
    }
