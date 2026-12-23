// The 960 x 544 race GPU's measurement tools and levers. Included inside GxmDevice (b3gfx_gxm.cpp). Every switch here
// defaults off.
// B3VITA_GPU_AB=<switch>: a frame-parity A/B. Even frames draw with B3VITA_GPU_AB_A=<value> (default: the switch's off),
//   odd frames with the switch's own env; the GPU time, fragment work, vertex tail and draw_frame CPU are summed by parity
//   and over adjacent pairs. Switches read per frame (gpu960_frame): NOOP (the |A-B| floor), PUNCH, PUNCH3_STENCIL,
//   MSFLUSH, MIPNEAREST, CARHZA.
// Probe 4 windows 26-28: 26 alpha-tested draws without discard, 27 alpha-tested draws reading the white texture, 28 the
//   punch pre-pass alone.
// PUNCH 3 (B3VITA_GPU_PUNCH=3, b3gfx_gxm_punch.inc): PUNCH 2's order with the E pass without its discard (depth EQUAL, no
//   write), so E is hidden-surface removed. B3VITA_GPU_PUNCH3_STENCIL=1 (the exact form): P writes a per-scene id 1..255
//   into a stencil, E tests stencil EQUAL, so E lands only where its own P fragment survived; past id 255 E keeps its
//   discard. B3VITA_GPU_PUNCH_AREA=<px> (default 4096; 0 = all): only draws covering that many pixels take P / E.
// B3VITA_GPU_MIPNEAREST=1: the 3D's textures sampled with the nearest mip (not trilinear): a visible change.
// The per-triangle alpha census (B3VITA_GPU_CLASSLOG frames): the share of alpha-tested area whose own UV box proves the
//   test passes. Log only.
// B3VITA_GPU_PALMIP=1: a chain whose given levels fit 256 colours gets its generated levels snapped to that palette, so
//   the chain is P8; the given levels bit-exact, the alpha proofs from the snapped texels. Equivalent to the eye.
// B3VITA_GPU_CARHZA=1 (b3gfx_gxm_carhza.inc): car_f.cg's horizon sample read from the env sky fetch's alpha.
// B3VITA_GPU_MSFLUSH=<n> is read per frame (A/B-switchable); B3VITA_GPU_MSFLUSH_SKY=1: the sky's draws tick it too.

// ---- the A/B harness ----
const std::string ab_name_ = [] { const char* e = std::getenv("B3VITA_GPU_AB"); return std::string(e && *e ? e : ""); }();
const char* const ab_a_txt_ = [] { const char* e = std::getenv("B3VITA_GPU_AB_A"); return e && *e ? e : nullptr; }();
const bool ab_on_ = !ab_name_.empty();
int ab_par_ = 0;          // this frame's parity: 0 = the A side, 1 = the B side (set at the frame's start)
int ab_noop_ = 0;         // NOOP: read and ignored
bool ab_is(const char* n) const { return ab_on_ && ab_name_ == n; }
int ab_int(const char* n, int a_default, int b) const {
    if (!ab_is(n) || ab_par_) return b;
    return ab_a_txt_ ? std::atoi(ab_a_txt_) : a_default;
}
struct AbAcc {
    std::atomic<std::uint64_t> n{0}, gpu{0}, gmax{0}, frag{0}, tail{0}, pn{0}, pgpu{0}, pfrag{0}, ptail{0};
};
AbAcc ab_acc_[2];
std::uint64_t ab_cpu_[2] = {}, ab_cpu_n_[2] = {};   // draw_frame CPU per parity (render thread)
// the GPU watch thread's own state (only it touches these)
std::uint64_t abw_frag_ = 0, abw_tail_ = 0;
struct AbLast { bool ok = false; std::uint32_t fr = 0; std::uint8_t ab = 0; std::uint64_t gpu = 0, frag = 0, tail = 0; } abw_last_;
void abw_frame(std::uint8_t ab, std::uint32_t fr, std::uint64_t gpu) {   // gpu_watch: a frame's GPU time is in
    const int s = ab & 1;
    AbAcc& a = ab_acc_[s];
    a.n.fetch_add(1, std::memory_order_relaxed);
    a.gpu.fetch_add(gpu, std::memory_order_relaxed);
    a.frag.fetch_add(abw_frag_, std::memory_order_relaxed);
    a.tail.fetch_add(abw_tail_, std::memory_order_relaxed);
    if (gpu > a.gmax.load(std::memory_order_relaxed)) a.gmax.store(gpu, std::memory_order_relaxed);
    if (abw_last_.ok && fr == abw_last_.fr + 1 && s != abw_last_.ab) {   // a pair (non-overlapping: the next frame starts anew)
        AbAcc& o = ab_acc_[abw_last_.ab];
        a.pn.fetch_add(1, std::memory_order_relaxed);
        a.pgpu.fetch_add(gpu, std::memory_order_relaxed);
        a.pfrag.fetch_add(abw_frag_, std::memory_order_relaxed);
        a.ptail.fetch_add(abw_tail_, std::memory_order_relaxed);
        o.pn.fetch_add(1, std::memory_order_relaxed);
        o.pgpu.fetch_add(abw_last_.gpu, std::memory_order_relaxed);
        o.pfrag.fetch_add(abw_last_.frag, std::memory_order_relaxed);
        o.ptail.fetch_add(abw_last_.tail, std::memory_order_relaxed);
        abw_last_.ok = false;
    } else abw_last_ = AbLast{true, fr, std::uint8_t(s), gpu, abw_frag_, abw_tail_};
    abw_frag_ = abw_tail_ = 0;
}
void ab_line() {
    if (!ab_on_) return;
    std::uint64_t n[2], g[2], mx[2], fr[2], tl[2], pn[2], pg[2], pf[2], pt[2];
    for (int s = 0; s < 2; ++s) {
        AbAcc& a = ab_acc_[s];
        n[s] = a.n.exchange(0);
        g[s] = a.gpu.exchange(0);
        mx[s] = a.gmax.exchange(0);
        fr[s] = a.frag.exchange(0);
        tl[s] = a.tail.exchange(0);
        pn[s] = a.pn.exchange(0);
        pg[s] = a.pgpu.exchange(0);
        pf[s] = a.pfrag.exchange(0);
        pt[s] = a.ptail.exchange(0);
    }
    auto ms = [](std::uint64_t ns, std::uint64_t k) { return k ? double(ns) / double(k) / 1e6 : 0.0; };
    const std::uint64_t p = std::min(pn[0], pn[1]);
    std::printf("[b3gfx] AB (B3VITA_GPU_AB %s, A %s / B the env's): GPU A %.2f / B %.2f ms (n %llu / %llu, max %.1f / %.1f); fragment A %.2f / "
                "B %.2f; vertex tail A %.2f / B %.2f; paired %llu: GPU A %.2f / B %.2f (B-A %+.2f), fragment A %.2f / B %.2f (B-A %+.2f), "
                "tail A %.2f / B %.2f (B-A %+.2f); draw_frame CPU A %.2f / B %.2f ms (B-A %+.2f)\n",
                ab_name_.c_str(), ab_a_txt_ ? ab_a_txt_ : "off", ms(g[0], n[0]), ms(g[1], n[1]), (unsigned long long)n[0], (unsigned long long)n[1],
                double(mx[0]) / 1e6, double(mx[1]) / 1e6, ms(fr[0], n[0]), ms(fr[1], n[1]), ms(tl[0], n[0]), ms(tl[1], n[1]), (unsigned long long)p,
                ms(pg[0], pn[0]), ms(pg[1], pn[1]), ms(pg[1], pn[1]) - ms(pg[0], pn[0]), ms(pf[0], pn[0]), ms(pf[1], pn[1]),
                ms(pf[1], pn[1]) - ms(pf[0], pn[0]), ms(pt[0], pn[0]), ms(pt[1], pn[1]), ms(pt[1], pn[1]) - ms(pt[0], pn[0]),
                ms(ab_cpu_[0], ab_cpu_n_[0]), ms(ab_cpu_[1], ab_cpu_n_[1]), ms(ab_cpu_[1], ab_cpu_n_[1]) - ms(ab_cpu_[0], ab_cpu_n_[0]));
    ab_cpu_[0] = ab_cpu_[1] = ab_cpu_n_[0] = ab_cpu_n_[1] = 0;
}

