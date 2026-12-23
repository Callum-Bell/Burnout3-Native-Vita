    // ==== The varyings' iterated precision, and car parts without fade compiled without discard ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: car_var_key, compile_variant, warm_allowed, draw_item's mesh variant
    // choice (hv_mesh, hv_mesh_pair), car_select_fresh (hv_car), draw_frame (hv_verify), the 300-frame log (hv_line).
    // The 960 race is fill-bound; every shaded fragment pays its varyings' iteration. An F16 varying halves the register space
    // and iterator output (the vertex side stays F32; the patcher pairs them).
    // B3VITA_GPU_HVARY=<bits>:
    //   bit 1: car_f.cg's CF_HV: v_refl, v_nrm, v_view (normalised before use) and with CF_VFOG v_w as half (key + kCarHv);
    //   bit 2: car_f.cg's CF_HVC: the colour bytes v_colour as half (whole bytes exact; key + kCarHvc);
    //   bit 4: mesh_f.cg's track / sky variants with FV_HV: v_color and with FV_VFOG v_w as half (key + kMeshHv).
    // v_uv stays float. Equal to the eye; uncompiled: the plain variant. A refused pairing turns that kind off.
    // B3VITA_GPU_HVARY_VERIFY=<n> (default 1): checked offscreen; past B3VITA_GPU_HVARY_MAXD (default 4) it turns off unless
    // B3VITA_GPU_HVARY_KEEP=1.
    // B3VITA_GPU_CARNOFADE=1: a blended car part with no fade (CarParams::fade == 1) takes CF_NOFADE (key + kCarNofade): the
    // screen-door branches compiled out, so no discard (a discard makes it punch-through). Exact; covered by the same check.
    static int hv_env_i(const char* k, int d) { const char* e = std::getenv(k); return e && *e ? std::atoi(e) : d; }
    static constexpr int kCarHv = 0x20000, kCarHvc = 0x40000;   // + a car_f variant's key (car_var_key: CF_HV / CF_HVC)
    static constexpr int kMeshHv = 0x100000;                     // | a mesh_f variant's key (VFOG's 0x4000 + included): FV_HV
    static constexpr int kCarNofade = 0x80000;                   // + a car_f variant's key: CF_NOFADE (CARNOFADE)
    const bool nf_env_ = hv_env_i("B3VITA_GPU_CARNOFADE", 0) == 1;
    std::uint64_t nf_n_ = 0;
    bool nf_part(const CarParams& c, bool opq) const { return nf_env_ && !hv_force_off_ && !hv_dead_ && !opq && c.fade == 1.0f; }
    void nf_count() {
        ++nf_n_;
        ++hv_used_;
    }
    const int hv_bits_env_ = std::clamp(hv_env_i("B3VITA_GPU_HVARY", 0), 0, 7);
    const int hv_verify_ = std::max(0, hv_env_i("B3VITA_GPU_HVARY_VERIFY", 1));
    const int hv_maxd_ = std::max(0, hv_env_i("B3VITA_GPU_HVARY_MAXD", 4));
    const bool hv_keep_ = hv_env_i("B3VITA_GPU_HVARY_KEEP", 0) == 1;
    bool hv_force_off_ = false;        // the check's reference side
    bool hv_dead_ = false;             // turned off for the run (the check past the bound)
    bool hv_refused_[2] = {};          // 0 car, 1 mesh: the patcher refused the pairing
    bool hv_paired_[2] = {};           // the first pairing done
    int hv_vstate_ = 0;                // 0 the first check to do, 1 done
    Variant* hv_mesh_v_ = nullptr;     // draw_item: the HVARY mesh variant chosen for this draw (nullptr: none)
    int hv_mesh_plain_ = 0;            //   and the plain key it stands for
    std::uint64_t hv_car_n_ = 0, hv_car_plain_n_ = 0, hv_mesh_n_ = 0, hv_mesh_plain_n_ = 0, hv_used_ = 0;
    std::uint64_t hv_checks_ = 0, hv_bad_ = 0;
    int hv_big_ = 0;
    bool hv_on(int bit) const { return (hv_bits_env_ & bit) && !hv_force_off_ && !hv_dead_; }
    void hv_refuse(int kind, const char* what) {
        if (hv_refused_[kind]) return;
        hv_refused_[kind] = true;
        ++cs_epoch_;   // (car_select's memo: the choice changes)
        std::printf("[b3gfx] GPU-14 HVARY: %s refused by the patcher: the %s half varyings off for the run\n", what, kind ? "mesh" : "car");
        std::fflush(stdout);
    }
    // the first ready variant of a kind paired with the full vertex program (every output F32)
    bool hv_pair_once(Variant* h, int kind) {
        if (hv_paired_[kind]) return true;
        if (!fragment_program(h->prog, kind ? mesh_v_ : car_v_, BlendKey{})) {
            hv_refuse(kind, kind ? "a mesh_f FV_HV variant with mesh_v.cg" : "a car_f CF_HV variant with car_v.cg");
            return false;
        }
        hv_paired_[kind] = true;
        return true;
    }
    // car_select_fresh: the car variant `key` (kCarVarF + its bits), through HVARY when it is on and ready
    Variant* hv_car(int key) {
        sh_last_add_ = 0;
        const int add = hv_refused_[0] ? 0 : (hv_on(1) ? kCarHv : 0) | (hv_on(2) ? kCarHvc : 0);
        if (add) {
            if (Variant* h = variant(false, key + add); h && hv_pair_once(h, 0)) {
                ++hv_car_n_;
                ++hv_used_;
                return h;
            }
            ++hv_car_plain_n_;
        }
        return sh_car(key);   // the plain variant or its twin
    }
    // draw_item: the mesh fragment variant `key` (model 1 / 2 only), through HVARY when it is on and ready
    Variant* hv_mesh(int key, int model) {
        hv_mesh_v_ = nullptr;
        if (hv_on(4) && !hv_refused_[1] && (model == 1 || model == 2)) {
            if (Variant* h = variant(false, key | kMeshHv); h && hv_pair_once(h, 1)) {
                hv_mesh_v_ = h;
                hv_mesh_plain_ = key;
                ++hv_mesh_n_;
                ++hv_used_;
                return h;
            }
            ++hv_mesh_plain_n_;
        }
        return sh_mesh(key);   // the plain variant or its FV_AT1 twin
    }
    // draw_item, before the draw's own pairing: an HVARY variant the patcher refuses with this vertex program -> the plain
    // one (and the kind off); false: the plain one is not ready (the caller draws through the uber shaders)
    bool hv_mesh_pair(Variant*& fv, const Prog& vprog, const BlendKey& bk) {
        if (!fv || fv != hv_mesh_v_) return true;
        hv_mesh_v_ = nullptr;
        if (fragment_program(fv->prog, vprog, bk)) return true;
        hv_refuse(1, "a mesh_f FV_HV variant with a vertex twin");
        fv = variant(false, hv_mesh_plain_);
        return fv != nullptr;
    }
    // draw_frame, before the live scenes: the check (see above)
    void hv_verify(const FrameParams& fp, const Items& items) {
        if ((!hv_bits_env_ && !nf_env_) || hv_verify_ <= 0 || hv_dead_ || !hv_used_) return;
        if (hv_vstate_ == 1 && (hv_verify_ <= 1 || frames_ % std::uint64_t(hv_verify_) != 0)) return;
        const std::uint64_t keep_c = hv_car_n_, keep_cp = hv_car_plain_n_, keep_m = hv_mesh_n_, keep_mp = hv_mesh_plain_n_, keep_u = hv_used_,
                            keep_nf = nf_n_;
        std::vector<std::uint8_t> s0, s1;
        hv_force_off_ = true;
        ++cs_epoch_;
        const bool c = draw_offscreen(kW, kH, fp, items, s0);
        hv_force_off_ = false;
        ++cs_epoch_;
        const std::uint64_t c0 = hv_car_n_, m0 = hv_mesh_n_, f0 = nf_n_;
        const bool d = draw_offscreen(kW, kH, fp, items, s1);
        ++cs_epoch_;
        const std::uint64_t ucar = hv_car_n_ - c0, umesh = hv_mesh_n_ - m0, unf = nf_n_ - f0;
        nf_n_ = keep_nf;
        hv_car_n_ = keep_c;
        hv_car_plain_n_ = keep_cp;
        hv_mesh_n_ = keep_m;
        hv_mesh_plain_n_ = keep_mp;
        hv_used_ = keep_u;
        const bool ok = c && d && s0.size() == s1.size() && !s0.empty();
        if (ok && ucar + umesh + unf == 0) return;   // (no HVARY / CARNOFADE draw in this frame: a later one)
        hv_vstate_ = 1;
        ++hv_checks_;
        std::size_t differ = 0, rgb = 0, px = 0;
        int maxd = 0;
        double sum = 0.0;
        for (std::size_t i = 0; ok && i + 3 < s0.size(); i += 4) {
            bool p = false;
            for (int ch = 0; ch < 4; ++ch) {
                const int dd = std::abs(int(s0[i + ch]) - int(s1[i + ch]));
                if (!dd) continue;
                ++differ;
                rgb += ch != 3;
                sum += dd;
                maxd = std::max(maxd, dd);
                p = true;
            }
            px += p;
        }
        hv_big_ = std::max(hv_big_, maxd);
        const int bound = hv_bits_env_ ? hv_maxd_ : 0;   // (CARNOFADE alone: byte-exact)
        const bool bad = !ok || maxd > bound;
        if (bad) ++hv_bad_;
        const bool off = bad && !hv_keep_;
        if (off) {
            hv_dead_ = true;
            ++cs_epoch_;
        }
        std::printf("[b3gfx] GPU-14 HVARY check (B3VITA_GPU_HVARY_VERIFY %d; HVARY %d, CARNOFADE %d) frame %llu: %llu car parts / %llu mesh draws "
                    "through HVARY, %llu car parts through CARNOFADE: %s (%zu bytes, %zu pixels, RGB bytes %zu, max %d, mean over the differing bytes "
                    "%.2f; bound %d)%s\n",
                    hv_verify_, hv_bits_env_, nf_env_ ? 1 : 0, (unsigned long long)frames_, (unsigned long long)ucar, (unsigned long long)umesh,
                    (unsigned long long)unf, !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ, px, rgb, maxd,
                    differ ? sum / double(differ) : 0.0, bound,
                    off ? ": off for the run" : bad ? " (B3VITA_GPU_HVARY_KEEP 1: kept)" : "");
        std::fflush(stdout);
    }
    void hv_line() {
        if (nf_env_) {
            std::printf("[b3gfx] GPU-14 CARNOFADE (B3VITA_GPU_CARNOFADE 1%s): car parts through it %.1f a frame (selections; WP-I's memo serves "
                        "repeats)\n", hv_dead_ ? ", OFF for the run" : "", double(nf_n_) / 300.0);
            nf_n_ = 0;
        }
        if (!hv_bits_env_) return;
        std::printf("[b3gfx] GPU-14 HVARY (B3VITA_GPU_HVARY %d%s%s%s): car parts through it %.1f a frame (plain %.1f a frame while not ready), "
                    "mesh draws %.1f a frame (plain %.1f); checks %llu (%llu past the bound %d, largest step %d)\n",
                    hv_bits_env_, hv_dead_ ? ", OFF for the run" : "", hv_refused_[0] ? ", car refused" : "", hv_refused_[1] ? ", mesh refused" : "",
                    double(hv_car_n_) / 300.0, double(hv_car_plain_n_) / 300.0, double(hv_mesh_n_) / 300.0, double(hv_mesh_plain_n_) / 300.0,
                    (unsigned long long)hv_checks_, (unsigned long long)hv_bad_, hv_maxd_, hv_big_);
        hv_car_n_ = hv_car_plain_n_ = hv_mesh_n_ = hv_mesh_plain_n_ = 0;
    }
