// The opaque phase's alpha-tested draws at 960 (punch-through). Included inside GxmDevice (b3gfx_gxm.cpp). Hooks:
// scene_pass's phase 1 (g2_phase1), draw_item (g2_punch_swap, the pre-pass's blend key, the EQUAL depth), compile_variant /
// warm_allowed (the FV_ATONLY variants), selftest (g2_selftest), the 300-frame log (g2_line).
// Alpha-tested draws cost mostly through their discard on the PowerVR (each layer fully shaded where it passes depth).
// 1. B3VITA_GPU_PUNCH (0 = ALATE; 1 / 2; only where ALATE runs): each run's alpha-tested draws in two passes:
//      P: the same vertex program with mesh_f.cg's FV_ATONLY variant (alpha test and discard, no colour), depth written;
//      E: the draw as before with depth EQUAL and no depth write.
//    PUNCH 1: P before the run's plain draws; PUNCH 2: P after them. The same picture: after P the depth holds the nearest
//    surviving alpha-tested fragment, and E passes only there, in ALATE's order (P and E take the same vertex program).
//    A draw without a P variant yet is drawn in E as ALATE. Not with PRE, FRAMEUB or the replay. 3 = PUNCH 3
//    (b3gfx_gxm_gpu960.inc: E without its discard); g2_punch_ is the frame's value, g2_punch_env_ the env's.
// 2. B3VITA_GPU_ASORT=1: the run's alpha-tested draws front to back (nearest clip w of their box). With PUNCH: P only
//    (identical). Without: ALATE's draws sorted (a tie may go the other way).
// 3. B3VITA_GPU_CARMSK=1 (with the car variants): car_f.cg's CF_MSKBR (key + 0x10000): the reflected ray, sky reads and
//    gloss only where they change the pixel; elsewhere they add exactly 0. Identical.
// B3VITA_GXM_SELFTEST: ALATE against PUNCH alone, ASORT alone and both, byte for byte.
const int g2_punch_env_ = [] { const char* e = std::getenv("B3VITA_GPU_PUNCH"); return e && *e ? std::clamp(std::atoi(e), 0, 3) : 0; }();
int g2_punch_ = g2_punch_env_;
const bool g2_asort_ = [] { const char* e = std::getenv("B3VITA_GPU_ASORT"); return e && *e && *e != '0'; }();
bool g2_punch_off_ = false, g2_sort_off_ = false;   // the self-test's sides
int g2_pass_ = 0;                                   // draw_item: 0 normal, 1 the pre-pass (P), 2 the EQUAL pass (E)
static constexpr int kG2PunchF = 0x4800;            // + model x 2 + textured: mesh_f.cg FV_ATONLY (model 0 / 1 / 2)
static bool g2_punch_key(int key) { return key >= kG2PunchF && key < kG2PunchF + 6; }
const bool g2_carmsk_ = [] { const char* e = std::getenv("B3VITA_GPU_CARMSK"); return e && *e && *e != '0'; }();
bool g2_carmsk_off_ = false;
static constexpr int kG2CarMsk = 0x10000;           // + a car_f variant's key (car_var_key): CF_MSKBR
std::uint64_t g2_carmsk_n_ = 0;
bool g2_carmsk_live() const { return g2_carmsk_ && !g2_carmsk_off_ && carvar_ && fast_ && !carvar_force_off_; }
std::vector<std::uint32_t> g2a_, g2p_;              // the run's alpha-tested draws (list order) / P's order
std::vector<std::pair<double, std::uint32_t>> g2k_;
std::unordered_set<const DrawItem*> g2_failed_;     // P not drawn for these (E draws them as ALATE did; + PUNCH_AREA's gated)
std::uint64_t g2_scenes_ = 0, g2_runs_ = 0, g2_p_ = 0, g2_pfail_ = 0, g2_e_ = 0, g2_sorted_ = 0, g2_single_ = 0;
unsigned g2_st_runs_ = 0, g2_st_bad_ = 0;

bool g2_punch_ok() const { return !g2_punch_off_ && alate_on() && variants_ && ub_mode_ == 0 && !pre_live() && !rr_on_; }
bool g2_punch_live() const { return g2_punch_ > 0 && g2_punch_ok(); }
bool g2_sort_live() const { return g2_asort_ && !g2_sort_off_ && alate_on() && ub_mode_ == 0 && !pre_live() && !rr_on_; }