// ---- the per-frame switches (each frame's start, before probe 4's window: the window may override) ----
const int g2_st_env_ = [] {   // B3VITA_GPU_PUNCH3_STENCIL (0 cheap, 1 exact)
    const char* e = std::getenv("B3VITA_GPU_PUNCH3_STENCIL");
    return e && *e ? std::clamp(std::atoi(e), 0, 1) : 0;
}();
int g2_st_ = 0;
const bool mipnear_env_ = [] { const char* e = std::getenv("B3VITA_GPU_MIPNEAREST"); return e && *e == '1'; }();
bool mipnear_ = false;
const bool msf_sky_ = [] { const char* e = std::getenv("B3VITA_GPU_MSFLUSH_SKY"); return e && *e == '1'; }();
const int carhza_env_ = [] { const char* e = std::getenv("B3VITA_GPU_CARHZA"); return e && *e == '1' ? 1 : 0; }();
int carhza_ = 0;
bool p4_nodiscard_ = false, p4_atwhite_ = false, p4_ponly_ = false;   // probe 4 windows 26 / 27 / 28
void gpu960_frame() {
    ab_par_ = int(frames_ & 1);
    gpu960_values();
    p4_nodiscard_ = p4_atwhite_ = p4_ponly_ = false;
}
void gpu960_values() {   // the switches' values for the side ab_par_ names
    ab_noop_ = ab_int("NOOP", 0, 1);
    g2_punch_ = std::clamp(ab_int("PUNCH", 0, g2_punch_env_), 0, 3);
    g2_st_ = std::clamp(ab_int("PUNCH3_STENCIL", 0, g2_st_env_), 0, 1);
    msf_n_ = unsigned(std::max(0, ab_int("MSFLUSH", 128, int(msf_n_env_))));
    mipnear_ = ab_int("MIPNEAREST", 0, mipnear_env_ ? 1 : 0) != 0;
    carhza_ = ab_int("CARHZA", 0, carhza_env_);
    ats_bits_ = std::clamp(ab_int("ATSPLIT", 0, ats_bits_env_), 0, 3);
}
// B3VITA_GPU_PICDIFF=<n> (with B3VITA_GPU_AB): every n-th race frame drawn offscreen with the A and the B switches and
// compared; the first B3VITA_GPU_PICDIFF_DUMP (2) frames written to logs/picdiff_<frame>_a.raw / _b.raw (960 x 544 RGBA:
// vita/tools/raw2png.py). Not a timing item.
const int picdiff_ = [] { const char* e = std::getenv("B3VITA_GPU_PICDIFF"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
int picdiff_dumps_ = [] { const char* e = std::getenv("B3VITA_GPU_PICDIFF_DUMP"); return e && *e ? std::max(0, std::atoi(e)) : 2; }();
void gpu960_picdiff(const FrameParams& fp, const Items& items) {
    if (picdiff_ <= 0 || !ab_on_ || frames_ % std::uint64_t(picdiff_) != std::uint64_t(picdiff_ / 3)) return;
    std::size_t n3d = 0;
    bool car = false;
    for (const DrawItem& it : items)
        if (!it.overlay) {
            ++n3d;
            car = car || it.shading == Shading::kCar;
        }
    if (n3d < 300 || !car) return;
    const int keep = ab_par_;
    std::vector<std::uint8_t> a, b;
    ab_par_ = 0;
    gpu960_values();
    ++cs_epoch_;   // (car_select's memo: the choice may change)
    const bool ca = draw_offscreen(kW, kH, fp, items, a);
    ab_par_ = 1;
    gpu960_values();
    ++cs_epoch_;
    const bool cb = draw_offscreen(kW, kH, fp, items, b);
    ab_par_ = keep;
    gpu960_values();
    ++cs_epoch_;
    std::size_t bytes = 0, px = 0;
    int big = 0;
    double sum = 0.0;
    for (std::size_t k = 0; ca && cb && k + 3 < a.size() && k + 3 < b.size(); k += 4) {
        int n = 0;
        for (int c = 0; c < 4; ++c) {
            const int d = std::abs(int(a[k + c]) - int(b[k + c]));
            if (d) {
                ++n;
                sum += d;
                big = std::max(big, d);
            }
        }
        bytes += std::size_t(n);
        px += n != 0;
    }
    std::printf("[b3gfx] GPU-1 picture A/B (B3VITA_GPU_AB %s) frame %llu: %s %zu bytes / %zu pixels differ (%.2f%% of the frame), largest channel "
                "step %d, mean %.1f over the differing bytes\n",
                ab_name_.c_str(), (unsigned long long)frames_, !ca || !cb ? "NOT CHECKED" : "", bytes, px, 100.0 * double(px) / double(kW * kH), big,
                bytes ? sum / double(bytes) : 0.0);
    if (ca && cb && picdiff_dumps_ > 0) {
        --picdiff_dumps_;
        for (int s = 0; s < 2; ++s) {
            const std::string path = "ux0:data/burnout3/logs/picdiff_" + std::to_string(frames_) + (s ? "_b.raw" : "_a.raw");
            if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
                const std::vector<std::uint8_t>& v = s ? b : a;
                std::fwrite(v.data(), 1, v.size(), f);
                std::fclose(f);
            }
        }
        std::printf("[b3gfx] GPU-1 picture A/B: logs/picdiff_%llu_a.raw / _b.raw written (%dx%d RGBA)\n", (unsigned long long)frames_, int(kW), int(kH));
    }
    std::fflush(stdout);
}

// ---- PUNCH 3's exact form: depth surfaces with a stencil block only when it may be used ----
const bool st_want_ = g2_st_env_ > 0 || ab_name_ == "PUNCH3_STENCIL";
std::vector<const SceGxmDepthStencilSurface*> st_surfs_;   // the depth surfaces made with a stencil block
bool st_alloc_failed_ = false;
bool g2_st_scene_ = false;   // this scene's depth surface has a stencil block
int st_mode_ = -1;           // the context's stencil state as last set: -1 not known, 0 ALWAYS / KEEP, 1 P (REPLACE), 2 E (EQUAL)
unsigned st_ref_ = 0;
// a depth surface's init with (when wanted) a stencil block of dw x dh bytes: DF32_S8, background stencil 0
void ds_init(SceGxmDepthStencilSurface* ds, SceGxmDepthStencilSurfaceType type, unsigned dw, unsigned dh, void* depth, bool cdram, Block* sblk) {
    void* sten = nullptr;
    if (st_want_ && sblk && !st_alloc_failed_) {
        GpuTag gt_mem1_stencil(kGpuTagStencil);   // the census's tag
        const bool ok = cdram ? gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, dw * dh, (SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE), *sblk) ||
                                    gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, dw * dh, (SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE), *sblk)
                              : gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, dw * dh, (SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE), *sblk);
        if (ok) sten = sblk->base;
        else {
            st_alloc_failed_ = true;
            std::printf("[b3gfx] GPU-1 PUNCH3 exact form: no memory for a %u KB stencil block: the cheap form's fallback (E with discard)\n",
                        dw * dh / 1024);
        }
    }
    if (!sten || sceGxmDepthStencilSurfaceInit(ds, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32_S8, type, dw, depth, sten) < 0) {
        if (sten) std::printf("[b3gfx] GPU-1 PUNCH3 exact form: DF32_S8 surface REFUSED: DF32 as before\n");
        sceGxmDepthStencilSurfaceInit(ds, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, type, dw, depth, nullptr);
        sceGxmDepthStencilSurfaceSetBackgroundDepth(ds, 0.0f);
        return;
    }
    sceGxmDepthStencilSurfaceSetBackgroundDepth(ds, 0.0f);
    sceGxmDepthStencilSurfaceSetBackgroundStencil(ds, 0);
    st_surfs_.push_back(ds);
}
bool ds_stencil(const SceGxmDepthStencilSurface* d) const {
    if (!d) return false;
    for (const SceGxmDepthStencilSurface* p : st_surfs_)
        if (p == d || std::memcmp(p, d, sizeof *d) == 0) return true;   // (a copy of one: low_.ds = ds_)
    return false;
}
void st_set(int m, unsigned ref) {
    if (m == st_mode_ && (m == 0 || ref == st_ref_)) return;
    if (m != st_mode_) {
        const SceGxmStencilFunc f = m == 2 ? SCE_GXM_STENCIL_FUNC_EQUAL : SCE_GXM_STENCIL_FUNC_ALWAYS;
        const SceGxmStencilOp pass = m == 1 ? SCE_GXM_STENCIL_OP_REPLACE : SCE_GXM_STENCIL_OP_KEEP;
        const unsigned char wm = m == 2 ? 0x00 : 0xFF;
        sceGxmSetFrontStencilFunc(ctx_, f, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, pass, 0xFF, wm);
        sceGxmSetBackStencilFunc(ctx_, f, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP, pass, 0xFF, wm);
    }
    sceGxmSetFrontStencilRef(ctx_, ref);
    sceGxmSetBackStencilRef(ctx_, ref);
    st_mode_ = m;
    st_ref_ = ref;
}
void st_reassert() {   // after a mid-scene flush (the state cache forgotten): the stencil state set again
    if (!g2_st_scene_) return;
    const int m = st_mode_ < 0 ? 0 : st_mode_;
    const unsigned r = st_ref_;
    st_mode_ = -1;
    st_set(m, r);
}
// PUNCH 3's per-scene state
bool g2_m3_ = false;                                        // drawing PUNCH 3's E pass
int g2_e_ref_ = -1;                                         // this E draw's stencil id (-1: no stencil test)
unsigned g2_next_id_ = 1;
std::unordered_map<const DrawItem*, std::uint8_t> g2_ids_;  // P's id per draw (0: past 255)
std::uint64_t g2_gated_ = 0, g2_e_nd_ = 0, g2_e_fb_ = 0, g2_id_over_ = 0;
const double g2_area_ = [] { const char* e = std::getenv("B3VITA_GPU_PUNCH_AREA"); return e && *e ? std::max(0.0, std::atof(e)) : 4096.0; }();
// draw_item, pass E: true = this draw goes without its discard (PUNCH 3), g2_e_ref_ its stencil id or -1
bool g2_e_plain(const DrawItem& it, const DrawItem* const* run, unsigned nrun) {
    g2_e_ref_ = -1;
    if (!g2_m3_) return false;
    if (!g2_st_) {   // the cheap form: depth EQUAL alone
        ++g2_e_nd_;
        return true;
    }
    if (!g2_st_scene_) { ++g2_e_fb_; return false; }
    auto f = g2_ids_.find(&it);
    if (f == g2_ids_.end() || f->second == 0) { ++g2_e_fb_; return false; }
    for (unsigned k = 1; k < nrun; ++k) {
        auto g = g2_ids_.find(run[k]);
        if (g == g2_ids_.end() || g->second != f->second) { ++g2_e_fb_; return false; }
    }
    g2_e_ref_ = f->second;
    ++g2_e_nd_;
    return true;
}
// draw_item, right before the draw: the stencil state of this draw (stencil scenes only)
void g2_stencil_draw(const DrawItem& it, const DrawItem* const* run, unsigned nrun) {
    if (g2_pass_ == 1 && g2_st_) {   // P: a fresh id (0 past 255: written as 0, never matched)
        std::uint8_t id = 0;
        if (g2_next_id_ <= 255) id = std::uint8_t(g2_next_id_++);
        else ++g2_id_over_;
        g2_ids_[&it] = id;
        for (unsigned k = 0; k < nrun; ++k) g2_ids_[run[k]] = id;
        st_set(1, id);
    } else if (g2_pass_ == 2 && g2_e_ref_ > 0) st_set(2, unsigned(g2_e_ref_));
    else st_set(0, 0);
}
// the draw's projected position box in pixels of the current scene (large when not known or crossing the eye plane)
double g2_px_area(const FrameParams& fp, const DrawItem& it) {
    const DB* d = draw_bounds(it);
    if (!d || !d->box) return 1e30;
    float M[16];   // column-major view_proj x model
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += fp.view_proj[k * 4 + r] * it.model[c * 4 + k];
            M[c * 4 + r] = s;
        }
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int k = 0; k < 8; ++k) {
        const float p[3] = {k & 1 ? d->hi[0] : d->lo[0], k & 2 ? d->hi[1] : d->lo[1], k & 4 ? d->hi[2] : d->lo[2]};
        const float cx = M[0] * p[0] + M[4] * p[1] + M[8] * p[2] + M[12], cy = M[1] * p[0] + M[5] * p[1] + M[9] * p[2] + M[13];
        const float cw = M[3] * p[0] + M[7] * p[1] + M[11] * p[2] + M[15];
        if (!(cw > 1e-3f)) return 1e30;
        x0 = std::min(x0, cx / cw);
        x1 = std::max(x1, cx / cw);
        y0 = std::min(y0, cy / cw);
        y1 = std::max(y1, cy / cw);
    }
    x0 = std::clamp(x0, -1.0f, 1.0f);
    x1 = std::clamp(x1, -1.0f, 1.0f);
    y0 = std::clamp(y0, -1.0f, 1.0f);
    y1 = std::clamp(y1, -1.0f, 1.0f);
    return double(x1 - x0) * 0.5 * cur_w_ * double(y1 - y0) * 0.5 * cur_h_;
}
// the E pass's variants (each alpha-tested model's FV_ATEST 0 form) asked for at the start
void g2_request_e() {
    static const int kKeys[] = {0x00, 0x10, 0x11, 0x14, 0x15, 0x20, 0x21};
    int n = 0;
    for (int k : kKeys) {
        if (!fvars_.count(k) && warm_allowed(false, k)) { request(false, k); ++n; }
        if ((k & 4) && fogalu_ && !fvars_.count(k | 0x80) && warm_allowed(false, k | 0x80)) { request(false, k | 0x80); ++n; }
    }
    std::printf("[b3gfx] GPU-1 PUNCH3: %d FV_ATEST 0 mesh_f variants requested at start (the E pass's)\n", n);
}

