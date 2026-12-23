    // ==== The 60 mode's in-between frames reprojected on the GPU (B3NATIVE_SIXTY_REPROJ=1; not exact) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). The live loop (live.cpp, FrameParams::reproj) sends a tick frame as kind 1 and
    // the next frames of the same tick as kind 2 with only their 2D:
    //   - kind 1: drawn as two scenes (the 3D stored before the 2D), the 3D with its own force-stored linear DF32 depth
    //     rp_.ds and no 2D layers in it; keeps the view_proj and the cars' bodies / boxes;
    //   - kind 2: no 3D. The 2D + present scene draws the kept picture and a grid over it (reproj_v.cg; a vertex every
    //     rp_cell_ pixels, a ring 8% outside the screen) whose vertices take the kept depth and move to where that world point
    //     is now (VP_now x inverse(VP_kept)); a point inside a car's box moves with the car. Depth-tested where the grid folds;
    //     where the tick frame saw nothing the triangles stretch.
    // Start check: the first kept depth read back must lie in [0, 1] or the switch goes off. B3NATIVE_SIXTY_REPROJ_CELL=<px>
    // (3..16, default 4).
    const bool rp_on_ = [] { const char* e = std::getenv("B3NATIVE_SIXTY_REPROJ"); return !(e && *e == '0'); }();   // default on (acts only when live.cpp asks: the 60 mode)
    const int rp_cell_ = [] {
        const char* e = std::getenv("B3NATIVE_SIXTY_REPROJ_CELL");
        const int c = e && *e ? std::atoi(e) : 4;
        return c < 3 ? 3 : c > 16 ? 16 : c;
    }();
    Prog reproj_v_;
    SceGxmVertexProgram* reproj_vp_ = nullptr;
    bool reproj_draw_ = false;   // scene_pass: `under` drawn by reproj_warp (this frame is a reprojected in-between frame)
    struct Rp {
        bool ok = false;      // made: depth surface, shader, grid
        bool valid = false;   // low_.col and the depth hold a kept tick frame
        bool checked = false;
        Block depth, grid, idx;
        SceGxmDepthStencilSurface ds{};
        SceGxmTexture dtex{};
        unsigned nidx = 0, dstride = 0;
        float vp[16] = {};
        FrameParams::Reproj kept;
        std::uint64_t kept_n = 0, warped = 0, refused = 0, car_moved = 0, car_lost = 0, rec_ns = 0;
        std::uint64_t part[3][4] = {}, part_n[3] = {};   // draw_frame's parts by kind (draw_frame)
    } rp_;
    float rp_u_[4 * 4 + 4 + 28 * 4] = {};   // the warp's vertex uniforms: stat[4], wrow, car[28]
    bool reproj_ready() const override { return rp_.ok && rp_.valid; }

    void make_reproj() {
        if (!rp_on_) return;
        if (!low_.ok) {
            std::printf("[b3gfx] WP-R reproj (B3NATIVE_SIXTY_REPROJ): no 720 x 408 3D target (not the 60 mode?): off\n");
            return;
        }
        const unsigned w = unsigned(low_.w), h = unsigned(low_.h), RW = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
        rp_.dstride = align_up(w, 32u);
        const unsigned dbytes = 4u * rp_.dstride * align_up(h, 32u);
        GpuTag gt_mem1_reproj1(kGpuTagReproj);   // the census's tag
        if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, dbytes, RW, rp_.depth) && !gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, dbytes, RW, rp_.depth)) {
            std::printf("[b3gfx] WP-R reproj: no memory for the kept depth: off\n");
            return;
        }
        if (sceGxmDepthStencilSurfaceInit(&rp_.ds, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR, rp_.dstride, rp_.depth.base, nullptr) < 0 ||
            sceGxmTextureInitLinearStrided(&rp_.dtex, rp_.depth.base, SCE_GXM_TEXTURE_FORMAT_F32_R, w, h, 4u * rp_.dstride) < 0) {
            std::printf("[b3gfx] WP-R reproj: the linear depth surface / its texture refused: off\n");
            return;
        }
        sceGxmDepthStencilSurfaceSetBackgroundDepth(&rp_.ds, 0.0f);
        sceGxmDepthStencilSurfaceSetForceStoreMode(&rp_.ds, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
        sceGxmTextureSetMinFilter(&rp_.dtex, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&rp_.dtex, SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetUAddrMode(&rp_.dtex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&rp_.dtex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        reproj_v_.prog = compile("reproj_v.cg", kCg_reproj_v, true);
        if (!reproj_v_.prog || sceGxmShaderPatcherRegisterProgram(patcher_, reproj_v_.prog, &reproj_v_.id) < 0 || !(reproj_vp_ = vertex_program(reproj_v_, true))) {
            std::printf("[b3gfx] WP-R reproj: reproj_v.cg not compiled / no vertex program: off\n");
            return;
        }
        // the grid: (nx + 1) x (ny + 1) vertices on the screen every rp_cell_ pixels (the last at the edge) and a ring
        // outside it (8% of the screen), as source positions 0..1 (y down)
        const unsigned nx = (w + unsigned(rp_cell_) - 1) / unsigned(rp_cell_), ny = (h + unsigned(rp_cell_) - 1) / unsigned(rp_cell_);
        const unsigned vx = nx + 3, vy = ny + 3, nv = vx * vy;
        if (nv > 65535u) {
            std::printf("[b3gfx] WP-R reproj: %u grid vertices (cell %d): too many: off\n", nv, rp_cell_);
            return;
        }
        constexpr float kRing = 0.08f;
        auto at = [&](unsigned i, unsigned n, unsigned size) {
            if (i == 0) return -kRing;
            if (i == n + 2) return 1.0f + kRing;
            return float(std::min((i - 1) * unsigned(rp_cell_), size)) / float(size);
        };
        rp_.nidx = (vx - 1) * (vy - 1) * 6;
        GpuTag gt_mem1_reproj2(kGpuTagReproj);   // the census's tag
        if (!gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, nv * unsigned(sizeof(Corner)), SCE_GXM_MEMORY_ATTRIB_READ, rp_.grid) ||
            !gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, rp_.nidx * 2u, SCE_GXM_MEMORY_ATTRIB_READ, rp_.idx)) {
            std::printf("[b3gfx] WP-R reproj: no memory for the grid: off\n");
            return;
        }
        Corner* c = static_cast<Corner*>(rp_.grid.base);
        for (unsigned j = 0; j < vy; ++j)
            for (unsigned i = 0; i < vx; ++i) c[j * vx + i] = {at(i, nx, w), at(j, ny, h)};
        std::uint16_t* q = static_cast<std::uint16_t*>(rp_.idx.base);
        for (unsigned j = 0; j + 1 < vy; ++j)
            for (unsigned i = 0; i + 1 < vx; ++i) {
                const std::uint16_t a = std::uint16_t(j * vx + i), b = std::uint16_t(a + 1), d = std::uint16_t(a + vx), e = std::uint16_t(d + 1);
                *q++ = a; *q++ = b; *q++ = d;
                *q++ = b; *q++ = e; *q++ = d;
            }
        rp_.ok = true;
        std::printf("[b3gfx] WP-R reproj (B3NATIVE_SIXTY_REPROJ): on: in-between frames warped from the kept tick frame (%ux%u, depth kept "
                    "linear DF32 %u KB), grid every %d px (%u vertices, %u triangles)\n",
                    w, h, dbytes >> 10, rp_cell_, nv, rp_.nidx / 3);
        std::fflush(stdout);
    }

    // The frame's kind for draw_frame: 0 normal, 1 a tick frame kept, 2 an in-between frame reprojected
    int reproj_kind(const FrameParams& fp, bool low, bool merged) {
        const int k = fp.reproj.kind;
        if (k == 0 || !rp_.ok) {
            rp_.valid = false;
            return 0;
        }
        if (k == 2 && rp_.valid && low && merged) return 2;
        if (k == 2) ++rp_.refused;   // (the 2D alone over the clear: the live loop asks only while reproj_ready)
        rp_.valid = false;
        return k == 1 && low && merged ? 1 : 0;
    }
    // After a kind-1 frame's scenes: its view and cars kept (the first time: the depth read back and checked)
    void reproj_kept(const FrameParams& fp) {
        std::memcpy(rp_.vp, fp.view_proj, sizeof rp_.vp);
        rp_.kept = fp.reproj;
        rp_.valid = true;
        ++rp_.kept_n;
        if (rp_.checked) return;
        rp_.checked = true;
        sceGxmFinish(ctx_);
        const float* d = static_cast<const float*>(rp_.depth.base);
        unsigned n = 0, zero = 0, in = 0, bad = 0;
        float lo = 2.0f, hi = -1.0f;
        for (int y = 0; y < low_.h; y += 4)
            for (int x = 0; x < low_.w; x += 4) {
                const float v = d[std::size_t(y) * rp_.dstride + std::size_t(x)];
                ++n;
                if (!(v >= 0.0f && v <= 1.0f)) { ++bad; continue; }
                if (v == 0.0f) ++zero;
                else ++in;
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
        const bool ok = n && bad * 100u <= n && in * 20u >= n;   // (at most 1% outside [0, 1]; at least 5% of the picture not sky)
        std::printf("[b3gfx] WP-R reproj: kept depth check (frame %llu): %u samples, %u in (0, 1], %u zero (sky), %u outside [0, 1]; "
                    "%.6f .. %.6f: %s\n",
                    (unsigned long long)frames_, n, in, zero, bad, double(lo), double(hi), ok ? "ok" : "UNREADABLE: off for the run");
        std::fflush(stdout);
        if (!ok) rp_.ok = rp_.valid = false;
    }
    // b3replay Mat34 (row vectors: rows x, y, z, translation) as a column-major 4 x 4 (column vectors)
    static void rp_colmajor(const float b[4][3], float m[16]) {
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 3; ++j) m[i * 4 + j] = b[i][j];
            m[i * 4 + 3] = i == 3 ? 1.0f : 0.0f;
        }
    }
    static void rp_rows(const float m[16], int r0, int nr, float* out) {   // rows r0.. of a column-major matrix as float4s
        for (int r = r0; r < r0 + nr; ++r)
            for (int c = 0; c < 4; ++c) *out++ = m[c * 4 + r];
    }
    // scene_pass (mode 3 of a kind-2 frame), in place of the 1:1 copy of the 3D: the kept picture, then the warped grid
    void reproj_warp(const FrameParams& fp, const SceGxmTexture* under) {
        const std::uint64_t t0 = now_ns();
        const float one[4] = {1, 0, 0, 0};
        fullscreen(copy_f_, BlendKey{}, "scale", one, under, false);   // (under the grid: where it leaves a gap)
        float P[16], A[16];
        SceGxmFragmentProgram* f = fragment_program(copy_f_, reproj_v_, BlendKey{});
        if (!f || !mat4_invert(rp_.vp, P)) return;
        mat4_mul(fp.view_proj, P, A);
        float* u = rp_u_;
        rp_rows(A, 0, 4, u);           // stat[4]
        rp_rows(P, 3, 1, u + 16);      // wrow
        float* cu = u + 20;            // car[28]: 7 rows a car
        for (int i = 0; i < 4; ++i) {
            float* r = cu + 28 * i;
            const FrameParams::Reproj::Car* now = nullptr;
            if (i < rp_.kept.ncars)
                for (int k = 0; k < fp.reproj.ncars && k < 4; ++k)
                    if (fp.reproj.cars[k].id == rp_.kept.cars[i].id) now = &fp.reproj.cars[k];
            float Bt[16], Bn[16], iBt[16];
            if (now) {
                rp_colmajor(rp_.kept.cars[i].body, Bt);
                rp_colmajor(now->body, Bn);
                if (!mat4_invert(Bt, iBt)) now = nullptr;
            }
            if (!now) {   // never inside: c = 2 w
                if (i < rp_.kept.ncars) ++rp_.car_lost;
                for (int k = 0; k < 3; ++k)
                    for (int c = 0; c < 4; ++c) r[k * 4 + c] = 2.0f * u[16 + c];
                for (int k = 0; k < 16; ++k) r[12 + k] = u[k];   // (rows 3..6 unused: the world's)
                continue;
            }
            ++rp_.car_moved;
            const float* bx = rp_.kept.cars[i].box;
            float S[16] = {};
            for (int a = 0; a < 3; ++a) {
                const float half = std::max(1e-3f, 0.5f * (bx[3 + a] - bx[a])), mid = 0.5f * (bx[3 + a] + bx[a]);
                S[a * 5] = 1.0f / half;
                S[12 + a] = -mid / half;
            }
            S[15] = 1.0f;
            float T[16], L[16], M[16], C[16];
            mat4_mul(iBt, P, T);         // source clip -> the car's body space (tick pose)
            mat4_mul(S, T, L);           // -> its box, normalised (inside: |c| < w)
            rp_rows(L, 0, 3, r);
            mat4_mul(Bn, T, M);          // -> the world with the car's pose now
            mat4_mul(fp.view_proj, M, C);
            rp_rows(C, 0, 4, r + 12);
        }
        set_vp(reproj_vp_);
        set_fp(f);
        set_depth(SCE_GXM_DEPTH_FUNC_GREATER_EQUAL, SCE_GXM_DEPTH_WRITE_ENABLED);   // reverse-Z: the nearer surface where the grid folds
        set_cull(SCE_GXM_CULL_NONE);
        bind_tex(copy_f_, "scene", *under);
        if (const Prog::Param* dq = reproj_v_.slot("depth"); dq->p) sceGxmSetVertexTexture(ctx_, unsigned(dq->res), &rp_.dtex);
        void* vb = nullptr;
        reserve_v(&vb);
        set(vb, reproj_v_, "stat", u, 16);
        set(vb, reproj_v_, "wrow", u + 16, 4);
        set(vb, reproj_v_, "car", cu, 112);
        void* fb = nullptr;
        reserve_f(&fb);
        fu_ok_ = false;
        set(fb, copy_f_, "scale", one, 4);
        set_stream(rp_.grid.base);
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, rp_.idx.base, rp_.nidx);
        set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
        ++rp_.warped;
        rp_.rec_ns += now_ns() - t0;
    }
    // B3NATIVE_SIXTY_REPROJ_CHECK=<n> (every n-th kept tick frame): a kept tick frame drawn offscreen at 720 x 408 against the
    // same frame drawn as an ordinary 720 frame, every byte compared (720 only: at 960 the 2D differs by design).
    const int rpc_every_ = [] { const char* e = std::getenv("B3NATIVE_SIXTY_REPROJ_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    std::uint64_t rpc_seen_ = 0;
    unsigned rpc_runs_ = 0, rpc_bad_ = 0, rpc_bad1_ = 0;
    bool rpc_said_ = false;
    void reproj_check(const FrameParams& fp, const Items& items) {
        if (rpc_every_ <= 0 || rpc_seen_++ % std::uint64_t(rpc_every_) != 0) return;
        Off* o = o5_on() ? offscreen_target(low_.w, low_.h) : nullptr;
        if (!o) {
            if (!rpc_said_) std::printf("[b3gfx] WP-R2 tick frame check: NOT CHECKED (%s)\n", o5_on() ? "no offscreen target" : "O5 off");
            rpc_said_ = true;
            return;
        }
        const int w = low_.w, h = low_.h;
        const std::size_t bytes = std::size_t(o->stride) * std::size_t(h) * 4;
        auto read = [&](std::vector<std::uint8_t>& out) {
            out.resize(std::size_t(w) * h * 4);
            const std::uint8_t* src = static_cast<const std::uint8_t*>(o->out.base);
            for (int y = 0; y < h; ++y) std::memcpy(out.data() + std::size_t(y) * w * 4, src + std::size_t(y) * o->stride * 4, std::size_t(w) * 4);
        };
        const bool lp = live_pass_, prep = prep2d_;
        const std::size_t ln = low2d_n_;
        live_pass_ = false;
        std::vector<std::uint8_t> ref, got;
        // kind 0: the frame's 2D classified as draw_frame does for an ordinary 60-mode frame
        const bool lowd = low2d_ > 0 && fast_;
        cur_w_ = kW;
        cur_h_ = kH;
        if (lowd) {
            cull2d_prepare(items, true, true);
            low2d_n_ = low2d_count();
            prep2d_ = true;
        }
        const std::size_t nlow = low2d_n_;
        std::memset(o->out.base, 0x5A, bytes);
        scene_pass(low_.rt, &low_.surf, &low_.ds, w, h, fp, items, 1);
        scene_pass(o->rt, &o->out_surf, &low_.ds, w, h, fp, items, 3, &low_.tex, nullptr, fp.present_scale);
        sceGxmFinish(ctx_);
        read(ref);
        // kind 1: the kept depth surface, no 2D layers in the 3D scene
        low2d_n_ = 0;
        prep2d_ = false;
        cur_w_ = kW;
        cur_h_ = kH;
        std::memset(o->out.base, 0xA5, bytes);
        scene_pass(low_.rt, &low_.surf, &rp_.ds, w, h, fp, items, 1);
        scene_pass(o->rt, &o->out_surf, &low_.ds, w, h, fp, items, 3, &low_.tex, nullptr, fp.present_scale);
        sceGxmFinish(ctx_);
        read(got);
        // The same kept frame the older way (the copy bilinear, no depth surface: o5_force_old_), and the ordinary frame as the
        // one scene (mode 4)
        std::vector<std::uint8_t> old, one;
        o5_force_old_ = 1;
        cur_w_ = kW;
        cur_h_ = kH;
        std::memset(o->out.base, 0x3C, bytes);
        scene_pass(o->rt, &o->out_surf, &low_.ds, w, h, fp, items, 3, &low_.tex, nullptr, fp.present_scale);   // (low_.surf: the kept 3D)
        sceGxmFinish(ctx_);
        read(old);
        o5_force_old_ = 0;
        if (lowd) {
            cur_w_ = kW;
            cur_h_ = kH;
            cull2d_prepare(items, true, true);   // (as draw_frame classifies)
            low2d_n_ = nlow;
            prep2d_ = true;
        }
        std::memset(o->out.base, 0xC3, bytes);
        scene_pass(o->rt, &o->out_surf, &low_.ds, w, h, fp, items, 4, nullptr, nullptr, fp.present_scale);
        sceGxmFinish(ctx_);
        read(one);
        live_pass_ = lp;
        prep2d_ = prep;
        low2d_n_ = ln;
        cur_w_ = kW;
        cur_h_ = kH;
        struct Cmp { std::size_t differ = 0, rgb = 0; int maxd = 0, x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1; };
        auto cmp = [&](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
            Cmp c;
            for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
                const int d = std::abs(int(a[i]) - int(b[i]));
                if (!d) continue;
                ++c.differ;
                c.rgb += (i & 3) != 3;
                c.maxd = std::max(c.maxd, d);
                const int px = int(i / 4), x = px % w, y = px / w;   // where (the differing pixels' box)
                c.x0 = std::min(c.x0, x); c.x1 = std::max(c.x1, x); c.y0 = std::min(c.y0, y); c.y1 = std::max(c.y1, y);
            }
            return c;
        };
        const Cmp k = cmp(ref, got), ko = cmp(ref, old), k1 = cmp(got, one);
        const std::size_t differ = k.differ;
        ++rpc_runs_;
        if (differ) ++rpc_bad_;
        if (k1.differ) ++rpc_bad1_;
        char bx[3][48] = {};
        const Cmp* cs[3] = {&k, &k1, &ko};
        for (int q = 0; q < 3; ++q)
            if (cs[q]->differ) std::snprintf(bx[q], sizeof bx[q], ", box %d,%d-%d,%d", cs[q]->x0, cs[q]->y0, cs[q]->x1, cs[q]->y1);
        std::printf("[b3gfx] WP-R2 tick frame check (B3NATIVE_SIXTY_REPROJ_CHECK %d) frame %llu: kept tick frame vs the ordinary O5 frame: %s (%zu bytes "
                    "differ, %zu of them RGB, max %d%s; %zu 2D layers in the ordinary 3D scene; %u of %u checks differed); WP-M: vs O5ONE's one scene "
                    "%s (%zu bytes, max %d%s; %u differed); the S99 kept path (bilinear copy, no depth surface) vs the ordinary %zu bytes, max %d%s "
                    "(B3VITA_GPU_O5COPY_POINT %d, B3VITA_GPU_O5DS %d)\n",
                    rpc_every_, (unsigned long long)frames_, differ ? "DIFFER" : "identical", differ, k.rgb, k.maxd, bx[0], nlow, rpc_bad_, rpc_runs_,
                    k1.differ ? "DIFFER" : "identical", k1.differ, k1.maxd, bx[1], rpc_bad1_, ko.differ, ko.maxd, bx[2], o5pt_, o5ds_);
        std::fflush(stdout);
    }
    // B3NATIVE_SIXTY_REPROJ_DIFF (live.cpp): draw_offscreen with reproj kind 2 right after a live reprojected frame: the kept
    // tick frame warped to `fp`'s view as that frame's scene does it, with `items` (none: the 3D alone), read back. The live
    // loop draws the same frame whole and compares: the warp's picture error.
    bool reproj_offscreen(const FrameParams& fp, const Items& items, std::vector<std::uint8_t>& rgba) {
        if (!rp_.ok || !rp_.valid || !low_.ok) return false;
        const bool o5 = o5_on();
        const int w = o5 ? low_.w : kW, h = o5 ? low_.h : kH;
        Off* o = offscreen_target(w, h);
        if (!o) return false;
        sceGxmFinish(ctx_);   // (the live frames' scenes done: the depth surface is shared with them)
        const bool lp = live_pass_, prep = prep2d_;
        const std::size_t ln = low2d_n_;
        live_pass_ = false;
        prep2d_ = false;
        low2d_n_ = 0;
        cur_w_ = kW;
        cur_h_ = kH;
        const std::uint64_t warped = rp_.warped, rec = rp_.rec_ns;
        reproj_draw_ = true;
        scene_pass(o->rt, &o->out_surf, o5 ? &low_.ds : &ds_, w, h, fp, items, 3, &low_.tex, nullptr, fp.present_scale);
        reproj_draw_ = false;
        sceGxmFinish(ctx_);
        rp_.warped = warped;   // (the live frames' tallies only)
        rp_.rec_ns = rec;
        live_pass_ = lp;
        prep2d_ = prep;
        low2d_n_ = ln;
        cur_w_ = kW;
        cur_h_ = kH;
        rgba.resize(std::size_t(w) * std::size_t(h) * 4);
        const std::uint8_t* src = static_cast<const std::uint8_t*>(o->out.base);
        for (int y = 0; y < h; ++y) std::memcpy(rgba.data() + std::size_t(y) * w * 4, src + std::size_t(y) * o->stride * 4, std::size_t(w) * 4);
        return true;
    }
    void reproj_line() {   // every 300 frames (before the GPU-by-scene line takes its parts)
        if (!rp_.ok && !rp_.checked) return;
        const std::uint64_t gn = gpart_[7].n.load(std::memory_order_relaxed), gns = gpart_[7].ns.load(std::memory_order_relaxed);
        std::printf("[b3gfx] WP-R reproj: %llu in-between frames reprojected (record %.3f ms), %llu tick frames kept, %llu refused; cars "
                    "moved %llu, lost %llu; GPU %.2f ms a reprojected frame (notified, %llu)\n",
                    (unsigned long long)rp_.warped, rp_.warped ? double(rp_.rec_ns) / double(rp_.warped) / 1e6 : 0.0, (unsigned long long)rp_.kept_n,
                    (unsigned long long)rp_.refused, (unsigned long long)rp_.car_moved, (unsigned long long)rp_.car_lost,
                    gn ? double(gns) / double(gn) / 1e6 : 0.0, (unsigned long long)gn);
        rp_.warped = rp_.kept_n = rp_.refused = rp_.car_moved = rp_.car_lost = rp_.rec_ns = 0;
        // where each kind's draw_frame goes (render thread ms a frame): before the scenes (fences, checks, logs), the
        // scenes (classify, record, submit), the stats / logs / shots, the display queue (sceGxmDisplayQueueAddEntry:
        // the wait for a free display buffer)
        static const char* const kName[3] = {"other", "tick kept", "reprojected"};
        std::printf("[b3gfx] WP-R2 draw_frame by kind (ms a frame: before the scenes / scenes / stats / display queue):");
        for (int k = 0; k < 3; ++k) {
            const double n = double(rp_.part_n[k]);
            if (!rp_.part_n[k]) continue;
            std::printf(" %s %llu: %.2f / %.2f / %.2f / %.2f;", kName[k], (unsigned long long)rp_.part_n[k], double(rp_.part[k][0]) / n / 1e6,
                        double(rp_.part[k][1]) / n / 1e6, double(rp_.part[k][2]) / n / 1e6, double(rp_.part[k][3]) / n / 1e6);
            for (auto& v : rp_.part[k]) v = 0;
            rp_.part_n[k] = 0;
        }
        std::printf("\n");
    }
