// ==== The submitter's per-draw cost: CARHOIST and PKT (each default 0, each exact) ====
// Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: car_emit, car_write_fu, uni_car_v, state_forget (the scene serial),
// pre_scene_key / pre_draw (b3gfx_gxm_pre.inc), selftest() and the 300-frame log.
// CARHOIST (B3VITA_GXM_CARHOIST=1): only the model matrix differs between one car's parts, so
//   - the fragment values (CarFU) are built once per car: a memo keyed by frame, scene (chs_scene_), FrameParams,
//     CarParams, fragment program and env choice; the compare with the context's values is skipped when they came from
//     this memo;
//   - each car program's vertex image remembers the sources it was laid from; a part with the same sources copies only
//     its model matrix.
//   B3VITA_GXM_CARHOIST_CHECK=<n> (default 300): every n-th frame each hoisted part is built fresh and compared; a
//   difference turns it off.
// PKT (B3VITA_GXM_PKT=1; turns PRE's records on too unless B3VITA_GXM_PRE=0): a record's slot is patched rather than
//   rewritten: the scene key is split in a vertex half and a fragment half, each with its own id, and only the maps of a
//   changed half are written. B3VITA_GXM_PKT_CHECK=<n> (default 300): every n-th frame patched slots are compared with a
//   fresh pre_values; a difference turns PKT off.

    // ---- CARHOIST ----
    bool carhoist_ = [] { const char* e = std::getenv("B3VITA_GXM_CARHOIST"); return e && *e == '1'; }();
    const int chs_check_ = [] { const char* e = std::getenv("B3VITA_GXM_CARHOIST_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 300; }();
    std::uint64_t chs_scene_ = 1;   // state_forget's count (a memo never outlives a scene)
    bool chs_live() const { return carhoist_ && carslim_on(); }
    bool chs_due() const { return chs_check_ > 0 && frames_ % std::uint64_t(chs_check_) == 0; }
    std::uint64_t chs_fbuilt_ = 0, chs_fmemo_ = 0, chs_fskip_ = 0, chs_vwhole_ = 0, chs_vmodel_ = 0, chs_cmp_n_ = 0, chs_cmp_bad_ = 0;
    std::uint64_t chs_used_ = 0;   // parts that took a memo or a model-only image (the self-test's count)
    unsigned chs_runs_ = 0, chs_bad_ = 0;   // the self-test's pair
    void chs_differs(const char* what) {
        if (!chs_cmp_bad_++) {
            std::printf("[b3gfx] L60 WP-5 CARHOIST frame %llu: a hoisted %s DIFFERS from a fresh build: CARHOIST off\n", (unsigned long long)frames_, what);
            std::fflush(stdout);
        }
        carhoist_ = false;
    }

    // the fragment values, once per car
    struct ChsFKey {
        std::uint64_t frame = ~0ull, scene = 0;
        const FrameParams* fp = nullptr;
        const CarParams* c = nullptr;
        const SceGxmFragmentProgram* f = nullptr;
        int env_mode = 0;
        bool env = false;
    };
    ChsFKey chs_fk_{};
    CarFU chs_g_{};
    std::uint32_t chs_ser_ = 0;       // the memo's serial (a new value each time chs_g_ changes)
    std::uint32_t chs_cfu_ser_ = 0;   // the serial of the memo last_cfu_ was written from (0: not from a memo)
    const CarFU& chs_fu(const FrameParams& fp, const CarSel& s, std::uint32_t& ser) {
        ChsFKey& k = chs_fk_;
        if (k.frame == frames_ && k.scene == chs_scene_ && k.fp == &fp && k.c == s.c && k.f == s.f && k.env_mode == s.env_mode && k.env == s.env) {
            ++chs_fmemo_;
            ++chs_used_;
            if (chs_due()) {
                CarFU g;
                car_vals_f(fp, s, g);
                ++chs_cmp_n_;
                if (std::memcmp(&g, &chs_g_, sizeof g) != 0) {
                    chs_differs("car fragment value set");
                    chs_g_ = g;
                    k.frame = ~0ull;
                    if (++chs_ser_ == 0) chs_ser_ = 1;
                    ser = 0;
                    return chs_g_;
                }
            }
            ser = chs_ser_;
            return chs_g_;
        }
        car_vals_f(fp, s, chs_g_);
        k.frame = frames_;
        k.scene = chs_scene_;
        k.fp = &fp;
        k.c = s.c;
        k.f = s.f;
        k.env_mode = s.env_mode;
        k.env = s.env;
        if (++chs_ser_ == 0) chs_ser_ = 1;
        ++chs_fbuilt_;
        ser = chs_ser_;
        return chs_g_;
    }
    // car_write_fu's compare: true when `g` equals last_cfu_ (skipped when last_cfu_ came from this memo)
    bool chs_fu_same(const CarFU& g, std::uint32_t ser) {
        if (ser && ser == chs_cfu_ser_) {
            ++chs_fskip_;
            if (chs_due()) {
                ++chs_cmp_n_;
                if (std::memcmp(&g, &last_cfu_, sizeof g) != 0) {
                    chs_differs("fragment compare");
                    return false;
                }
            }
            return true;
        }
        return std::memcmp(&g, &last_cfu_, sizeof g) == 0;
    }

    // the vertex image's sources, per car program (indexed by Prog::uni_lay)
    struct ChsVKey {
        std::uint64_t frame = ~0ull, scene = 0;
        const float *view_proj = nullptr, *light = nullptr, *sh = nullptr, *base = nullptr, *full = nullptr, *zone = nullptr, *vfog = nullptr;
        float eye[4] = {}, vd[4] = {}, deform[4] = {};
        int m = -1;
    };
    std::vector<ChsVKey> chs_vk_;
    float chs_img_[kUniMaxWords];
    static bool chs_vsame(const ChsVKey& k, const CarVU& u, int m) {
        return k.m == m && k.view_proj == u.view_proj && k.light == u.light && k.sh == u.sh && k.base == u.base && k.full == u.full &&
               k.zone == u.zone && k.vfog == u.vfog && std::memcmp(k.eye, u.eye, sizeof k.eye) == 0 && std::memcmp(k.vd, u.vd, sizeof k.vd) == 0 &&
               std::memcmp(k.deform, u.deform, sizeof k.deform) == 0;
    }
    // uni_car_v's lay: the model only when the image holds this car's other values, else whole (uni_car_lay)
    void chs_lay(const Prog& p, UniLay& l, const CarVU& u, bool zones, bool vfog) {
        const std::size_t li = std::size_t(p.uni_lay);
        if (chs_vk_.size() <= li) chs_vk_.resize(li + 1);
        ChsVKey& k = chs_vk_[li];
        const int m = (zones ? 1 : 0) | (vfog ? 2 : 0);
        if (!chs_live()) {
            k.frame = ~0ull;   // (the image laid without its sources noted)
            uni_car_lay(l, u, zones, vfog);
            return;
        }
        if (k.frame == frames_ && k.scene == chs_scene_ && chs_vsame(k, u, m)) {
            if (l.off[1] >= 0) std::memcpy(l.img.data() + l.off[1], u.model, 64);
            ++chs_vmodel_;
            ++chs_used_;
            if (chs_due() && l.words <= kUniMaxWords) {
                std::memcpy(chs_img_, l.img.data(), std::size_t(l.words) * 4);
                uni_car_lay(l, u, zones, vfog);
                ++chs_cmp_n_;
                if (std::memcmp(chs_img_, l.img.data(), std::size_t(l.words) * 4) != 0) {
                    chs_differs("car vertex image");
                    k.frame = ~0ull;
                }
            }
            return;
        }
        uni_car_lay(l, u, zones, vfog);
        ++chs_vwhole_;
        k.frame = frames_;
        k.scene = chs_scene_;
        k.view_proj = u.view_proj;
        k.light = u.light;
        k.sh = u.sh;
        k.base = u.base;
        k.full = u.full;
        k.zone = u.zone;
        k.vfog = u.vfog;
        std::memcpy(k.eye, u.eye, sizeof k.eye);
        std::memcpy(k.vd, u.vd, sizeof k.vd);
        std::memcpy(k.deform, u.deform, sizeof k.deform);
        k.m = m;
    }

    // ---- PKT ----
    bool pkt_on_ = [] { const char* e = std::getenv("B3VITA_GXM_PKT"); return e && *e == '1'; }();
    const int pkt_check_ = [] { const char* e = std::getenv("B3VITA_GXM_PKT_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 300; }();
    std::uint32_t pre_cidv_ = 0, pre_cidf_ = 0;   // the scene key's halves' ids (pre_scene_key)
    std::uint64_t pkt_patch_ = 0, pkt_vhalf_ = 0, pkt_fhalf_ = 0, pkt_whole_ = 0, pkt_cmp_n_ = 0, pkt_cmp_bad_ = 0;
    bool pkt_live() const { return pkt_on_; }
    bool pkt_due() const { return pkt_check_ > 0 && frames_ % std::uint64_t(pkt_check_) == 0; }
    // pre_scene_key's new key `k` against the last: which halves changed (every field is in one half)
    void pkt_halves(const PreSceneKey& k, const PreSceneKey& o, bool first) {
        const bool v = first || std::memcmp(k.vp, o.vp, sizeof k.vp) != 0 || std::memcmp(k.eye, o.eye, sizeof k.eye) != 0 ||
                       std::memcmp(k.right, o.right, sizeof k.right) != 0 || std::memcmp(k.sun, o.sun, sizeof k.sun) != 0 ||
                       std::memcmp(&k.line_far, &o.line_far, 4) != 0 || std::memcmp(&k.line_w, &o.line_w, 4) != 0 || k.w != o.w || k.h != o.h ||
                       k.nospec != o.nospec || std::memcmp(k.fog, o.fog, sizeof k.fog) != 0;   // (fog: the VFOG twins' vertex `vfog`)
        const bool f = first || std::memcmp(k.ld, o.ld, sizeof k.ld) != 0 || std::memcmp(k.fog, o.fog, sizeof k.fog) != 0 ||
                       std::memcmp(k.fogc, o.fogc, sizeof k.fogc) != 0 || k.has_fog != o.has_fog || std::memcmp(&k.fogtab, &o.fogtab, sizeof k.fogtab) != 0;
        if (v) ++pre_cidv_;
        if (f) ++pre_cidf_;
    }
    // the bytes of VUni / FUni pre_values takes from the scene (a map touching any is written with its half)
    static bool pkt_in(unsigned a, unsigned n, std::size_t lo, std::size_t len) { return a < lo + len && lo < a + n; }
    static bool pkt_vscene(const PreMap& m) {
        const unsigned a = m.src, n = unsigned(m.n) * 4;
        return pkt_in(a, n, offsetof(VUni, view_proj), 64) || pkt_in(a, n, offsetof(VUni, eye), 16) || pkt_in(a, n, offsetof(VUni, right), 16) ||
               pkt_in(a, n, offsetof(VUni, sun), 16) || pkt_in(a, n, offsetof(VUni, flags), 16) || pkt_in(a, n, offsetof(VUni, line), 16) ||
               pkt_in(a, n, offsetof(VUni, vfog), 16);
    }
    static bool pkt_fscene(const PreMap& m) {
        const unsigned a = m.src, n = unsigned(m.n) * 4;
        return pkt_in(a, n, offsetof(FUni, light), 16) || pkt_in(a, n, offsetof(FUni, fog), 16) || pkt_in(a, n, offsetof(FUni, fogc), 16);
    }
    // pre_draw's slot write for a slot already written for this record: only the changed halves' scene maps. false: a
    // GXM refusal (the caller leaves the records for this draw)
    bool pkt_patch(PreRec& r, int s, const FrameParams& fp, const float ld[3]) {
        const bool dv = r.slot_cidv[s] != pre_cidv_, df = r.slot_cidf[s] != pre_cidf_;
        ++pkt_patch_;
        if (dv || df) {
            VUni u;
            FUni g;
            pre_values(r, fp, ld, u, g);
            float* vub = reinterpret_cast<float*>(r.chunk + r.slot0 + unsigned(s) * r.slot_bytes + r.vub_at);
            float* fub = reinterpret_cast<float*>(r.chunk + r.slot0 + unsigned(s) * r.slot_bytes + r.fub_at);
            if (dv) {
                ++pkt_vhalf_;
                for (unsigned k = 0; k < r.nmv; ++k)
                    if (pkt_vscene(r.mv[k])) std::memcpy(vub + r.mv[k].dst, reinterpret_cast<const char*>(&u) + r.mv[k].src, std::size_t(r.mv[k].n) * 4);
            }
            if (df) {
                ++pkt_fhalf_;
                for (unsigned k = 0; k < r.nmf; ++k)
                    if (pkt_fscene(r.mf[k])) std::memcpy(fub + r.mf[k].dst, reinterpret_cast<const char*>(&g) + r.mf[k].src, std::size_t(r.mf[k].n) * 4);
                if (r.fog_unit >= 0 && fog_tab_ && sceGxmPrecomputedFragmentStateSetTexture(&r.fs[s], unsigned(r.fog_unit), fog_tab_) < 0) return false;
            }
            if (pkt_due()) {   // every mapped word as a whole write would leave it
                bool bad = false;
                for (unsigned k = 0; k < r.nmv && !bad; ++k)
                    bad = std::memcmp(vub + r.mv[k].dst, reinterpret_cast<const char*>(&u) + r.mv[k].src, std::size_t(r.mv[k].n) * 4) != 0;
                for (unsigned k = 0; k < r.nmf && !bad; ++k)
                    bad = std::memcmp(fub + r.mf[k].dst, reinterpret_cast<const char*>(&g) + r.mf[k].src, std::size_t(r.mf[k].n) * 4) != 0;
                ++pkt_cmp_n_;
                if (bad) {
                    if (!pkt_cmp_bad_++) {
                        std::printf("[b3gfx] L60 WP-5 PKT frame %llu: a patched record slot DIFFERS from a whole write: PKT off\n", (unsigned long long)frames_);
                        std::fflush(stdout);
                    }
                    pkt_on_ = false;
                    for (unsigned k = 0; k < r.nmv; ++k)
                        std::memcpy(vub + r.mv[k].dst, reinterpret_cast<const char*>(&u) + r.mv[k].src, std::size_t(r.mv[k].n) * 4);
                    for (unsigned k = 0; k < r.nmf; ++k)
                        std::memcpy(fub + r.mf[k].dst, reinterpret_cast<const char*>(&g) + r.mf[k].src, std::size_t(r.mf[k].n) * 4);
                    if (r.fog_unit >= 0 && fog_tab_ && sceGxmPrecomputedFragmentStateSetTexture(&r.fs[s], unsigned(r.fog_unit), fog_tab_) < 0) return false;
                }
            }
        }
        r.slot_cidv[s] = pre_cidv_;
        r.slot_cidf[s] = pre_cidf_;
        return true;
    }

    // ---- the self-test's pair and the 300-frame line ----
    template <class Pair> void wp5_selftest(Pair&& pair) {
        if (carhoist_) pair("L60 WP-5 CARHOIST car uniforms, B3VITA_GXM_CARHOIST", carhoist_, false, &chs_used_, chs_runs_, chs_bad_);
    }
    std::uint64_t wp5_last_[9] = {};
    void wp5_line() {
        if (!carhoist_ && !pkt_on_ && !chs_cmp_bad_ && !pkt_cmp_bad_ && !chs_fbuilt_ && !pkt_patch_) return;
        const std::uint64_t now[9] = {chs_fbuilt_, chs_fmemo_, chs_fskip_, chs_vwhole_, chs_vmodel_, pkt_patch_, pkt_vhalf_, pkt_fhalf_, pkt_whole_};
        double d[9];
        for (int i = 0; i < 9; ++i) {
            d[i] = double(now[i] - wp5_last_[i]) / 300.0;
            wp5_last_[i] = now[i];
        }
        std::printf("[b3gfx] L60 WP-5 (CARHOIST %d, PKT %d) a frame: car fragment values built %.1f, memo %.1f (compares skipped %.1f); car vertex "
                    "images laid whole %.1f, model only %.1f; PKT slots patched %.1f (vertex half %.1f, fragment half %.1f; whole writes %.1f); "
                    "checked: car %llu (CARHOIST_CHECK %d), slots %llu (PKT_CHECK %d): %s\n",
                    carhoist_ ? 1 : 0, pkt_on_ ? 1 : 0, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], (unsigned long long)chs_cmp_n_, chs_check_,
                    (unsigned long long)pkt_cmp_n_, pkt_check_, chs_cmp_bad_ || pkt_cmp_bad_ ? "DIFFER" : chs_cmp_n_ || pkt_cmp_n_ ? "identical" : "none checked");
    }