// ---- probe windows 26-28's names (b3gfx_gxm.cpp p4_name) ----
static const char* gpu960_p4_name(int w) {
    switch (w) {
        case 26: return "alpha-tested drawn without discard (holes filled)";
        case 27: return "alpha-tested, discard kept, texture 1x1 alpha-255";
        case 28: return "PUNCH P only, no E (alpha-tested colour not drawn)";
        default: return "?";
    }
}

// ---- the 3D's sampling with the nearest mip ----
std::uint64_t mipnear_n_ = 0;   // 3D draws / car parts bound that way (log window)

// ---- the per-triangle alpha census (class_log's frames) ----
// the atest_passes rule with the triangle's bounds: tex_lo the smallest texel alpha its sampling can read, vmin its
// vertices' smallest alpha
bool at_rule(const DrawItem& it, int model, unsigned test, bool textured, const float tint[4], const float params[4], int tex_lo, int vmin) const {
    const double tlo = textured || model == 0 ? std::max(0, tex_lo - 1) / 255.0 : 1.0;
    if (model == 0) {
        if (tint[3] < 0.0f || vmin < 0) return false;
        return double(std::max(0, vmin - 1)) / 255.0 * double(tint[3]) * tlo >= double(params[0]);
    }
    if (model == 1 && (it.track_type == 1 || it.track_type == 2)) return false;
    const unsigned atst = (test >> 1) & 7u, aref = (test >> 4) & 255u;
    if (atst != 5 && atst != 6) return false;
    double alo;
    if (it.instance[3] >= 0.0f) alo = double(it.instance[3]);
    else {
        if (vmin < 0) return false;
        alo = double(std::max(0, vmin - 1));
    }
    const double a = std::floor((textured ? tlo * alo : alo) - 1e-3);
    return atst == 5 ? a >= double(aref) : a > double(aref);
}
// the smallest texel alpha byte the sampling of `tx` can read over a UV box (-1: not known)
static int box_tex_lo(const Tex& tx, double u0, double u1, double v0, double v1, bool cu, bool cv, long& budget) {
    if (!tx.ag) return -1;
    int l = 255;
    for (const Tex::AlphaGrid::Level& L : tx.ag->lv) {
        int xr[4], yr[4];
        const int nx = tex_ranges(u0, u1, L.w, cu, xr), ny = tex_ranges(v0, v1, L.h, cv, yr);
        if (!nx || !ny) return -1;
        for (int a = 0; a < ny; ++a)
            for (int b = 0; b < nx; ++b) {
                const int by0 = yr[2 * a] >> 2, by1 = yr[2 * a + 1] >> 2, bx0 = xr[2 * b] >> 2, bx1 = xr[2 * b + 1] >> 2;
                budget -= long(by1 - by0 + 1) * long(bx1 - bx0 + 1);
                if (budget < 0) return -1;
                for (int y = by0; y <= by1; ++y)
                    for (int x = bx0; x <= bx1; ++x) l = std::min(l, int(L.mn[std::size_t(y) * L.gw + x]));
            }
    }
    return l;
}
void aopq3_census(const FrameParams& fp, const Items& items, std::uint64_t rf) {
    struct Top { double a; std::uint32_t tex; int tw, th, model; bool inst; std::uint32_t tris; int alo, ahi; double prov; };
    std::vector<Top> top;
    std::uint64_t draws = 0, tris = 0, ptris = 0, nogrid_d = 0, unk_tris = 0;
    double area = 0.0, parea = 0.0, nogrid_a = 0.0;
    long budget = 4000000;   // grid blocks visited at most (a logged frame)
    for (const DrawItem& it : items) {
        if (it.overlay || !it.index_count || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) continue;
        if (!item_discards(it)) continue;
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (!vb.mem || !ib.mem || std::size_t(it.first_index + it.index_count) * 4 > ib.cap) continue;
        const int model = int(it.shading);
        const unsigned test = it.gs_test;
        const bool game = it.shading != Shading::kSimple;
        const float aref = it.blend == Blend::kAlphaTest ? it.alpha_ref : 0.0f;
        const float tint[4] = {it.tint[0], it.tint[1], it.tint[2], game ? it.blend_fix : it.tint[3]};
        const float params[4] = {aref, it.lighting, 0.0f, float(model)};
        const bool textured = (model == 1 || model == 2) && it.textured;
        Tex& tx = it.texture < textures_.size() ? textures_[it.texture] : white_;
        const bool cu = it.effect && it.clamp_uv, cv = cu;
        const float scroll = model == 0 ? 0.0f : it.uv_scroll;
        float M[16];
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) {
                float s = 0.0f;
                for (int k = 0; k < 4; ++k) s += fp.view_proj[k * 4 + r] * it.model[c * 4 + k];
                M[c * 4 + r] = s;
            }
        const std::uint32_t* x = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
        const Vertex* vv = static_cast<const Vertex*>(vb.mem);
        const std::size_t nv = vb.cap / sizeof(Vertex);
        double da = 0.0, dpa = 0.0;
        std::uint32_t dt = 0;
        int alo = 255, ahi = 0;
        for (std::uint32_t i = 0; i + 2 < it.index_count; i += 3) {
            float sx[3], sy[3];
            double u0 = 1e30, u1 = -1e30, v0 = 1e30, v1 = -1e30;
            int vm = 255;
            bool ok = true, vis = true;
            for (int j = 0; j < 3; ++j) {
                const std::uint32_t q = x[i + std::uint32_t(j)];
                if (q >= nv) { ok = false; break; }
                const Vertex& V = vv[q];
                const float* p = V.pos;
                const float cx = M[0] * p[0] + M[4] * p[1] + M[8] * p[2] + M[12], cy = M[1] * p[0] + M[5] * p[1] + M[9] * p[2] + M[13];
                const float cw = M[3] * p[0] + M[7] * p[1] + M[11] * p[2] + M[15];
                if (!(cw > 1e-3f)) vis = false;
                else {
                    sx[j] = std::clamp(cx / cw, -1.0f, 1.0f);
                    sy[j] = std::clamp(cy / cw, -1.0f, 1.0f);
                }
                u0 = std::min(u0, double(V.uv[0]));
                u1 = std::max(u1, double(V.uv[0]));
                v0 = std::min(v0, double(V.uv[1]));
                v1 = std::max(v1, double(V.uv[1]));
                vm = std::min(vm, int((V.rgba >> 24) & 255u));
            }
            if (!ok) break;
            ++dt;
            const double a = vis ? 0.5 * std::fabs(double((sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]))) / 4.0 : 0.0;
            da += a;
            int tl = 255;
            if (textured || model == 0) tl = box_tex_lo(tx, u0 + scroll, u1 + scroll, v0, v1, cu, cv, budget);
            if (tl < 0) {
                ++unk_tris;
                continue;
            }
            alo = std::min(alo, tl);
            ahi = std::max(ahi, tl);
            if (at_rule(it, model, test, textured, tint, params, tl, vm)) {
                ++ptris;
                dpa += a;
            }
        }
        ++draws;
        tris += dt;
        area += da;
        parea += dpa;
        if (!tx.ag && (textured || model == 0)) {
            ++nogrid_d;
            nogrid_a += da;
        }
        top.push_back(Top{da, it.texture, tx.w, tx.h, model, it.instance[3] >= 0.0f, dt, alo, ahi, da > 0 ? dpa / da : 0.0});
    }
    if (!draws) return;
    std::sort(top.begin(), top.end(), [](const Top& p, const Top& q) { return p.a > q.a; });
    std::string line;
    char buf[200];
    for (std::size_t k = 0; k < top.size() && k < 10; ++k) {
        const Top& t = top[k];
        std::snprintf(buf, sizeof buf, "%s tex %u %dx%d m%d %s %u t %.3f scr tri-alpha %d..%d provable %.0f%%", k ? ";" : "", t.tex, t.tw, t.th, t.model,
                      t.inst ? "inst" : "static", t.tris, t.a, t.alo, t.ahi, 100.0 * t.prov);
        line += buf;
    }
    std::printf("[b3gfx] AOPQ3 census (GPU-1 L3) race frame %llu: alpha-tested keeping discard %llu draws, %.1f k triangles, %.2f screens; per-triangle "
                "provable %.1f%% of the area, %.1f%% of the triangles (%llu triangles not known: budget / grid); %llu draws without an alpha grid "
                "(%.2f screens) | top 10 by area:%s\n",
                (unsigned long long)rf, (unsigned long long)draws, double(tris) / 1e3, area, area > 0 ? 100.0 * parea / area : 0.0,
                tris ? 100.0 * double(ptris) / double(tris) : 0.0, (unsigned long long)unk_tris, (unsigned long long)nogrid_d, nogrid_a, line.c_str());
}