// compile_variant's FV_ATONLY form: mesh_f.cg with the draw's model, its alpha test and texture read, no fog
SceGxmProgram* g2_punch_compile(int key) {
    const int k = key - kG2PunchF;
    char defs[256];
    std::snprintf(defs, sizeof defs, "#define FV_MODEL %d\n#define FV_ATEST 1\n#define FV_FOG 0\n#define FV_SHARP 0\n#define FV_TEX %d\n#define FV_ATONLY 1\n%s",
                  k / 2, k & 1, atu_ && !frameub_ ? "#define FV_ATU 1\n" : "");
    const std::string src = std::string(defs) + kCg_mesh_f;
    char name[32];
    std::snprintf(name, sizeof name, "mesh_f_at%d.cg", k);
    return compile(name, src.c_str(), false);
}
// the start's requests (the race's alpha-tested draws: the track model, textured or not; the simple model)
void g2_request() {
    if (g2_punch_env_ > 0 || ab_is("PUNCH") || probe_lvl_ == 4)   // (probe 4's window 28 draws P alone)
        for (int k : {1 * 2 + 1, 1 * 2 + 0, 0}) request(false, kG2PunchF + k);
    if (g2_punch_env_ == 3 || probe_lvl_ == 4) g2_request_e();   // PUNCH 3: the E pass's FV_ATEST 0 variants
    if (hza_want_) hza_request();   // the CF_HZA car variants
    if (g2_carmsk_ && carvar_) {   // CARMSK: the env-pass car variants already asked for and the shipped list's, in their CF_MSKBR form
        std::vector<int> want;
        for (const auto& kv : fvars_)
            if (car_var_key(kv.first) && ((kv.first - kCarVarF) & 6) && !((kv.first - kCarVarF) & kG2CarMsk)) want.push_back(kv.first + kG2CarMsk);
        for (const WpeKey& w : kWpeList)
            if (!w.vertex && car_var_key(w.key) && ((w.key - kCarVarF) & 6) && !((w.key - kCarVarF) & kG2CarMsk)) want.push_back(w.key + kG2CarMsk);
        int n = 0;
        for (int k : want)
            if (!fvars_.count(k) && warm_allowed(false, k)) {
                request(false, k);
                ++n;
            }
        std::printf("[b3gfx] RES-G2 CARMSK: %d car_f variants requested at start in their CF_MSKBR form\n", n);
    }
}
// draw_item, pass P: the pre-pass's fragment variant in place of the draw's own; false: P not drawn for this draw (or the
// instanced run `run`): counted, and E draws it as before
bool g2_punch_swap(const DrawItem& it, Variant*& fv, Variant* vv, bool vtrimmed, float atst[4], const DrawItem* const* run, unsigned nrun) {
    const int model = int(it.shading);
    Variant* pv = nullptr;
    if (vv && fv && model >= 0 && model <= 2 && !is_line(it)) pv = variant(false, kG2PunchF + model * 2 + ((model == 1 || model == 2) && it.textured ? 1 : 0));
    if (pv && vtrimmed) {
        BlendKey bk;
        bk.mask = SCE_GXM_COLOR_MASK_NONE;
        if (!fragment_program(pv->prog, vv->prog, bk)) pv = nullptr;   // (no global change: this draw as ALATE)
    }
    if (!pv) {
        if (run && nrun > 1)
            for (unsigned k = 0; k < nrun; ++k) g2_failed_.insert(run[k]);
        else g2_failed_.insert(&it);
        ++g2_pfail_;
        return false;
    }
    fv = pv;
    if (model != 0) atest_range(it.gs_test, atst);   // (AOPQ may have proved the test away for the draw's own variant)
    g2_p_ += run && nrun > 1 ? nrun : 1;
    return true;
}
BlendKey g2_bk() const {
    BlendKey bk;
    bk.mask = SCE_GXM_COLOR_MASK_NONE;   // depth only
    return bk;
}
bool g2_failed(const DrawItem* p) const { return g2_failed_.count(p) != 0; }
// the draws of `order` with pass `pass` (E: the failed ones with 0), one at a time or through q_draw's instanced runs
// (P skips the draws in g2_failed_ (PUNCH_AREA's gated); plain_e: PUNCH 3's E without its discard)
void g2_draw(const FrameParams& fp, const Items& items, const float ld[3], const std::vector<std::uint32_t>& order, int pass, bool single,
             bool plain_e = false) {
    q_flush(fp, ld);
    g2_pass_ = pass;
    g2_m3_ = pass == 2 && plain_e;
    for (const std::uint32_t i : order) {
        const DrawItem& it = items[i];
        if (pass == 1 && !g2_failed_.empty() && g2_failed(&it)) continue;
        if (pass == 2) {
            const int want = g2_failed(&it) ? 0 : 2;
            if (want != g2_pass_) {
                q_flush(fp, ld);
                g2_pass_ = want;
            }
            g2_e_ += want == 2;
        }
        if (single) draw_item(fp, it, ld);
        else q_draw(fp, it, ld);
    }
    q_flush(fp, ld);
    g2_pass_ = 0;
    g2_m3_ = false;
    if (g2_st_scene_) st_set(0, 0);   // the stencil test off again (cars, lines, the rest of the scene)
}
// the nearest clip w of a draw (its position box's corners through the model and the camera; the origin without a box)
double g2_near(const FrameParams& fp, const DrawItem& it) {
    double c[4];
    w_row(fp.view_proj, it.model, c);
    const DB* d = draw_bounds(it);
    if (!d || !d->box) return c[3];
    double s = c[3];
    for (int j = 0; j < 3; ++j) s += std::min(c[j] * double(d->lo[j]), c[j] * double(d->hi[j]));
    return s;
}
// scene_pass's phase 1 with ALATE on (the loop there, with the run's alpha-tested draws handled here); false: not taken
template <class SkyFn>
bool g2_phase1(const FrameParams& fp, const Items& items, const float ld[3], bool skylate, const bool& sky_done, SkyFn&& draw_sky) {
    const bool ponly = p4_ponly_ && g2_punch_ok();   // probe 4's window 28 (P alone, no E)
    const int mode = ponly ? 2 : g2_punch_live() ? g2_punch_ : 0;
    const bool sort = g2_sort_live();
    if (!mode && !sort) return false;
    g2_next_id_ = 1;   // PUNCH 3 exact: ids unique in the scene (its stencil cleared to 0)
    g2_ids_.clear();
    const std::vector<std::uint32_t>& b = bucket_[1];
    std::uint32_t run = 0;
    std::size_t i = 0;
    while (i < b.size()) {
        std::size_t j = i;
        while (j < b.size() && sky_late_plain(items[b[j]])) ++j;
        g2a_.clear();
        for (std::size_t k = i; k < j; ++k)
            if (item_discards(items[b[k]])) g2a_.push_back(b[k]);
        if (skylate && !sky_done) run += std::uint32_t(j - i);
        g2p_ = g2a_;
        if (sort && g2a_.size() > 1) {
            g2k_.clear();
            for (std::size_t k = 0; k < g2a_.size(); ++k) g2k_.push_back({g2_near(fp, items[g2a_[k]]), std::uint32_t(k)});
            std::stable_sort(g2k_.begin(), g2k_.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
            for (std::size_t k = 0; k < g2k_.size(); ++k) g2p_[k] = g2a_[g2k_[k].second];
            g2_sorted_ += g2a_.size();
        }
        const bool reorder = mode && sort && g2a_.size() > 1;   // P and E in different orders: each draw on its own
        g2_single_ += reorder ? g2a_.size() : 0;
        g2_failed_.clear();
        if (mode == 3 && g2_area_ > 0.0)   // PUNCH_AREA: the small ones drawn as ALATE (in the E sequence, discard)
            for (const std::uint32_t q : g2a_)
                if (g2_px_area(fp, items[q]) < g2_area_) {
                    g2_failed_.insert(&items[q]);
                    ++g2_gated_;
                }
        if (mode == 1 && !g2a_.empty()) g2_draw(fp, items, ld, g2p_, 1, reorder);
        std::size_t a = 0;
        for (std::size_t k = i; k < j; ++k) {
            if (a < g2a_.size() && g2a_[a] == b[k]) {
                ++a;
                continue;
            }
            q_draw(fp, items[b[k]], ld);
            if (msf_scene_) msf_tick();
        }
        if (!g2a_.empty()) {
            if (mode == 2 || mode == 3) g2_draw(fp, items, ld, g2p_, 1, reorder);
            if (mode && !ponly) g2_draw(fp, items, ld, g2a_, 2, reorder, mode == 3);   // E: list order (PUNCH 3: without discard)
            else if (!mode) g2_draw(fp, items, ld, g2p_, 0, false);   // ASORT alone: ALATE's flush, sorted (window 28: nothing)
            alate_moved_ += g2a_.size();
            ++g2_runs_;
        }
        if (j < b.size()) {   // the run's end: the next car, line mesh or other draw that reads the frame
            if (skylate && !sky_done) {
                draw_sky();
                sky_run_ += run;
            }
            q_draw(fp, items[b[j]], ld);
            if (msf_scene_) msf_tick();
            ++j;
        }
        i = j;
    }
    ++alate_scenes_;
    ++g2_scenes_;
    if (skylate) {
        if (!sky_done) {
            draw_sky();
            sky_run_ += run;
        }
        sky_p1_ += b.size();
        sky_moved_ += bucket_[0].size();
        ++sky_scenes_;
    }
    return true;
}
// B3VITA_GXM_SELFTEST: ALATE as before against PUNCH alone, ASORT alone and both (each switch that is on), byte for byte
void g2_selftest(const FrameParams& fp, const Items& items) {
    if (g2_carmsk_ && carvar_) {   // CARMSK: the car variants without and with CF_MSKBR, the rest as live
        std::vector<std::uint8_t> s0, s1;
        const bool keep = g2_carmsk_off_;
        g2_carmsk_off_ = true;
        ++cs_epoch_;   // (car_select's memo: the choice changes)
        const bool c = draw_offscreen(kW, kH, fp, items, s0);
        g2_carmsk_off_ = false;
        ++cs_epoch_;
        const std::uint64_t m0 = g2_carmsk_n_;
        const bool d = draw_offscreen(kW, kH, fp, items, s1);
        g2_carmsk_off_ = keep;
        ++cs_epoch_;
        std::size_t sd = 0;
        for (std::size_t k = 0; c && d && k < s0.size() && k < s1.size(); ++k) sd += s0[k] != s1[k];
        ++g2_st_runs_;
        if (sd || !c || !d) ++g2_st_bad_;
        std::printf("[b3gfx] RES-G2 selftest frame %llu (carmsk, B3VITA_GPU_CARMSK 1): %llu car parts through CF_MSKBR: %s (%zu bytes differ; %u of %u "
                    "checks bad)\n",
                    (unsigned long long)frames_, (unsigned long long)(g2_carmsk_n_ - m0), !c || !d ? "NOT CHECKED" : sd ? "DIFFER" : "identical", sd,
                    g2_st_bad_, g2_st_runs_);
    }
    if (g2_punch_env_ <= 0 && !g2_asort_) return;
    const int pk = g2_punch_, stk = g2_st_;   // the frame's values (B3VITA_GPU_AB) put back after
    g2_punch_ = g2_punch_env_;
    const bool p0 = g2_punch_off_, s0 = g2_sort_off_;
    std::vector<std::uint8_t> ref, got;
    g2_punch_off_ = g2_sort_off_ = true;
    const bool c = draw_offscreen(kW, kH, fp, items, ref);
    struct Side { bool punch, sort; const char* name; };
    static const Side kSides[] = {{true, false, "punch alone"}, {false, true, "sort alone"}, {true, true, "punch + sort"}};
    char buf[512];
    int at = 0;
    bool bad = false;
    for (const Side& s : kSides) {
        if ((s.punch && g2_punch_ <= 0) || (s.sort && !g2_asort_)) continue;
        if (s.punch && g2_punch_ == 3) continue;   // (PUNCH 3's two forms below)
        g2_punch_off_ = !s.punch;
        g2_sort_off_ = !s.sort;
        const std::uint64_t p0n = g2_p_, f0n = g2_pfail_;
        const bool d = draw_offscreen(kW, kH, fp, items, got);
        std::size_t sd = 0, px = 0;
        for (std::size_t k = 0; c && d && k + 3 < ref.size() && k + 3 < got.size(); k += 4) {
            const std::size_t n = (ref[k] != got[k]) + (ref[k + 1] != got[k + 1]) + (ref[k + 2] != got[k + 2]) + (ref[k + 3] != got[k + 3]);
            sd += n;
            px += n != 0;
        }
        // PUNCH must be identical; ASORT alone may differ at ties between alpha-tested draws (equivalent)
        if (!c || !d || (s.punch && !s.sort && sd)) bad = true;
        if (at < int(sizeof buf) - 160)
            at += std::snprintf(buf + at, sizeof buf - std::size_t(at), " %s: %s (%zu bytes / %zu pixels differ; P %llu draws, %llu not drawn);", s.name,
                                !c || !d ? "NOT CHECKED" : sd ? "DIFFER" : "identical", sd, px, (unsigned long long)(g2_p_ - p0n),
                                (unsigned long long)(g2_pfail_ - f0n));
    }
    if (g2_punch_ == 3)   // PUNCH 3: the cheap form (may differ at coplanar ties) and the exact one (identical expected)
        for (int st = 0; st < 2; ++st) {
            if (st == 1 && st_surfs_.empty()) {
                if (at < int(sizeof buf) - 80) at += std::snprintf(buf + at, sizeof buf - std::size_t(at), " punch3 exact: NOT CHECKED (no stencil surface);");
                continue;
            }
            g2_punch_off_ = false;
            g2_sort_off_ = true;
            g2_st_ = st;
            const std::uint64_t nd0 = g2_e_nd_, fb0 = g2_e_fb_;
            const bool d = draw_offscreen(kW, kH, fp, items, got);
            std::size_t sd = 0, px = 0;
            for (std::size_t k = 0; c && d && k + 3 < ref.size() && k + 3 < got.size(); k += 4) {
                const std::size_t n = (ref[k] != got[k]) + (ref[k + 1] != got[k + 1]) + (ref[k + 2] != got[k + 2]) + (ref[k + 3] != got[k + 3]);
                sd += n;
                px += n != 0;
            }
            if (!c || !d || (st == 1 && sd)) bad = true;
            if (at < int(sizeof buf) - 160)
                at += std::snprintf(buf + at, sizeof buf - std::size_t(at), " punch3 %s: %s (%zu bytes / %zu pixels differ; E %llu without discard, %llu with);",
                                    st ? "exact" : "cheap", !c || !d ? "NOT CHECKED" : sd ? "DIFFER" : "identical", sd, px,
                                    (unsigned long long)(g2_e_nd_ - nd0), (unsigned long long)(g2_e_fb_ - fb0));
        }
    g2_punch_off_ = p0;
    g2_sort_off_ = s0;
    g2_punch_ = pk;
    g2_st_ = stk;
    ++g2_st_runs_;
    if (bad) ++g2_st_bad_;
    if (!at) buf[0] = 0;
    std::printf("[b3gfx] RES-G2 selftest frame %llu (alpha-tested draws: ALATE as before against PUNCH %d / ASORT %d):%s %u of %u checks bad\n",
                (unsigned long long)frames_, g2_punch_env_, g2_asort_ ? 1 : 0, buf, g2_st_bad_, g2_st_runs_);
}
// the 300-frame log
void g2_line() {
    if (g2_carmsk_) std::printf("[b3gfx] RES-G2 car parts through CF_MSKBR (B3VITA_GPU_CARMSK 1) %.1f a frame\n", double(g2_carmsk_n_) / 300.0);
    g2_carmsk_n_ = 0;
    if (g2_punch_env_ <= 0 && !g2_asort_ && !ab_is("PUNCH")) return;
    const double sc = g2_scenes_ ? double(g2_scenes_) : 1.0;
    std::printf("[b3gfx] RES-G2 alpha-tested (B3VITA_GPU_PUNCH %d, ASORT %d): %llu scenes, %.1f runs with alpha-tested draws a scene; P %.1f "
                "draws a scene (%.1f not drawn: as ALATE), E %.1f; sorted %.1f, drawn one by one %.1f\n",
                g2_punch_env_, g2_asort_ ? 1 : 0, (unsigned long long)g2_scenes_, double(g2_runs_) / sc, double(g2_p_) / sc, double(g2_pfail_) / sc,
                double(g2_e_) / sc, double(g2_sorted_) / sc, double(g2_single_) / sc);
    if (g2_punch_env_ == 3 || ab_is("PUNCH"))   // PUNCH 3
        std::printf("[b3gfx] GPU-1 PUNCH3 (B3VITA_GPU_PUNCH3_STENCIL %d, PUNCH_AREA %.0f px; stencil surfaces %zu): a scene %.1f gated (as ALATE), E draws "
                    "%.1f without discard, %.1f with (fallback: no id / ids differ in a run / no stencil), %.1f P past id 255\n",
                    g2_st_env_, g2_area_, st_surfs_.size(), double(g2_gated_) / sc, double(g2_e_nd_) / sc, double(g2_e_fb_) / sc, double(g2_id_over_) / sc);
    g2_gated_ = g2_e_nd_ = g2_e_fb_ = g2_id_over_ = 0;
    g2_scenes_ = g2_runs_ = g2_p_ = g2_pfail_ = g2_e_ = g2_sorted_ = g2_single_ = 0;
}
