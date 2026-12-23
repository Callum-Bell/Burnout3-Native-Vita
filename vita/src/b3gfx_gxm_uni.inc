// The per-draw CPU on the render thread. Included inside GxmDevice (b3gfx_gxm.cpp); hooks: Prog::uni_lay, draw_item's
// uniform blocks, car_emit's vertex block, q_draw's first line, msf_tick, msf_check, selftest() and the 300-frame log.
// All exact; each its switch, default 1.
// Uniform images (B3VITA_GXM_UNI): the default uniform buffers are uncached memory, so each program's places are resolved
//   once (UniLay), the draw's values laid into a cached image, and the image copied to the reserved buffer in a few wide
//   16-byte NEON runs. Exactly the words set() / car_put_v write. B3VITA_GXM_UNI_CHECK=<n> (default 300): every n-th
//   frame both ways are written into patterned scratch and compared; a difference turns the images off.
// The state kept across a mid-scene flush (B3VITA_GPU_MSF_KEEP): GXM keeps context state across the flush, so only the
//   default-uniform reuse and PRE's precomputed state are forgotten. Live only after the flush check passed with the keep
//   on; a differing check turns the keep off. With MSFLUSH_VERIFY=0 the keep is never live.
// The walk's prefetch (B3VITA_GXM_PREFETCH): q_draw prefetches (PLD: a hint, never faults) the item two places on.

    // ---- the layouts ----
    enum UniKind : std::uint8_t { kUniMeshV = 0, kUniMeshF = 1, kUniCarV = 2, kUniKinds };
    static constexpr int kUniMaxP = 12;
    static constexpr unsigned kUniMaxWords = 1024;
    struct UniRun {
        std::uint16_t dst = 0, n = 0;   // floats
    };
    struct UniLay {
        std::int8_t state = 0;   // 1 ok, -1 not (the old writes)
        std::uint8_t kind = 0, np = 0;
        unsigned words = 0;                  // the program's default uniform buffer, floats
        std::int16_t off[kUniMaxP] = {};     // each value's place (floats; -1 the program has no such parameter)
        std::uint16_t len[kUniMaxP] = {};
        std::uint8_t nrun[4] = {};           // by the optional values written (bit 0 / bit 1: the kind's two optional ones)
        UniRun run[4][kUniMaxP];
        std::vector<float> img;               // the image (cached), `words` floats
    };
    // each kind's values: names, floats, the place in the source struct's floats (VUni / FUni from view_proj / tint; the
    // car's: CarVU's, by pointer: uni_car_lay) and the optional ones (-1 none)
    struct UniDesc {
        int n;
        const char* const* name;
        const unsigned* len;
        const unsigned* src;
        int opt0, opt1;
    };
    static constexpr const char* kUmvName[10] = {"view_proj", "model", "eye", "right", "sun", "shade", "inst", "flags", "line", "vfog"};
    static constexpr unsigned kUmvLen[10] = {16, 16, 4, 4, 4, 4, 4, 4, 4, 4};
    static constexpr unsigned kUmvSrc[10] = {0, 16, 32, 36, 40, 44, 48, 52, 56, 60};
    static constexpr const char* kUmfName[7] = {"tint", "light_dir", "params", "gs", "fog", "fog_colour", "atst"};
    static constexpr unsigned kUmfLen[7] = {4, 4, 4, 4, 4, 4, 4};
    static constexpr unsigned kUmfSrc[7] = {0, 4, 8, 12, 16, 20, 24};
    static const UniDesc& uni_desc(int kind) {
        // mesh vertex: vfog optional (the VFOG twins: draw_item writes it only then); the car's (kCvName's order): zone (zones > 0)
        // and vfog (the VFOG twin) optional, as car_put_v
        static const UniDesc d[kUniKinds] = {
            {10, kUmvName, kUmvLen, kUmvSrc, 9, -1},
            {7, kUmfName, kUmfLen, kUmfSrc, -1, -1},
            {kCvN, kCvName, kCvLen, nullptr, 8, 10},
        };
        return d[kind];
    }
    // the VUni / FUni floats follow each other from view_proj / tint (kUmvSrc / kUmfSrc are their places)
    static_assert(offsetof(VUni, vfog) - offsetof(VUni, view_proj) == 60 * 4 && offsetof(VUni, line) - offsetof(VUni, view_proj) == 56 * 4 &&
                      offsetof(VUni, model) - offsetof(VUni, view_proj) == 16 * 4 && offsetof(VUni, shade) - offsetof(VUni, view_proj) == 44 * 4,
                  "VUni's floats");
    static_assert(offsetof(FUni, atst) - offsetof(FUni, tint) == 24 * 4 && offsetof(FUni, fog) - offsetof(FUni, tint) == 16 * 4, "FUni's floats");

    bool uni_on_ = [] { const char* e = std::getenv("B3VITA_GXM_UNI"); return !(e && *e == '0'); }();
    const int uni_check_ = [] { const char* e = std::getenv("B3VITA_GXM_UNI_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 300; }();
    std::vector<UniLay> uni_lays_;
    std::uint64_t uni_n_[kUniKinds] = {}, uni_old_[kUniKinds] = {}, uni_bytes_ = 0, uni_runs_n_ = 0;
    std::uint64_t uni_cmp_n_ = 0, uni_cmp_bad_ = 0, uni_cmp_skip_ = 0;
    unsigned uni_runs_ = 0, uni_bad_ = 0;   // the self-test's pair
    bool uni_live() const { return uni_on_ && fast_ && !pre_arm_; }
    bool uni_check_due() const { return check_due(uni_check_, 1); }   // (B3VITA_CHECK_STAGGER)

    // the program's layout for `kind` (nullptr: the old writes)
    UniLay* uni_lay(Prog& p, int kind) {
        if (p.uni_lay >= 0) {
            UniLay& l = uni_lays_[std::size_t(p.uni_lay)];
            return l.state > 0 && l.kind == kind ? &l : nullptr;
        }
        p.uni_lay = int(uni_lays_.size());
        uni_lays_.emplace_back();
        UniLay& l = uni_lays_.back();
        l.kind = std::uint8_t(kind);
        l.state = -1;
        const UniDesc& d = uni_desc(kind);
        const unsigned words = p.prog ? sceGxmProgramGetDefaultUniformBufferSize(p.prog) / 4 : 0;
        if (!words || words > kUniMaxWords || d.n > kUniMaxP) return nullptr;
        l.words = words;
        l.np = std::uint8_t(d.n);
        for (int i = 0; i < d.n; ++i) {
            const SceGxmProgramParameter* q = p.slot(d.name[i])->p;
            l.off[i] = -1;
            l.len[i] = std::uint16_t(d.len[i]);
            if (!q) continue;
            const int at = direct_offset(q, d.len[i]);   // (set()'s own test: the place sceGxmSetUniformDataF writes)
            if (at < 0 || unsigned(at) + d.len[i] > words) return nullptr;
            l.off[i] = std::int16_t(at);
        }
        // the runs for each choice of the optional values: the places written, in place order, joined where one ends at
        // the next one's start (nothing but the parameters' own words is ever written)
        for (int m = 0; m < 4; ++m) {
            int idx[kUniMaxP], k = 0;
            for (int i = 0; i < d.n; ++i) {
                if (l.off[i] < 0) continue;
                if ((i == d.opt0 && !(m & 1)) || (i == d.opt1 && !(m & 2))) continue;
                idx[k++] = i;
            }
            std::sort(idx, idx + k, [&](int a, int b) { return l.off[a] < l.off[b]; });
            int nr = 0;
            for (int j = 0; j < k; ++j) {
                const unsigned a = unsigned(l.off[idx[j]]), e = a + l.len[idx[j]];
                if (nr > 0) {
                    UniRun& r = l.run[m][nr - 1];
                    const unsigned re = unsigned(r.dst) + r.n;
                    if (a < re) return nullptr;   // (overlapping places: never; the old writes then)
                    if (a == re) {
                        r.n = std::uint16_t(e - r.dst);
                        continue;
                    }
                }
                l.run[m][nr].dst = std::uint16_t(a);
                l.run[m][nr].n = std::uint16_t(e - a);
                ++nr;
            }
            l.nrun[m] = std::uint8_t(nr);
        }
        l.img.assign(words, 0.0f);
        l.state = 1;
        return &l;
    }
    // a value into the image (cached memory: 4 or 16 floats inlined)
    static void uni_cp(float* d, const float* s, unsigned n) {
        if (n == 4) std::memcpy(d, s, 16);
        else if (n == 16) std::memcpy(d, s, 64);
        else std::memcpy(d, s, std::size_t(n) * 4);
    }
    // the image to the buffer: one copy a run, in 16-byte NEON stores (32 bytes a step) into the uncached buffer: the
    // same bytes as memcpy's, without its call and size dispatch (the runs are whole vec4s: every value is 4 or 16 floats)
    static void uni_copy(float* d, const float* s, unsigned n) {
        if ((n & 3) == 0) {
            unsigned k = 0;
            for (; k + 8 <= n; k += 8) {
                const float32x4_t a = vld1q_f32(s + k), b = vld1q_f32(s + k + 4);
                vst1q_f32(d + k, a);
                vst1q_f32(d + k + 4, b);
            }
            if (k < n) vst1q_f32(d + k, vld1q_f32(s + k));
            return;
        }
        std::memcpy(d, s, std::size_t(n) * 4);
    }
    void uni_out(void* buf, const UniLay& l, int m) {
        float* b = static_cast<float*>(buf);
        const float* s = l.img.data();
        const UniRun* r = l.run[m];
        for (int k = 0, n = l.nrun[m]; k < n; ++k) {
            uni_copy(b + r[k].dst, s + r[k].dst, r[k].n);
            uni_bytes_ += std::size_t(r[k].n) * 4;
        }
        uni_runs_n_ += l.nrun[m];
    }
    // draw_item's buffer (`kind` kUniMeshV: `src` = VUni::view_proj, `m` bit 0 = vfog written; kUniMeshF:
    // FUni::tint): false: not through an image
    bool uni_put(void* buf, Prog& p, int kind, const float* src, int m) {
        if (!buf || !uni_live()) return false;
        UniLay* l = uni_lay(p, kind);
        if (!l) {
            ++uni_old_[kind];
            return false;
        }
        const UniDesc& d = uni_desc(kind);
        float* img = l->img.data();
        for (int i = 0; i < d.n; ++i)
            if (l->off[i] >= 0 && !(i == d.opt0 && !(m & 1))) uni_cp(img + l->off[i], src + d.src[i], d.len[i]);
        if (uni_check_due()) uni_cmp(p, *l, kind, src, nullptr, m);
        if (!uni_on_) return false;   // (the check turned the images off: the old writes)
        uni_out(buf, *l, m);
        ++uni_n_[kind];
        return true;
    }
    // draw_car's vertex buffer (CARSLIM's values, its places): false: not through an image
    bool uni_car_v(void* buf, Prog& p, const CarVU& u, bool zones, bool vfog) {
        if (!buf || !uni_live()) return false;
        UniLay* l = uni_lay(p, kUniCarV);
        if (!l) {
            ++uni_old_[kUniCarV];
            return false;
        }
        chs_lay(p, *l, u, zones, vfog);   // (CARHOIST: the model only when the image holds this car's values; else uni_car_lay)
        const int m = (zones ? 1 : 0) | (vfog ? 2 : 0);
        if (uni_check_due()) uni_cmp(p, *l, kUniCarV, nullptr, &u, m);
        if (!uni_on_) return false;
        uni_out(buf, *l, m);
        ++uni_n_[kUniCarV];
        return true;
    }
    void uni_car_lay(UniLay& l, const CarVU& u, bool zones, bool vfog) {   // car_put_v's copies into the image
        float* b = l.img.data();
        const std::int16_t* o = l.off;
        if (o[0] >= 0) std::memcpy(b + o[0], u.view_proj, 64);
        if (o[1] >= 0) std::memcpy(b + o[1], u.model, 64);
        if (o[2] >= 0) std::memcpy(b + o[2], u.light, 64);
        if (o[3] >= 0) std::memcpy(b + o[3], u.sh, 64);
        if (o[4] >= 0) std::memcpy(b + o[4], u.eye, 16);
        if (o[5] >= 0) std::memcpy(b + o[5], u.vd, 16);
        if (o[6] >= 0) std::memcpy(b + o[6], u.base, 16);
        if (o[7] >= 0) std::memcpy(b + o[7], u.full, 16);
        if (zones && o[8] >= 0) std::memcpy(b + o[8], u.zone, 8 * 16 * 4);
        if (o[9] >= 0) std::memcpy(b + o[9], u.deform, 16);
        if (vfog && o[10] >= 0) std::memcpy(b + o[10], u.vfog, 16);
    }

    // ---- the check: the old writes against the image, both into scratch with one pattern ----
    float uni_a_[kUniMaxWords], uni_b_[kUniMaxWords];
    void uni_old_writes(float* buf, Prog& p, int kind, const float* src, const CarVU* cu, int m) {
        if (kind == kUniCarV) {
            car_set_v(buf, p, *cu, (m & 1) != 0, (m & 2) != 0);
            return;
        }
        const UniDesc& d = uni_desc(kind);
        for (int i = 0; i < d.n; ++i) {
            if (i == d.opt0 && !(m & 1)) continue;
            set(buf, p, d.name[i], src + d.src[i], d.len[i]);   // (draw_item's calls, in its order)
        }
    }
    void uni_cmp(Prog& p, const UniLay& l, int kind, const float* src, const CarVU* cu, int m) {
        const unsigned w = l.words;
        if (!w || w > kUniMaxWords) {
            ++uni_cmp_skip_;
            return;
        }
        std::memset(uni_a_, 0xA5, w * 4);
        std::memset(uni_b_, 0xA5, w * 4);
        uni_old_writes(uni_a_, p, kind, src, cu, m);
        uni_out(uni_b_, l, m);
        const unsigned bad = std::memcmp(uni_a_, uni_b_, w * 4) != 0;
        ++uni_cmp_n_;
        if (bad && !uni_cmp_bad_++) {
            std::printf("[b3gfx] RES-C1 uniform images frame %llu: a %s buffer (%u words) through its image DIFFERS from the old writes: "
                        "images off\n",
                        (unsigned long long)frames_, kind == kUniMeshV ? "mesh vertex" : kind == kUniMeshF ? "mesh fragment" : "car vertex", w);
            std::fflush(stdout);
            uni_on_ = false;
        }
    }

    // ---- the state across a mid-scene flush ----
    bool msfk_on_ = [] { const char* e = std::getenv("B3VITA_GPU_MSF_KEEP"); return !(e && *e == '0'); }();
    bool msfk_force_off_ = false;   // the self-test's reference
    bool msfk_failed_ = false;      // a flush check differed with the keep: off for the run
    bool msfk_checked_ = false;     // a flush check passed with the keep on
    std::uint64_t msfk_n_ = 0, msfk_last_ = 0;
    unsigned msfk_runs_ = 0, msfk_bad_ = 0;
    // live: only after the flush check passed (with the keep on in it); offscreen (the checks' passes): whenever on
    bool msfk_active() const { return msfk_on_ && !msfk_force_off_ && !msfk_failed_ && fast_ && (live_pass_ ? msf_state_ == 1 && msfk_checked_ : true); }
    // msf_tick's state_forget(): with the keep, only the uniform reuse and PRE's precomputed state
    void msfk_forget() {
        if (!msfk_active()) {
            state_forget();
            return;
        }
        ++msfk_n_;
        vu_ok_ = fu_ok_ = 0;   // (the next draw reserves a new default uniform buffer)
        ub_bound_ = nullptr;
        pre_scene();
    }
    // msf_check's verdict on its flushed pass (true: msf_check returns: a keep that differed is off, the flushes are
    // checked again without it 60 frames on)
    bool msfk_verdict(bool drawn, std::size_t differ, std::uint64_t used) {
        if (!msfk_on_ || msfk_force_off_ || msfk_failed_ || !fast_ || !drawn || !used) return false;
        if (differ) {
            msfk_failed_ = true;
            msf_next_ = frames_ + 60;
            std::printf("[b3gfx] RES-C1 flush state keep (B3VITA_GPU_MSF_KEEP 1) frame %llu: the flushed frame with the state kept DIFFERS (%zu bytes): "
                        "keep off, the flushes checked again without it\n",
                        (unsigned long long)frames_, differ);
            std::fflush(stdout);
            return true;
        }
        if (!msfk_checked_)
            std::printf("[b3gfx] RES-C1 flush state keep (B3VITA_GPU_MSF_KEEP 1) frame %llu: %llu flushes with the state kept: identical\n",
                        (unsigned long long)frames_, (unsigned long long)used);
        msfk_checked_ = true;
        return false;
    }

    // ---- the walk's prefetch ----
    const bool pf_on_ = [] { const char* e = std::getenv("B3VITA_GXM_PREFETCH"); return !(e && *e == '0'); }();
    void uni_pf(const DrawItem& it) {
        if (!pf_on_) return;
        const char* p = reinterpret_cast<const char*>(&it) + 2 * sizeof(DrawItem);   // (PLD: a hint; past the list's end it loads nothing)
        for (std::size_t k = 0; k < sizeof(DrawItem); k += 32) __builtin_prefetch(p + k);
    }

    // ---- the self-test's pairs and the 300-frame line ----
    template <class Pair> void uni_selftest(Pair&& pair) {
        if (uni_on_) pair("RES-C1 uniform images, B3VITA_GXM_UNI", uni_on_, false, &uni_n_[kUniMeshV], uni_runs_, uni_bad_);
        if (msfk_on_ && !msfk_failed_) pair("RES-C1 flush state keep, B3VITA_GPU_MSF_KEEP", msfk_force_off_, true, &msfk_n_, msfk_runs_, msfk_bad_);
    }
    std::uint64_t uni_last_n_[kUniKinds] = {}, uni_last_old_[kUniKinds] = {}, uni_last_bytes_ = 0, uni_last_runs_ = 0;
    void uni_line() {
        const double n = 300.0;
        std::uint64_t dn[kUniKinds], dold[kUniKinds], all = 0;
        for (int k = 0; k < kUniKinds; ++k) {
            dn[k] = uni_n_[k] - uni_last_n_[k];
            dold[k] = uni_old_[k] - uni_last_old_[k];
            all += dn[k];
            uni_last_n_[k] = uni_n_[k];
            uni_last_old_[k] = uni_old_[k];
        }
        const std::uint64_t db = uni_bytes_ - uni_last_bytes_, dr = uni_runs_n_ - uni_last_runs_;
        uni_last_bytes_ = uni_bytes_;
        uni_last_runs_ = uni_runs_n_;
        std::printf("[b3gfx] RES-C1 uniform images (B3VITA_GXM_UNI %d, UNI_CHECK %d) a frame: mesh vertex %.1f, mesh fragment %.1f, car vertex %.1f "
                    "(old writes %.1f / %.1f / %.1f); %.1f bytes and %.2f copies a buffer; %llu buffers checked (%llu not): %s; flush state kept "
                    "(B3VITA_GPU_MSF_KEEP %d) %.1f flushes a frame, %s; prefetch (B3VITA_GXM_PREFETCH) %d; %zu layouts\n",
                    uni_on_ ? 1 : 0, uni_check_, double(dn[0]) / n, double(dn[1]) / n, double(dn[2]) / n, double(dold[0]) / n, double(dold[1]) / n,
                    double(dold[2]) / n, all ? double(db) / double(all) : 0.0, all ? double(dr) / double(all) : 0.0,
                    (unsigned long long)uni_cmp_n_, (unsigned long long)uni_cmp_skip_,
                    uni_cmp_bad_ ? "DIFFER" : uni_cmp_n_ ? "identical" : "none checked", msfk_on_ ? 1 : 0, double(msfk_n_ - msfk_last_) / n,
                    msfk_failed_ ? "check failed (off)" : msfk_checked_ ? "checked identical" : "not checked yet (not live)", pf_on_ ? 1 : 0,
                    uni_lays_.size());
        msfk_last_ = msfk_n_;
    }