// ---- palette-closed generated mips ----
const bool palmip_ = [] { const char* e = std::getenv("B3VITA_GPU_PALMIP"); return e && *e == '1'; }();
mutable std::atomic<std::uint64_t> palmip_chains_{0}, palmip_added_{0}, palmip_near_{0}, palmip_skip_{0};
// the generated levels [ng, n) of a chain (src[k] each its RGBA level, w >> k x h >> k; the generated ones point into
// the caller's own buffers) snapped to the palette of the given levels [0, ng): false = not done (over 256 colours)
bool palmip_snap(const std::vector<const std::uint8_t*>& src, int w, int h, int n, int ng) const {
    if (!palmip_ || ng >= n || ng < 1) return false;
    std::vector<std::uint32_t> pal;
    pal.reserve(256);
    std::unordered_map<std::uint32_t, int> at;
    for (int k = 0; k < ng; ++k) {
        const std::size_t m = std::size_t(std::max(1, w >> k)) * std::size_t(std::max(1, h >> k));
        const std::uint8_t* p = src[std::size_t(k)];
        for (std::size_t i = 0; i < m; ++i) {
            std::uint32_t c;
            std::memcpy(&c, p + i * 4, 4);
            if (at.emplace(c, int(pal.size())).second) {
                pal.push_back(c);
                if (pal.size() > 256) {
                    palmip_skip_.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
            }
        }
    }
    std::uint64_t added = 0, nearest = 0;
    for (int k = ng; k < n; ++k) {
        const std::size_t m = std::size_t(std::max(1, w >> k)) * std::size_t(std::max(1, h >> k));
        std::uint8_t* p = const_cast<std::uint8_t*>(src[std::size_t(k)]);   // (a generated level: the caller's own buffer)
        for (std::size_t i = 0; i < m; ++i) {
            std::uint32_t c;
            std::memcpy(&c, p + i * 4, 4);
            if (at.count(c)) continue;
            if (pal.size() < 256) {
                at.emplace(c, int(pal.size()));
                pal.push_back(c);
                ++added;
                continue;
            }
            const int r = int(c & 255u), g = int((c >> 8) & 255u), b = int((c >> 16) & 255u), a = int(c >> 24);
            long best = -1;
            std::uint32_t bc = pal[0];
            for (std::uint32_t q : pal) {
                const int dr = int(q & 255u) - r, dg = int((q >> 8) & 255u) - g, db = int((q >> 16) & 255u) - b, dA = int(q >> 24) - a;
                const long dd = 4L * dA * dA + long(dr) * dr + long(dg) * dg + long(db) * db;
                if (best < 0 || dd < best) {
                    best = dd;
                    bc = q;
                }
            }
            std::memcpy(p + i * 4, &bc, 4);
            ++nearest;
        }
    }
    palmip_chains_.fetch_add(1, std::memory_order_relaxed);
    palmip_added_.fetch_add(added, std::memory_order_relaxed);
    palmip_near_.fetch_add(nearest, std::memory_order_relaxed);
    return true;
}

// ---- the 300-frame line ----
void gpu960_line() {
    hza_line();
    ab_line();
    if (mipnear_env_ || ab_is("MIPNEAREST")) std::printf("[b3gfx] GPU-1 MIPNEAREST: %.1f 3D draws / car parts a frame with the nearest mip\n", double(mipnear_n_) / 300.0);
    mipnear_n_ = 0;
    if (palmip_ && frames_ % 3000 == 0)
        std::printf("[b3gfx] GPU-1 PALMIP: %llu chains' generated levels snapped to their given levels' palette (%llu colours added, %llu texels "
                    "to the nearest), %llu chains over 256 given colours\n",
                    (unsigned long long)palmip_chains_.load(), (unsigned long long)palmip_added_.load(), (unsigned long long)palmip_near_.load(),
                    (unsigned long long)palmip_skip_.load());
}
Block st_blk_main_, st_blk_low_;   // the stencil blocks (ds_ / low_.ds; the offscreen targets' in st_blk_off_)
std::deque<Block> st_blk_off_;

// ---- CARHZA (B3VITA_GPU_CARHZA=1; car_f.cg CF_HZA, variant key + kCarHza) ----
// car_f.cg's second env sky sample, used only as dot(hz, 0.6667), depends on the reflected direction alone: it is
// evaluated on the CPU at each env sky texel and stored halved in the alpha of a copy, so the shader reads it from the
// fetch it already makes. Equivalent to the eye. Remade only when the env texture, units or sun change; a ring of 4
// copies (written >= 3 frames after last use), at most 2 a frame. RGBA linear and P8 linear only.
static constexpr int kCarHza = 0x8000;
const bool hza_want_ = carhza_env_ > 0 || ab_name_ == "CARHZA";
bool hza_part_ = false;   // car_select: this part may take CF_HZA (cs_key's bit 20)
struct HzaSlot {
    Tex t;
    std::uint32_t env = 0xFFFFFFFFu, ver = 0;
    const void* src = nullptr;
    float key[8] = {};
    std::uint64_t used = 0;
    bool ok = false;
};
HzaSlot hza_[4];
unsigned hza_next_ = 0, hza_frame_builds_ = 0;
std::uint64_t hza_bframe_ = ~0ull, hza_built_ = 0, hza_refused_ = 0, hza_parts_ = 0;
void hza_key(const FrameParams& fp, const CarParams& c, float k[8]) const {
    k[0] = c.env_frame_units ? 1.0f : 0.5f;          // C_MW_K
    k[1] = fp.sun_colour[3] > 0.5f ? 1.0f : 0.0f;    // C_SUN (to_sun.w)
    k[2] = fp.to_sun[0];
    k[3] = fp.to_sun[1];
    k[4] = fp.to_sun[2];
    k[5] = std::min(fp.sun_colour[0], 1.0f);
    k[6] = std::min(fp.sun_colour[1], 1.0f);
    k[7] = std::min(fp.sun_colour[2], 1.0f);
}
static double hza_dome_v(double y, double hor) {   // car_f.cg's dome row for a unit direction (height y, horizontal length hor)
    const double t = std::fabs(y) / std::max(hor, 1e-6);
    double e = std::fabs(t - 1.0) < 1e-4 ? 0.5 : (std::sqrt(1.0 + t * t - t) - 1.0) / (t - 1.0);
    e = std::clamp(e, 0.0, 1.0);
    const double h = 2.0 * e - e * e;
    const double v = y >= 0.0 ? 0.765625 - 0.75 * h : 0.765625 + 0.25 * h;
    return std::clamp(v, 0.5 / 32.0, 1.0 - 0.5 / 32.0);
}
// the copy for this part's env sky, made if needed (false: not now)
bool hza_ready(const FrameParams& fp, const CarParams& c) {
    if (!(c.env_texture < textures_.size()) || !(c.reflect > 0.0f) || !carvar_ || !fast_ || carvar_force_off_ || !carshare_ || !carfold_ ||
        carfold_force_off_)
        return false;
    const Tex& e = textures_[c.env_texture];
    float k[8];
    hza_key(fp, c, k);
    for (HzaSlot& s : hza_)
        if (s.ok && s.env == c.env_texture && s.ver == e.pre_ver && s.src == e.mem && std::memcmp(s.key, k, sizeof k) == 0) {
            s.used = frames_;
            return true;
        }
    if (hza_bframe_ != frames_) {
        hza_bframe_ = frames_;
        hza_frame_builds_ = 0;
    }
    if (hza_frame_builds_ >= 2) return false;
    ++hza_frame_builds_;
    HzaSlot& s = hza_[hza_next_ % 4];
    const int w = e.w, h = e.h;
    if (s.t.mem && s.used + 3 > frames_) { ++hza_refused_; return false; }   // (the GPU may still read it)
    if (!e.mem || e.swz || e.ref || w < 2 || h < 2 || w > 512 || h > 512) { ++hza_refused_; return false; }
    ++hza_next_;
    s.ok = false;
    if (!s.t.mem || s.t.w != w || s.t.h != h) {
        s.t = Tex{};
        s.t.w = w;
        s.t.h = h;
        s.t.stride = align_up(unsigned(w), 8u);
        s.t.mem = static_cast<std::uint8_t*>(pool_.alloc(4u * s.t.stride * unsigned(h), 128));
        if (!s.t.mem || sceGxmTextureInitLinear(&s.t.t, s.t.mem, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, unsigned(w), unsigned(h), 0) < 0) {
            s.t.mem = nullptr;
            ++hza_refused_;
            return false;
        }
        sceGxmTextureSetMinFilter(&s.t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&s.t.t, SCE_GXM_TEXTURE_FILTER_LINEAR);
    }
    // the env sky's texels (level 0) as RGBA bytes
    std::vector<std::uint32_t> px(std::size_t(w) * std::size_t(h));
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            std::uint32_t c4;
            if (e.pal) {
                const std::uint32_t* pal = reinterpret_cast<const std::uint32_t*>(e.palm ? e.palm : e.mem - 1024);
                c4 = pal[e.mem[std::size_t(y) * e.stride + x]];
            } else std::memcpy(&c4, e.mem + (std::size_t(y) * e.stride + x) * 4, 4);
            px[std::size_t(y) * w + x] = c4;
        }
    auto fetch = [&](double u, double v, double out[3]) {   // bilinear, U repeat, V clamped (the sampler's LINEAR)
        const double fx = u * w - 0.5, fy = v * h - 0.5;
        const double x0 = std::floor(fx), y0 = std::floor(fy), ax = fx - x0, ay = fy - y0;
        const int ix0 = ((int(x0) % w) + w) % w, ix1 = (ix0 + 1) % w;
        const int iy0 = std::clamp(int(y0), 0, h - 1), iy1 = std::clamp(int(y0) + 1, 0, h - 1);
        for (int ch = 0; ch < 3; ++ch) {
            auto b = [&](int xx, int yy) { return double((px[std::size_t(yy) * w + xx] >> (8 * ch)) & 255u) / 255.0; };
            out[ch] = (b(ix0, iy0) * (1 - ax) + b(ix1, iy0) * ax) * (1 - ay) + (b(ix0, iy1) * (1 - ax) + b(ix1, iy1) * ax) * ay;
        }
    };
    const double c0 = std::cos(0.075), c1 = std::cos(0.0375);
    for (int y = 0; y < h; ++y) {
        // the upward height whose dome row is this texel row (rows under the horizon: the horizon's own; env_sharp reads hz
        // only for d.y >= 0)
        const double v = (y + 0.5) / h;
        const double hh = std::clamp((0.765625 - v) / 0.75, 0.0, 1.0);
        const double ee = 1.0 - std::sqrt(std::max(0.0, 1.0 - hh));
        const double tt = ee >= 1.0 ? 1e6 : (2.0 * ee - ee * ee) / (1.0 - ee * ee);
        const double dy = tt / std::sqrt(1.0 + tt * tt), dhor = std::sqrt(std::max(0.0, 1.0 - dy * dy));
        const double n = std::sqrt(dhor * dhor + 0.0025), hy = 0.05 / n, hhor = dhor / n;   // normalize(d.x, 0.05, d.z)
        const double vh = hza_dome_v(hy, hhor);
        for (int x = 0; x < w; ++x) {
            const double u = (x + 0.5) / w, a = u * 6.283185307179586;
            const double hd[3] = {hhor * std::cos(a), hy, hhor * std::sin(a)};
            double c3[3];
            fetch(u, vh, c3);
            for (double& q : c3) q *= double(k[0]);
            if (k[1] > 0.5f) {   // the sun blob: smoothstep(cos 0.075, cos 0.0375, dot(d, to_sun))
                const double sd = hd[0] * k[2] + hd[1] * k[3] + hd[2] * k[4];
                double t = std::clamp((sd - c0) / (c1 - c0), 0.0, 1.0);
                t = t * t * (3.0 - 2.0 * t);
                for (int ch = 0; ch < 3; ++ch) c3[ch] += (double(k[5 + ch]) - c3[ch]) * t;
            }
            const double hzl = (c3[0] + c3[1] + c3[2]) * 0.6667;
            const unsigned al = unsigned(std::clamp(hzl * 0.5 * 255.0 + 0.5, 0.0, 255.0));
            const std::uint32_t o = (px[std::size_t(y) * w + x] & 0x00FFFFFFu) | (al << 24);
            std::memcpy(s.t.mem + (std::size_t(y) * s.t.stride + x) * 4, &o, 4);
        }
    }
    s.env = c.env_texture;
    s.ver = e.pre_ver;
    s.src = e.mem;
    std::memcpy(s.key, k, sizeof k);
    s.used = frames_;
    s.ok = true;
    ++hza_built_;
    return true;
}
SceGxmTexture hza_tex(std::uint32_t env, const SceGxmTexture& dflt) {   // car_bind: this frame's copy of `env`
    for (HzaSlot& s : hza_)
        if (s.ok && s.env == env && s.used == frames_) {
            ++hza_parts_;
            return s.t.t;
        }
    return dflt;
}
void hza_request() {   // the start: the CF_HZA twins of the shipped list's enhanced-gloss car variants (CF_SHARE, env sky folded)
    int n = 0;
    for (const WpeKey& w : kWpeList) {
        if (w.vertex || !car_var_key(w.key)) continue;
        const int k = w.key - kCarVarF;
        if (!(k & 8) || !(k & 64) || !(k & kCarFold) || !(k & (256 | 512)) || (k & kCarHza)) continue;
        if (!fvars_.count(w.key + kCarHza) && warm_allowed(false, w.key + kCarHza)) {
            request(false, w.key + kCarHza);
            ++n;
        }
    }
    std::printf("[b3gfx] GPU-1 CARHZA: %d car_f variants requested at start in their CF_HZA form\n", n);
}
void hza_line() {
    if (!hza_want_) return;
    std::printf("[b3gfx] GPU-1 CARHZA (B3VITA_GPU_CARHZA %d): %.1f car parts a frame read the horizon from the sky fetch's alpha; %llu env copies made, "
                "%llu refused (format / in flight / memory)\n",
                carhza_env_, double(hza_parts_) / 300.0, (unsigned long long)hza_built_, (unsigned long long)hza_refused_);
    hza_parts_ = 0;
}
