    // ==== Fragment programs: instructions and dependent reads cut, the output byte-exact (B3VITA_GPU_SHCUT=<bits>) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: car_var_key, warm_allowed / compile_variant (the twins),
    // car_select_fresh (sh_ka_), draw_item (sh_at1_), car_bind (the env sky's one-level descriptor), draw_frame (sh_verify),
    // the 300-frame lines; b3gfx_gxm_gpu14.inc's hv_car / hv_mesh, gpu16.inc's cvenv_pick, carpal.inc's cs_same, gpu15.inc's program line.
    // A dependent texture read costs a full-screen ~0.37 ms; a non-dependent one ~0. Each bit its own cut, exact:
    //   1 CARTEX1: blended car parts sample `tex` first, before the fade's discard (CF_TEX1; key + kCarTex1).
    //   2 SKYND: CARVENV parts with the env sky folded on: car_v.cg CV_SKYND writes both azimuth forms beside the dome row as
    //     float2 varyings; car_f.cg CF_SKYND reads both and keeps the one the per-pixel choice takes (the same texel). The
    //     sky's descriptor is bound with one mip level so the implicit level cannot leave level 0. Key + kCarSkyNd, vertex
    //     kSkyNdV + venv's vk.
    //   4 CARK: car_f's k = (mode.x > 0.5 ? a : mode.y) decided per part: key + kCarKd (+ kCarKa: k = a). Opaque without As
    //     gives k = 1.0, so a is not computed.
    //   8 MESHAT1: a track / sky alpha test with no upper bound and no "not equal" takes FV_AT1: `a < atst.x` alone. Key | kMeshAt1.
    // A twin not compiled yet: the plain variant. B3VITA_GPU_SHCUT_VERIFY=<n> (default 1): checked offscreen; any byte past
    // B3VITA_GPU_SHCUT_MAXD (default 0) turns them off unless B3VITA_GPU_SHCUT_KEEP=1.
    static constexpr int kCarTex1 = 0x400000, kCarSkyNd = 0x800000, kCarKd = 0x1000000, kCarKa = 0x2000000;   // + a car_f variant's key
    static constexpr int kCarG18 = kCarTex1 | kCarSkyNd | kCarKd | kCarKa;
    static constexpr int kMeshAt1 = 0x8000000;   // | a mesh_f variant's key (VFOG's 0x4000 / FOGALU's 0x80 included): FV_AT1
    static constexpr int kSkyNdV = 0x4610;       // + venv's vk (1 no gloss | 2 no zones | 4 VFOG): car_v.cg CV_VENV + CV_SKYND
    static bool sky_vkey(int k) { return k >= kSkyNdV && k < kSkyNdV + 8; }
    const int sh_bits_ = std::clamp(hv_env_i("B3VITA_GPU_SHCUT", 15), 0, 15);   // default 15 (all cuts); =0 off
    const int sh_verify_n_ = std::max(0, hv_env_i("B3VITA_GPU_SHCUT_VERIFY", 1));
    const int sh_maxd_ = std::max(0, hv_env_i("B3VITA_GPU_SHCUT_MAXD", 0));
    const bool sh_keep_ = hv_env_i("B3VITA_GPU_SHCUT_KEEP", 0) == 1;
    bool sh_force_off_ = false, sh_dead_ = false;
    int sh_vstate_ = 0;
    bool sh_ka_ = false;       // car_select_fresh: this part's mode.x (ALPHA_1 As)
    bool sh_sky_ok_ = false;   // cvenv_pick: the CV_SKYND vertex twin is ready (sh_car may add kCarSkyNd)
    int sh_last_add_ = 0;      // sh_car: the bits the returned variant carries
    bool sh_at1_ = false;      // draw_item: this draw's alpha test may take FV_AT1
    std::uint64_t sh_car_n_ = 0, sh_car_plain_n_ = 0, sh_tex1_n_ = 0, sh_sky_n_ = 0, sh_k_n_ = 0, sh_mesh_n_ = 0, sh_mesh_plain_n_ = 0;
    std::uint64_t sh_used_ = 0, sh_checks_ = 0, sh_bad_ = 0;
    int sh_big_ = 0;
    bool sh_on(int bit) const { return (sh_bits_ & bit) && !sh_force_off_ && !sh_dead_; }
    // hv_car's plain path: the car variant `key` with this run's cuts when ready
    Variant* sh_car(int key) {
        sh_last_add_ = 0;
        const int k = key - kCarVarF;
        int add = 0;
        if (sh_on(1) && !(k & 1) && !(k & kCarNofade)) add |= kCarTex1;
        if (sh_on(2) && sh_sky_ok_ && (k & kCarVenv) && (k & kCarFold) && (k & (256 | 512)) && !(k & (kCarHza | kG2CarMsk))) add |= kCarSkyNd;
        if (sh_on(4)) add |= kCarKd | (sh_ka_ ? kCarKa : 0);
        if (add) {
            if (Variant* v = variant(false, key + add)) {
                sh_last_add_ = add;
                ++sh_car_n_;
                ++sh_used_;
                sh_tex1_n_ += (add & kCarTex1) != 0;
                sh_sky_n_ += (add & kCarSkyNd) != 0;
                sh_k_n_ += (add & kCarKd) != 0;
                return v;
            }
            ++sh_car_plain_n_;
        }
        return variant(false, key);
    }
    // hv_mesh's plain path
    Variant* sh_mesh(int key) {
        if (sh_at1_ && sh_on(8) && (key & 8)) {
            if (Variant* v = variant(false, key | kMeshAt1)) {
                ++sh_mesh_n_;
                ++sh_used_;
                return v;
            }
            ++sh_mesh_plain_n_;
        }
        return variant(false, key);
    }
    // draw_item: FV_AT1 applies (FV_ATU compiled in, the interval open above, no "not equal")
    void sh_at1_set(bool atest, int model, const float atst[4]) {
        sh_at1_ = atest && model != 0 && atu_ && !frameub_ && atst[1] >= 1e8f && atst[2] < 0.0f;
    }
    // draw_frame, before the live scenes (as cvenv_verify)
    void sh_verify(const FrameParams& fp, const Items& items) {
        if (!sh_bits_ || sh_verify_n_ <= 0 || sh_dead_ || !sh_used_) return;
        if (sh_vstate_ == 1 && (sh_verify_n_ <= 1 || frames_ % std::uint64_t(sh_verify_n_) != 0)) return;
        const std::uint64_t keep[7] = {sh_car_n_, sh_car_plain_n_, sh_tex1_n_, sh_sky_n_, sh_k_n_, sh_mesh_n_, sh_mesh_plain_n_};
        const std::uint64_t keep_u = sh_used_;
        std::vector<std::uint8_t> s0, s1;
        sh_force_off_ = true;
        ++cs_epoch_;
        const bool a = draw_offscreen(kW, kH, fp, items, s0);
        sh_force_off_ = false;
        ++cs_epoch_;
        const std::uint64_t c0 = sh_car_n_, m0 = sh_mesh_n_;
        const bool b = draw_offscreen(kW, kH, fp, items, s1);
        ++cs_epoch_;
        const std::uint64_t cars = sh_car_n_ - c0, mesh = sh_mesh_n_ - m0;
        sh_car_n_ = keep[0]; sh_car_plain_n_ = keep[1]; sh_tex1_n_ = keep[2]; sh_sky_n_ = keep[3]; sh_k_n_ = keep[4];
        sh_mesh_n_ = keep[5]; sh_mesh_plain_n_ = keep[6];
        sh_used_ = keep_u;
        const bool ok = a && b && s0.size() == s1.size() && !s0.empty();
        if (ok && cars + mesh == 0) return;   // (nothing through a twin in this frame: a later one)
        sh_vstate_ = 1;
        ++sh_checks_;
        std::size_t differ = 0, px = 0;
        int maxd = 0;
        double sum = 0.0;
        for (std::size_t i = 0; ok && i + 3 < s0.size(); i += 4) {
            bool p = false;
            for (int ch = 0; ch < 4; ++ch) {
                const int d = std::abs(int(s0[i + ch]) - int(s1[i + ch]));
                if (!d) continue;
                ++differ;
                sum += d;
                maxd = std::max(maxd, d);
                p = true;
            }
            px += p;
        }
        sh_big_ = std::max(sh_big_, maxd);
        const bool bad = !ok || maxd > sh_maxd_;
        sh_bad_ += bad;
        const bool off = bad && !sh_keep_;
        if (off) {
            sh_dead_ = true;
            ++cs_epoch_;
        }
        std::printf("[b3gfx] GPU-18 SHCUT check (B3VITA_GPU_SHCUT %d, _VERIFY %d) frame %llu: %llu car parts, %llu mesh draws through the twins: %s "
                    "(%zu bytes differ, %zu pixels, max %d, mean over the differing bytes %.2f; bound %d)%s\n",
                    sh_bits_, sh_verify_n_, (unsigned long long)frames_, (unsigned long long)cars, (unsigned long long)mesh,
                    !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical", differ, px, maxd, differ ? sum / double(differ) : 0.0, sh_maxd_,
                    off ? ": off for the run" : bad ? " (B3VITA_GPU_SHCUT_KEEP 1: kept)" : "");
        std::fflush(stdout);
    }
    void sh_line() {   // every 300 frames
        if (!sh_bits_) return;
        const double n = 300.0;
        std::printf("[b3gfx] GPU-18 SHCUT %d%s: car parts through a twin %.1f a frame (TEX1 %.1f, SKYND %.1f, K %.1f), plain while not ready %.1f; "
                    "mesh draws through FV_AT1 %.1f a frame (plain while not ready %.1f); checks %llu (%llu past the bound, max %d)\n",
                    sh_bits_, sh_dead_ ? " (off for the run)" : "", double(sh_car_n_) / n, double(sh_tex1_n_) / n, double(sh_sky_n_) / n,
                    double(sh_k_n_) / n, double(sh_car_plain_n_) / n, double(sh_mesh_n_) / n, double(sh_mesh_plain_n_) / n,
                    (unsigned long long)sh_checks_, (unsigned long long)sh_bad_, sh_big_);
        sh_car_n_ = sh_car_plain_n_ = sh_tex1_n_ = sh_sky_n_ = sh_k_n_ = sh_mesh_n_ = sh_mesh_plain_n_ = 0;
    }
