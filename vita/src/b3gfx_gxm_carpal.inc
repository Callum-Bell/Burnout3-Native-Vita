// ---- The car palette (B3VITA_GXM_CARPAL; included inside GxmDevice; hooks in q_draw / q_flush, the variant tables, the
// self-test and the counters) ----
// A run of consecutive unblended car parts sharing buffers, programs, textures, fragment uniforms and car-level vertex
// uniforms is drawn as ONE draw through car_v.cg's CV_PAL twin: the parts' vertices copied once into a cached buffer
// (rgba byte 0 = the part's slot), indices remapped, each part's own values from uniform arrays. Blended or unready parts
// end a run. Unblended parts are order-independent except at exact depth ties.
// Switches: B3VITA_GXM_CARPAL (1 merged, 2 equivalent: differences measured not acted on, 3 order only: exact),
// B3VITA_GXM_CARPAL_VERIFY=<n> (start checks with and without, default 4, >= 600 frames apart; a difference turns it
// off), B3VITA_GXM_CARPAL_MB (6: the vertex-copy ring), B3VITA_GXM_CARPAL_BUILDS (3 copies a frame at most),
// B3VITA_GXM_CARPAL_ADJ=1 (merge only neighbouring parts). A difference is split into "order only" (depth ties) and
// "CV_PAL only" (the compiler's arithmetic).
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
    static constexpr bool kCpDefault = false;   // not exact on the device, no gain: off by default
#else
    static constexpr bool kCpDefault = false;
#endif
    bool cp_on_ = [] { const char* e = std::getenv("B3VITA_GXM_CARPAL"); return e && *e ? *e != '0' : kCpDefault; }();
    // B3VITA_GXM_CARPAL=2: the equivalent mode (not exact): the checks measure the difference but never turn the palette off.
    // Groups are keyed by a hash of what one draw shares; the copy ring skips entries the GPU may still read.
    const bool cp_equiv_ = [] { const char* e = std::getenv("B3VITA_GXM_CARPAL"); return e && *e == '2'; }();
    // B3VITA_GXM_CARPAL=3: the order-only mode (exact): each group's parts drawn one after another at the group's first
    // part's place, each its own draw through car_v (no CV_PAL, no copies). Only the order of unblended depth-tested parts
    // changes, never across a blended part; later parts find their programs, textures and fragment buffer already set.
    const bool cp_order_ = [] { const char* e = std::getenv("B3VITA_GXM_CARPAL"); return e && *e == '3'; }();
    bool cp_force_off_ = false;   // the self-test's / the check's reference
    int cp_verify_ = [] { const char* e = std::getenv("B3VITA_GXM_CARPAL_VERIFY"); return e && *e == '0' ? 0 : 1; }();   // 1 to do, 2 done
    // the start check's count (B3VITA_GXM_CARPAL_VERIFY=<n>, default 4), each >= kCpVerifyGap frames after the last
    int cp_verify_left_ = [] { const char* e = std::getenv("B3VITA_GXM_CARPAL_VERIFY"); const int v = e && *e ? std::atoi(e) : 4; return std::max(1, v); }();
    unsigned cp_verify_done_ = 0;
    std::uint64_t cp_verify_next_ = 0;
    static constexpr std::uint64_t kCpVerifyGap = 600;
    // 0 the palette; the check split: 1 order only (a group's parts one by one through car_v at its first part's
    // place), 2 CV_PAL only (each part alone through its CV_PAL twin at its own place, no group)
    int cp_mode_ = cp_order_ ? 1 : 0;   // (the order mode draws live as the split's mode 1)
    std::uint64_t cp_diag_parts_ = 0;
    const bool cp_adj_ = [] { const char* e = std::getenv("B3VITA_GXM_CARPAL_ADJ"); return e && *e == '1'; }();   // neighbours only
    std::uint64_t cp_drain_until_ = 0;   // the ring dropped; reused from this frame (0: not draining)
    unsigned cp_verify_tries_ = 0, cp_runs_ = 0, cp_bad_ = 0;
    std::uint64_t cp_verify_mark_ = 0;   // merged parts counted at the last check call
    const unsigned cp_mb_ = [] { const char* e = std::getenv("B3VITA_GXM_CARPAL_MB"); const int v = e && *e ? std::atoi(e) : 6; return unsigned(std::clamp(v, 1, 64)); }();
    const int cp_builds_max_ = [] { const char* e = std::getenv("B3VITA_GXM_CARPAL_BUILDS"); return e && *e ? std::max(0, std::atoi(e)) : 3; }();
    static constexpr int kCarPalV = 0x4400;   // + vform (1 no gloss outputs | 2 no zones | 4 VFOG): car_v.cg CV_PAL
    static constexpr unsigned kPalN = 16;     // car_v.cg PAL_N
    static bool cp_key(int k) { return k >= kCarPalV && k < kCarPalV + 8; }
    bool cp_live() const {
        return cp_on_ && !cp_force_off_ && fast_ && variants_ && carub_ == 0 && ub_mode_ == 0 && !p4_filter_ && !p4_half_ && cp_mem_state_ >= 0;
    }
    static bool cp_candidate(const DrawItem& it) {
        if (it.shading != Shading::kCar || !it.car_ || !it.index_count || it.overlay) return false;
        const CarParams& c = *it.car_;
        return !c.alpha_as && c.fix == 128.0f && c.fade == 1.0f;
    }
    // a queued part: draw_car's decisions and values, its group
    struct CpEntry {
        const DrawItem* it = nullptr;
        bool ok = false;   // unblended, drawable: may join a group
        int group = -1;
        std::uint64_t key = 0;   // a hash of what cp_same compares (equal entries: equal keys)
        CarSel s;
        CarVU u;
        CarFU g;
    };
    struct CpGroup {
        std::uint16_t m[kPalN];
        unsigned n = 0;
        int state = 0;   // 0 pending, 1 drawn merged, 2 drawn part by part
    };
    std::vector<const DrawItem*> carq_;
    std::vector<CpEntry> cpe_;
    std::vector<CpGroup> cpg_;
    // the vertex copies: a ring of GPU memory, entries in allocation order (an entry used in the last kCpBusy frames is
    // never overwritten: the GPU may still read it)
    static constexpr std::uint64_t kCpBusy = 8;
    struct CpGeo {
        std::uint32_t vb = 0, ib = 0;
        std::uint64_t vver = 0, iver = 0;
        std::vector<std::uint32_t> ranges;   // first, count per part, in draw order
        unsigned off = 0, bytes = 0, nidx = 0;
        std::uint64_t used = 0, hash = 0;
    };
    Block cp_mem_;
    int cp_mem_state_ = 0;   // 0 not made, 1 ok, -1 failed
    unsigned cp_head_ = 0;
    std::list<CpGeo> cp_fifo_;   // a list (an entry dropped from the middle); cp_byoff_: the live entries by offset
    std::map<unsigned, std::list<CpGeo>::iterator> cp_byoff_;
    std::uint64_t cp_skips_ = 0, cp_skips_last_ = 0;   // busy entries the head went past
    std::unordered_map<std::uint64_t, CpGeo*> cp_map_;
    std::vector<std::uint32_t> cp_stamp_, cp_remap_, cp_idx_, cp_src_;
    std::uint32_t cp_stamp_id_ = 0;
    std::uint64_t cp_build_frame_ = ~0ull;
    int cp_builds_ = 0;
    struct CpCounters {
        std::uint64_t queued = 0, merged_draws = 0, merged_parts = 0, singles = 0, barrier = 0, notready = 0, refused = 0, built = 0,
                      busy = 0, toobig = 0, capped = 0, badidx = 0, resets = 0, draining = 0;
        std::uint64_t ordered = 0;   // live parts drawn in their group's run (a group's second part on)
    } cp_c_, cp_last_;
    // the car parts' paths (live frames only), every 300 frames
    struct CpPath {
        std::uint64_t walk = 0, queued = 0, blended = 0, overlay = 0, other = 0, off = 0, carub = 0, ub = 0, probe = 0, notfast = 0, ring = 0,
                      draw_car = 0, carub_drawn = 0;
    } cpp_, cpp_last_;
    // q_draw's test for a car item: true: it waits in the palette's queue
    bool cp_path(const DrawItem& it) {
        const bool cand = cp_candidate(it);
        const bool live = cand && cp_live();
        if (live_pass_) {
            ++cpp_.walk;
            if (!cand) {
                if (it.overlay) ++cpp_.overlay;
                else if (!it.car_ || !it.index_count) ++cpp_.other;
                else ++cpp_.blended;
            } else if (live) ++cpp_.queued;
            else if (!cp_on_ || cp_force_off_) ++cpp_.off;
            else if (carub_) ++cpp_.carub;
            else if (ub_mode_) ++cpp_.ub;
            else if (p4_filter_ || p4_half_) ++cpp_.probe;
            else if (!fast_ || !variants_) ++cpp_.notfast;
            else ++cpp_.ring;
        }
        return live;
    }
    void cp_path_line() {
        const CpPath& a = cpp_;
        const CpPath& b = cpp_last_;
        const double n = 300.0;
        std::printf("[b3gfx] WP-I2 car parts by path (live frames) a frame: %.1f car items in the 3D walk: %.1f queued for the palette, %.1f "
                    "blended / faded / FIX (never queued), %.1f overlay, %.1f other; not queued (palette not live) %.1f: off %.1f, carub %.1f, "
                    "gxmub %.1f, probe %.1f, fast / variants %.1f, ring failed %.1f; draw_car %.1f (carub %.1f)\n",
                    double(a.walk - b.walk) / n, double(a.queued - b.queued) / n, double(a.blended - b.blended) / n, double(a.overlay - b.overlay) / n,
                    double(a.other - b.other) / n,
                    double((a.off - b.off) + (a.carub - b.carub) + (a.ub - b.ub) + (a.probe - b.probe) + (a.notfast - b.notfast) + (a.ring - b.ring)) / n,
                    double(a.off - b.off) / n, double(a.carub - b.carub) / n, double(a.ub - b.ub) / n, double(a.probe - b.probe) / n,
                    double(a.notfast - b.notfast) / n, double(a.ring - b.ring) / n, double(a.draw_car - b.draw_car) / n,
                    double(a.carub_drawn - b.carub_drawn) / n);
        cpp_last_ = cpp_;
    }

    static std::uint64_t cp_hash(const std::uint32_t* w, std::size_t n, std::uint64_t h = 1469598103934665603ull) {
        for (std::size_t i = 0; i < n; ++i) {
            h ^= w[i];
            h *= 1099511628211ull;
        }
        return h;
    }
    bool cp_entry(const FrameParams& fp, CpEntry& e) {
        const DrawItem& it = *e.it;
        if (it.vertices >= buffers_.size() || it.indices >= buffers_.size()) return false;
        if (std::size_t(it.first_index + it.index_count) * 4 > buffers_[it.indices].cap) return false;
        if (!car_select(fp, it, e.s) || !e.s.opq_drawn) return false;
        car_values(fp, it, e.s, e.u, e.g);
        e.key = cp_key_of(e);
        return true;
    }
    // cp_same's inputs hashed (values, not addresses, where cp_same compares values: the arrays through their
    // pointers are frame / car level, hashed by their first words only; a collision is caught by cp_same itself)
    static std::uint64_t cp_key_of(const CpEntry& e) {
        const DrawItem& x = *e.it;
        const CarSel& p = e.s;
        const CarVU& u = e.u;
        std::uint32_t w[16];
        unsigned n = 0;
        w[n++] = x.vertices;
        w[n++] = x.indices;
        w[n++] = x.texture;
        w[n++] = std::uint32_t(reinterpret_cast<std::uintptr_t>(p.f));
        w[n++] = std::uint32_t(reinterpret_cast<std::uintptr_t>(p.cvv)) ^ std::uint32_t(p.vform) << 24 ^ std::uint32_t(p.use_var) << 28 ^
                 std::uint32_t(p.var_fog) << 29 ^ std::uint32_t(p.env) << 30;
        w[n++] = p.env ? p.c->env_texture : 0u;
        w[n++] = std::uint32_t(p.c->zones);
        w[n++] = std::uint32_t(reinterpret_cast<std::uintptr_t>(u.prog));
        std::uint32_t f;
        std::memcpy(&f, u.sh, 4);   // (the car's SH matrix: its first word tells cars apart)
        w[n++] = f;
        std::memcpy(&f, &u.vd[0], 4);
        w[n++] = f;
        std::memcpy(&f, &u.vd[2], 4);
        w[n++] = f;
        w[n++] = u.zone ? 1u : 0u;
        if (u.zone) { std::memcpy(&f, u.zone, 4); w[n++] = f; }
        std::uint64_t h = cp_hash(w, n);
        return cp_hash(reinterpret_cast<const std::uint32_t*>(&e.g.env_colour[0]), kCfN * 4, h);   // the fragment values (CarFU's vectors)
    }
    // what one merged draw needs equal (the per-part values: model, light, sh k, base, full)
    static bool cp_same(const CpEntry& a, const CpEntry& b) {
        const DrawItem& x = *a.it;
        const DrawItem& y = *b.it;
        if (x.vertices != y.vertices || x.indices != y.indices || x.texture != y.texture) return false;
        const CarSel& p = a.s;
        const CarSel& q = b.s;
        if (p.cfp != q.cfp || p.f != q.f || p.vform != q.vform || p.cvv != q.cvv || p.use_var != q.use_var || p.var_fog != q.var_fog ||
            p.env != q.env || (p.env && p.c->env_texture != q.c->env_texture) || p.c->zones != q.c->zones)
            return false;
        if (std::memcmp(&a.g, &b.g, sizeof a.g) != 0) return false;
        const CarVU& u = a.u;
        const CarVU& v = b.u;
        // (the arrays by address; the zone floats compared only when there are some, the fog vector only with VFOG)
        return u.prog == v.prog && cvu_eq(u.view_proj, v.view_proj, 16) && cvu_eq(u.sh, v.sh, 16) &&
               std::memcmp(u.eye, v.eye, sizeof u.eye) == 0 && std::memcmp(u.vd, v.vd, 3 * sizeof(float)) == 0 &&
               (u.zone == nullptr) == (v.zone == nullptr) && (!u.zone || cvu_eq(u.zone, v.zone, 128)) &&
               std::memcmp(u.deform, v.deform, sizeof u.deform) == 0 && (u.vfog == nullptr) == (v.vfog == nullptr) &&
               (!u.vfog || cvu_eq(u.vfog, v.vfog, 4));
    }
    // the queued run drawn: groups merged at their first part's place, the other parts in theirs
    void cp_flush(const FrameParams& fp, const float ld[3]) {
        if (carq_.empty()) return;
        const std::size_t n = carq_.size();
        cp_c_.queued += n;
        if (n == 1) {
            const DrawItem* it = carq_[0];
            carq_.clear();
            ++cp_c_.singles;
            draw_item(fp, *it, ld);
            return;
        }
        if (cpe_.size() < n) cpe_.resize(n);
        cpg_.clear();
        b3rmark::M rm_cp(b3rmark::kCpGather);   // the run's decisions, values and grouping (B3VITA_RPROF)
        const std::uint64_t dgt = dsp_pass_t();   // the fine split's gather
        std::size_t gbase = 0;   // groups before a part that cannot join one take no later part (nothing moves across it)
        for (std::size_t i = 0; i < n; ++i) {
            CpEntry& e = cpe_[i];
            e.it = carq_[i];
            e.group = -1;
            e.ok = cp_entry(fp, e);
            if (!e.ok) {
                ++cp_c_.barrier;
                gbase = cpg_.size();
                continue;
            }
            if (cp_mode_ == 2) {   // CV_PAL only: no groups (each part alone through its twin)
            } else if (cp_adj_) {   // only the previous part's group (nothing moves)
                const std::size_t g = i > 0 && cpe_[i - 1].ok ? std::size_t(cpe_[i - 1].group) : cpg_.size();
                if (g < cpg_.size() && g >= gbase && cpg_[g].n < kPalN && cpe_[cpg_[g].m[0]].key == e.key && cp_same(cpe_[cpg_[g].m[0]], e)) {
                    e.group = int(g);
                    cpg_[g].m[cpg_[g].n++] = std::uint16_t(i);
                }
            } else
                for (std::size_t g = gbase; g < cpg_.size(); ++g)
                    if (cpg_[g].n < kPalN && cpe_[cpg_[g].m[0]].key == e.key && cp_same(cpe_[cpg_[g].m[0]], e)) {   // (the key first)
                        e.group = int(g);
                        cpg_[g].m[cpg_[g].n++] = std::uint16_t(i);
                        break;
                    }
            if (e.group < 0) {
                e.group = int(cpg_.size());
                cpg_.emplace_back();
                cpg_.back().m[0] = std::uint16_t(i);
                cpg_.back().n = 1;
            }
        }
        rm_cp.to(b3rmark::kScene3d);
        dsp_add(kDspCpGather, dgt);
        for (std::size_t i = 0; i < n; ++i) {
            CpEntry& e = cpe_[i];
            if (!e.ok) {
                draw_item(fp, *e.it, ld);
                continue;
            }
            CpGroup& g = cpg_[std::size_t(e.group)];
            if (cp_mode_ == 2) {   // CV_PAL only
                if (cp_draw_group(fp, g)) {
                    ++cp_diag_parts_;
                    continue;
                }
                cp_draw_one(fp, e);
                continue;
            }
            if (g.n > 1 && g.state == 1) continue;   // drawn with its group
            if (cp_mode_ == 1 && g.n > 1 && g.state == 0 && g.m[0] == i) {   // order only
                for (unsigned k = 0; k < g.n; ++k) cp_draw_one(fp, cpe_[g.m[k]]);
                cp_diag_parts_ += g.n;
                if (live_pass_ && cp_order_) cp_c_.ordered += g.n - 1;
                g.state = 1;
                continue;
            }
            if (g.n > 1 && g.state == 0 && g.m[0] == i) g.state = cp_draw_group(fp, g) ? 1 : 2;
            if (g.state == 1) continue;
            ++cp_c_.singles;
            cp_draw_one(fp, e);
        }
        carq_.clear();
    }
    // a part alone, with the decisions and values made for the grouping (draw_item's path for a car part)
    void cp_draw_one(const FrameParams& fp, const CpEntry& e) {
        const DrawItem& it = *e.it;
        b3rmark::M rm_dc(b3rmark::kDcSelect);
        PreScope pre_scope(*this, it, 0);   // DRAWPROF: a car draw
        dsel_t_ = 0;   // (its selection was the gather's)
        car_count(e.s);
        car_emit(fp, it, buffers_[it.vertices], buffers_[it.indices], e.s, &e.u, &e.g, rm_dc);
    }
    void cp_set(void* buf, Prog& p, const char* name, const float* v, unsigned n, unsigned nfull) {
        Prog::Param* q = p.slot(name);
        if (!q->p) return;
        if (q->direct == -2 || q->direct_n != nfull) {
            q->direct = direct_offset(q->p, nfull);
            q->direct_n = nfull;
        }
        if (q->direct >= 0) std::memcpy(static_cast<float*>(buf) + q->direct, v, std::size_t(n) * 4);
        else sceGxmSetUniformDataF(buf, q->p, 0, n, v);
    }
    // a CV_PAL program's uniforms at direct offsets (Prog::lay_off, found once; false: some value not direct)
    static constexpr int kPlN = 12;
    static constexpr const char* kPlName[kPlN] = {"view_proj", "sh", "eye", "view_dir", "zone", "deform", "vfog",
                                                  "pal_model", "pal_light", "pal_base", "pal_full", "pal_k"};
    static constexpr unsigned kPlLen[kPlN] = {16, 16, 4, 4, 8 * 16, 4, 4, 16 * kPalN, 16 * kPalN, 4 * kPalN, 4 * kPalN, 4 * kPalN};
    bool cp_lay(Prog& p) { return car_lay(p, kPlName, kPlLen, kPlN, false); }
    bool cp_draw_group(const FrameParams&, const CpGroup& gr) {
        const CpEntry& h = cpe_[gr.m[0]];
        Variant* pv = variant(true, kCarPalV + h.s.vform);
        if (!pv) {
            ++cp_c_.notready;
            return false;
        }
        SceGxmFragmentProgram* f = fragment_program(*h.s.cfp, pv->prog, BlendKey{});
        if (!f) {
            ++cp_c_.refused;
            std::printf("[b3gfx] WP-I car palette: car_v_pal%d's pairing refused by the patcher: the palette off\n", h.s.vform);
            std::fflush(stdout);
            cp_on_ = false;
            return false;
        }
        const std::uint8_t* geo = nullptr;
        unsigned nidx = 0, vbytes = 0;
        if (!cp_geo(gr, &geo, &nidx, &vbytes)) return false;
        const DrawItem& hit = *h.it;
        b3rmark::M rm_dc(b3rmark::kDcState);
        PreScope pre_scope(*this, hit, 0);   // DRAWPROF: one car draw
        for (unsigned k = 0; k < gr.n; ++k) car_count(cpe_[gr.m[k]].s);
        Prog& vprog = pv->prog;
        set_vp(pv->vp);
        set_fp(f);
        depth_state(true, true);
        set_cull(SCE_GXM_CULL_NONE);
        car_bind(h.s, hit);
        rm_dc.to(b3rmark::kDcUni);
        const CarVU& u = h.u;
        void* vu = nullptr;
        reserve_v(&vu);
        if (vu && cp_lay(vprog)) {   // the found places (set()'s offsets), the arrays' first gr.n entries
            float* b = static_cast<float*>(vu);
            const short* o = vprog.lay_off;
            auto put = [&](int i, const float* v, unsigned nf) { if (o[i] >= 0 && v) std::memcpy(b + o[i], v, nf * 4u); };
            put(0, u.view_proj, 16);
            put(1, u.sh, 16);
            put(2, u.eye, 4);
            put(3, u.vd, 4);
            if (h.s.c->zones > 0) put(4, u.zone, 8 * 16);
            put(5, u.deform, 4);
            if (h.s.cvf) put(6, u.vfog, 4);
            for (unsigned k = 0; k < gr.n; ++k) {
                const CarVU& m = cpe_[gr.m[k]].u;
                if (o[7] >= 0) std::memcpy(b + o[7] + 16 * k, m.model, 64);
                if (o[8] >= 0) std::memcpy(b + o[8] + 16 * k, m.light, 64);
                if (o[9] >= 0) std::memcpy(b + o[9] + 4 * k, m.base, 16);
                if (o[10] >= 0) std::memcpy(b + o[10] + 4 * k, m.full, 16);
                if (o[11] >= 0) {
                    const float pk[4] = {m.vd[3], 0.0f, 0.0f, 0.0f};
                    std::memcpy(b + o[11] + 4 * k, pk, 16);
                }
            }
        } else {
            set(vu, vprog, "view_proj", u.view_proj, 16);
            set(vu, vprog, "sh", u.sh, 16);
            set(vu, vprog, "eye", u.eye, 4);
            set(vu, vprog, "view_dir", u.vd, 4);
            if (h.s.c->zones > 0) set(vu, vprog, "zone", u.zone, 8 * 16);
            set(vu, vprog, "deform", u.deform, 4);
            if (h.s.cvf) set(vu, vprog, "vfog", u.vfog, 4);
            float pm[kPalN * 16], pl[kPalN * 16], pb[kPalN * 4], pf[kPalN * 4], pk[kPalN * 4];
            for (unsigned k = 0; k < gr.n; ++k) {
                const CarVU& m = cpe_[gr.m[k]].u;
                std::memcpy(pm + 16 * k, m.model, 16 * sizeof(float));   // (by address)
                std::memcpy(pl + 16 * k, m.light, 16 * sizeof(float));
                std::memcpy(pb + 4 * k, m.base, 4 * sizeof(float));
                std::memcpy(pf + 4 * k, m.full, 4 * sizeof(float));
                pk[4 * k] = m.vd[3];
                pk[4 * k + 1] = pk[4 * k + 2] = pk[4 * k + 3] = 0.0f;
            }
            cp_set(vu, vprog, "pal_model", pm, 16 * gr.n, 16 * kPalN);
            cp_set(vu, vprog, "pal_light", pl, 16 * gr.n, 16 * kPalN);
            cp_set(vu, vprog, "pal_base", pb, 4 * gr.n, 4 * kPalN);
            cp_set(vu, vprog, "pal_full", pf, 4 * gr.n, 4 * kPalN);
            cp_set(vu, vprog, "pal_k", pk, 4 * gr.n, 4 * kPalN);
        }
        vu_ok_ = 0;   // (the context's vertex buffer holds no draw_car values now)
        CarFU g = h.g;
        g.prog = f;
        CarSel hs = h.s;
        car_write_fu(hs, g, ureuse_ && fast_ && b1_);
        rm_dc.to(b3rmark::kDcDraw);
        set_stream(geo);
        ++stats_.draws;
        ++draws_;
        tris_ += nidx / 3;
        if (cp_mode_ == 0) {   // (the check split's draws not counted)
            ++cp_c_.merged_draws;
            cp_c_.merged_parts += gr.n;
        }
        sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, reinterpret_cast<const std::uint32_t*>(geo + vbytes), nidx);
        return true;
    }
    // the group's vertex copy (cached by the buffers' write serials and the parts' index ranges in order)
    bool cp_geo(const CpGroup& gr, const std::uint8_t** geo, unsigned* nidx, unsigned* vbytes) {
        const DrawItem& h = *cpe_[gr.m[0]].it;
        const Buf& vb = buffers_[h.vertices];
        const Buf& ib = buffers_[h.indices];
        std::uint32_t key[2 * kPalN + 6];
        key[0] = h.vertices;
        key[1] = h.indices;
        key[2] = std::uint32_t(vb.ver);
        key[3] = std::uint32_t(vb.ver >> 32);
        key[4] = std::uint32_t(ib.ver);
        key[5] = std::uint32_t(ib.ver >> 32);
        for (unsigned k = 0; k < gr.n; ++k) {
            key[6 + 2 * k] = cpe_[gr.m[k]].it->first_index;
            key[7 + 2 * k] = cpe_[gr.m[k]].it->index_count;
        }
        const std::size_t nk = 6 + 2 * std::size_t(gr.n);
        const std::uint64_t hash = cp_hash(key, nk);
        auto f = cp_map_.find(hash);
        if (f != cp_map_.end()) {
            CpGeo& c = *f->second;
            if (c.vb == key[0] && c.ib == key[1] && c.vver == vb.ver && c.iver == ib.ver && c.ranges.size() == 2 * std::size_t(gr.n) &&
                std::memcmp(c.ranges.data(), key + 6, c.ranges.size() * 4) == 0) {
                c.used = frames_;
                *geo = static_cast<const std::uint8_t*>(cp_mem_.base) + c.off;
                *nidx = c.nidx;
                *vbytes = c.bytes - c.nidx * 4;
                return true;
            }
        }
        // a drained ring: nothing built until the GPU is past every dropped entry, then the ring from its start
        if (cp_drain_until_) {
            if (frames_ < cp_drain_until_) {
                ++cp_c_.draining;
                return false;
            }
            cp_fifo_.clear();
            cp_byoff_.clear();
            cp_map_.clear();
            cp_head_ = 0;
            cp_drain_until_ = 0;
        }
        // a new copy: at most cp_builds_max_ a frame (the check split's builds uncapped)
        if (cp_build_frame_ != frames_) {
            cp_build_frame_ = frames_;
            cp_builds_ = 0;
        }
        if (cp_mode_ == 0 && cp_builds_ >= cp_builds_max_) {
            ++cp_c_.capped;
            return false;
        }
        ++cp_builds_;
        if (cp_mem_state_ == 0) {
            GpuTag gt_mem1_carpal(kGpuTagCarpal);   // the census's tag
            cp_mem_state_ = gpu_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, cp_mb_ * 1024u * 1024u, SCE_GXM_MEMORY_ATTRIB_READ, cp_mem_) ? 1 : -1;
            std::printf("[b3gfx] WP-I car palette: vertex copies (%u MB ring) %s\n", cp_mb_, cp_mem_state_ > 0 ? "ready" : "NOT MADE (off)");
            std::fflush(stdout);
        }
        if (cp_mem_state_ < 0) return false;
        // the parts' indices read once (GPU memory: one bulk copy each), each part's vertices copied once with its slot
        const std::size_t nv_buf = vb.cap / sizeof(Vertex);
        if (cp_stamp_.size() < nv_buf) {
            cp_stamp_.assign(nv_buf, 0);
            cp_remap_.assign(nv_buf, 0);
        }
        cp_idx_.clear();
        cp_src_.clear();
        for (unsigned k = 0; k < gr.n; ++k) {
            const DrawItem& it = *cpe_[gr.m[k]].it;
            if (++cp_stamp_id_ == 0) {   // (the stamps wrapped: cleared)
                std::fill(cp_stamp_.begin(), cp_stamp_.end(), 0u);
                cp_stamp_id_ = 1;
            }
            const std::size_t at = cp_idx_.size();
            cp_idx_.resize(at + it.index_count);
            std::memcpy(cp_idx_.data() + at, static_cast<const std::uint32_t*>(ib.mem) + it.first_index, std::size_t(it.index_count) * 4);
            for (std::size_t q = at; q < cp_idx_.size(); ++q) {
                const std::uint32_t v = cp_idx_[q];
                if (v >= nv_buf) {
                    ++cp_c_.badidx;
                    return false;
                }
                if (cp_stamp_[v] != cp_stamp_id_) {
                    cp_stamp_[v] = cp_stamp_id_;
                    cp_remap_[v] = std::uint32_t(cp_src_.size() / 2);
                    cp_src_.push_back(v);
                    cp_src_.push_back(k);
                }
                cp_idx_[q] = cp_remap_[v];
            }
        }
        const unsigned nv = unsigned(cp_src_.size() / 2);
        const unsigned vb_bytes = align_up(nv * unsigned(sizeof(Vertex)), 16u);
        const unsigned bytes = align_up(vb_bytes + unsigned(cp_idx_.size()) * 4u, 16u);
        std::uint8_t* dst = cp_alloc(bytes);
        if (!dst) return false;
        const std::uint8_t* src = static_cast<const std::uint8_t*>(vb.mem);
        alignas(4) std::uint8_t vtx[sizeof(Vertex)];
        for (unsigned j = 0; j < nv; ++j) {
            std::memcpy(vtx, src + std::size_t(cp_src_[2 * j]) * sizeof(Vertex), sizeof vtx);
            vtx[offsetof(Vertex, rgba)] = std::uint8_t(cp_src_[2 * j + 1]);   // the part's slot (car_v.cg CV_PAL `part`)
            std::memcpy(dst + std::size_t(j) * sizeof(Vertex), vtx, sizeof vtx);
        }
        std::memcpy(dst + vb_bytes, cp_idx_.data(), cp_idx_.size() * 4);
        CpGeo& c = cp_fifo_.back();   // (cp_alloc pushed it)
        c.vb = key[0];
        c.ib = key[1];
        c.vver = vb.ver;
        c.iver = ib.ver;
        c.ranges.assign(key + 6, key + nk);
        c.nidx = unsigned(cp_idx_.size());
        c.bytes = vb_bytes + c.nidx * 4;
        c.used = frames_;
        c.hash = hash;
        cp_map_[hash] = &c;
        ++cp_c_.built;
        *geo = dst;
        *nidx = c.nidx;
        *vbytes = vb_bytes;
        return true;
    }
    // `bytes` from the ring; a new entry pushed at the back. The head goes through the entries by offset: one the GPU may still
    // read (used in the last kCpBusy frames) is skipped, any other dropped; past the end it wraps once; no room in a whole
    // turn: nullptr (the group drawn part by part this frame, "ring busy")
    std::uint8_t* cp_alloc(unsigned bytes) {
        const unsigned cap = cp_mem_.size;
        if (bytes > cap / 2) {
            ++cp_c_.toobig;
            return nullptr;
        }
        auto drop = [&](std::map<unsigned, std::list<CpGeo>::iterator>::iterator b) {
            const CpGeo& o = *b->second;
            auto m = cp_map_.find(o.hash);
            if (m != cp_map_.end() && m->second == &o) cp_map_.erase(m);
            cp_fifo_.erase(b->second);
            return cp_byoff_.erase(b);
        };
        bool wrapped = false;
        for (;;) {
            if (cp_head_ + bytes > cap) {
                if (wrapped) {
                    ++cp_c_.busy;
                    return nullptr;
                }
                wrapped = true;
                cp_head_ = 0;
            }
            // (entries never straddle the head: it only moves to an entry's end, a new entry's end or 0)
            auto b = cp_byoff_.lower_bound(cp_head_);
            bool moved = false;
            while (b != cp_byoff_.end() && b->first < cp_head_ + bytes) {
                const CpGeo& o = *b->second;
                if (o.used + kCpBusy > frames_) {   // busy: the head past it
                    cp_head_ = o.off + o.bytes;
                    ++cp_skips_;
                    moved = true;
                    break;
                }
                b = drop(b);
            }
            if (!moved) break;
        }
        cp_fifo_.emplace_back();
        CpGeo& c = cp_fifo_.back();
        c.off = cp_head_;
        c.bytes = bytes;
        c.used = frames_;
        cp_byoff_[c.off] = std::prev(cp_fifo_.end());
        std::uint8_t* p = static_cast<std::uint8_t*>(cp_mem_.base) + cp_head_;
        cp_head_ += bytes;
        return p;
    }
    // The frame offscreen without the palette, then with it in each of `modes` (cp_mode_), byte for byte against the first;
    // `used`: parts drawn through merged draws (mode 0) / the split's path (1, 2)
    struct CpCmp {
        bool ok = false;
        std::size_t differ = 0, pixels = 0;
        std::uint64_t used = 0;
        unsigned maxd = 0;          // the largest channel difference
        std::uint64_t sumd = 0;     // and their sum over every channel (mean over the differing pixels' channels)
        std::size_t total = 0;      // pixels compared
    };
    void cp_compare(const FrameParams& fp, const Items& items, const int* modes, int nm, CpCmp* out) {
        std::vector<std::uint8_t> s0, s1;
        const bool keep = cp_force_off_;
        const int keep_mode = cp_mode_;
        cp_force_off_ = true;
        const bool c = draw_offscreen(kW, kH, fp, items, s0);
        cp_force_off_ = false;
        for (int m = 0; m < nm; ++m) {
            CpCmp& r = out[m];
            cp_mode_ = modes[m];
            const std::uint64_t u0 = cp_c_.merged_parts, d0 = cp_diag_parts_;
            const bool d = draw_offscreen(kW, kH, fp, items, s1);
            r.used = cp_mode_ == 0 ? cp_c_.merged_parts - u0 : cp_diag_parts_ - d0;
            r.differ = r.pixels = r.total = 0;
            r.maxd = 0;
            r.sumd = 0;
            for (std::size_t i = 0; c && d && i + 3 < s0.size() && i + 3 < s1.size(); i += 4) {
                std::size_t k = 0;
                for (int ch = 0; ch < 4; ++ch) {
                    const unsigned dd = unsigned(std::abs(int(s0[i + ch]) - int(s1[i + ch])));
                    k += dd != 0;
                    r.sumd += dd;
                    if (dd > r.maxd) r.maxd = dd;
                }
                r.differ += k;
                r.pixels += k != 0;
                ++r.total;
            }
            r.ok = c && d && s0.size() == s1.size();
        }
        cp_mode_ = keep_mode;
        cp_force_off_ = keep;
    }
    static const char* cp_verdict(const CpCmp& r) { return !r.ok ? "NOT CHECKED" : r.differ ? "DIFFER" : "identical"; }
    // a compare's size: bytes / pixels differing, the largest channel difference and the mean over the differing
    // channels, the differing pixels' share of the frame
    static std::string cp_amount(const CpCmp& r) {
        char b[200];
        std::snprintf(b, sizeof b, "%zu bytes / %zu pixels differ; max %u, mean %.2f a differing channel; %.4f%% of %zu pixels", r.differ, r.pixels,
                      r.maxd, r.differ ? double(r.sumd) / double(r.differ) : 0.0, r.total ? 100.0 * double(r.pixels) / double(r.total) : 0.0,
                      r.total);
        return b;
    }
    // which of the palette's two changes differs: the order (car_v, the groups' order) or CV_PAL's arithmetic (each
    // part alone at its place)
    void cp_split(const FrameParams& fp, const Items& items, const char* who) {
        const int modes[2] = {1, 2};
        CpCmp r[2];
        cp_compare(fp, items, modes, 2, r);
        std::printf("[b3gfx] WP-I2 car palette split (%s) frame %llu: order only (car_v, the groups' order) %llu parts: %s (%s); CV_PAL only "
                    "(each part alone at its place) %llu parts: %s (%s)\n",
                    who, (unsigned long long)frames_, (unsigned long long)r[0].used, cp_verdict(r[0]), cp_amount(r[0]).c_str(),
                    (unsigned long long)r[1].used, cp_verdict(r[1]), cp_amount(r[1]).c_str());
    }
    // B3VITA_GXM_CARPAL_VERIFY: frames with >= 16 parts merged, checked up to n times (default 4, >= kCpVerifyGap frames
    // apart). In the equivalent mode a difference is measured, not acted on
    void cp_verify(const FrameParams& fp, const Items& items) {
        if (cp_verify_ != 1 || !cp_on_ || !fast_ || !variants_) return;
        // (cheap gate: the last live frame merged >= 16 parts, so the variants and copies exist; order mode: >= 16 parts grouped)
        const std::uint64_t used_now = cp_order_ ? cp_c_.ordered : cp_c_.merged_parts;
        const std::uint64_t live = used_now - cp_verify_mark_;
        cp_verify_mark_ = used_now;
        if (live < 16 || frames_ < cp_verify_next_) return;
        const int mode0 = cp_order_ ? 1 : 0;
        CpCmp r;
        cp_compare(fp, items, &mode0, 1, &r);
        cp_verify_mark_ = cp_order_ ? cp_c_.ordered : cp_c_.merged_parts;
        if (r.ok && r.used < 16) return;   // (the variants compiling / the copies being made: a later frame)
        ++cp_verify_tries_;
        if (!r.ok && cp_verify_tries_ < 3) return;
        ++cp_verify_done_;
        const bool bad = !r.ok || r.differ;
        const bool off = !r.ok || (r.differ && !cp_equiv_);
        if (off || int(cp_verify_done_) >= cp_verify_left_) cp_verify_ = 2;
        else cp_verify_next_ = frames_ + kCpVerifyGap;
        std::printf("[b3gfx] WP-I car palette check (B3VITA_GXM_CARPAL_VERIFY) frame %llu: %llu car parts through %s: %s (%s; check %u "
                    "of %d)%s\n",
                    (unsigned long long)frames_, (unsigned long long)r.used,
                    cp_order_ ? "their groups' order (CPU-60, B3VITA_GXM_CARPAL 3)" : "merged draws", cp_verdict(r), cp_amount(r).c_str(),
                    cp_verify_done_, cp_verify_left_,
                    off ? (cp_order_ ? ": the car order off" : ": the car palette off")
                        : bad ? " (WP-X equivalent mode, B3VITA_GXM_CARPAL 2: kept on)" : "");
        if (bad && r.ok && !cp_order_) cp_split(fp, items, "check");   // which part differs (the palette still live for it)
        if (off) cp_on_ = false;
        std::fflush(stdout);
    }
    // B3VITA_GXM_SELFTEST's pair (selftest()), with the split
    void cp_selftest(const FrameParams& fp, const Items& items) {
        if (!cp_on_) return;
        if (cp_order_) {   // the order mode alone (list order against the groups' order)
            const int mode1 = 1;
            CpCmp r;
            cp_compare(fp, items, &mode1, 1, &r);
            ++cp_runs_;
            if (!r.ok || r.differ) ++cp_bad_;
            std::printf("[b3gfx] selftest frame %llu (CPU-60 car order, B3VITA_GXM_CARPAL 3): %llu parts in their groups' order: %s (%s; %u of %u "
                        "checks differ)\n",
                        (unsigned long long)frames_, (unsigned long long)r.used, cp_verdict(r), cp_amount(r).c_str(), cp_bad_, cp_runs_);
            return;
        }
        const int modes[3] = {0, 1, 2};
        CpCmp r[3];
        cp_compare(fp, items, modes, 3, r);
        ++cp_runs_;
        if (!r[0].ok || r[0].differ) ++cp_bad_;
        if (r[0].ok) {   // the largest difference seen and the mean over the run's self-tests
            cp_st_max_ = std::max(cp_st_max_, r[0].maxd);
            cp_st_px_ += r[0].pixels;
            cp_st_tot_ += r[0].total;
        }
        std::printf("[b3gfx] selftest frame %llu (WP-I car palette, B3VITA_GXM_CARPAL %d): %llu car parts through merged draws: %s (%s; %u of %u "
                    "checks differ; WP-X so far: max %u, %.4f%% of the pixels compared)\n",
                    (unsigned long long)frames_, cp_equiv_ ? 2 : 1, (unsigned long long)r[0].used, cp_verdict(r[0]), cp_amount(r[0]).c_str(),
                    cp_bad_, cp_runs_, cp_st_max_, cp_st_tot_ ? 100.0 * double(cp_st_px_) / double(cp_st_tot_) : 0.0);
        std::printf("[b3gfx] WP-I2 car palette split (selftest) frame %llu: order only (car_v, the groups' order) %llu parts: %s (%s); CV_PAL only "
                    "(each part alone at its place) %llu parts: %s (%s)\n",
                    (unsigned long long)frames_, (unsigned long long)r[1].used, cp_verdict(r[1]), cp_amount(r[1]).c_str(),
                    (unsigned long long)r[2].used, cp_verdict(r[2]), cp_amount(r[2]).c_str());
    }
    unsigned cp_st_max_ = 0;
    std::uint64_t cp_st_px_ = 0, cp_st_tot_ = 0;
    // the 300-frame line
    void cp_line() {
        cp_path_line();
        if (!cp_on_ && cp_verify_ != 2) return;
        const double n = 300.0;
        const CpCounters& a = cp_c_;
        const CpCounters& b = cp_last_;
        const double md = double(a.merged_draws - b.merged_draws) / n, mp = double(a.merged_parts - b.merged_parts) / n;
        std::printf("[b3gfx] WP-I car palette (B3VITA_GXM_CARPAL %d) a frame: %.1f merged draws of %.1f car parts (-%.1f draws); %.1f parts "
                    "queued, %.1f drawn alone, %.1f run ends (blended / not ready); groups drawn part by part: variant not ready %.1f, copies "
                    "capped %.1f, ring busy %.1f, too big %.1f, bad index %.1f; copies made %.1f; %zu cached (%u of %u KB at the head); check %s; "
                    "WP-I2: ring resets %llu (groups drawn part by part while it drained %.1f); WP-X: busy copies skipped by the head %.1f%s\n",
                    cp_on_ ? (cp_equiv_ ? 2 : 1) : 0, md, mp, mp - md, double(a.queued - b.queued) / n, double(a.singles - b.singles) / n, double(a.barrier - b.barrier) / n,
                    double(a.notready - b.notready) / n, double(a.capped - b.capped) / n, double(a.busy - b.busy) / n, double(a.toobig - b.toobig) / n,
                    double(a.badidx - b.badidx) / n, double(a.built - b.built) / n, cp_fifo_.size(), cp_head_ / 1024u, unsigned(cp_mem_.size / 1024u),
                    cp_verify_ == 2 ? "done" : cp_verify_ == 1 ? "pending" : "off", (unsigned long long)(a.resets - b.resets),
                    double(a.draining - b.draining) / n, double(cp_skips_ - cp_skips_last_) / n, cp_adj_ ? "; neighbours only (B3VITA_GXM_CARPAL_ADJ 1)" : "");
        if (cp_order_)
            std::printf("[b3gfx] CPU-60 car order (B3VITA_GXM_CARPAL 3, %s) a frame: %.1f parts drawn in their group's run (moved next to "
                        "their group's first part), %.1f parts queued, %.1f alone\n",
                        cp_on_ ? "on" : "OFF", double(a.ordered - b.ordered) / n, double(a.queued - b.queued) / n, double(a.singles - b.singles) / n);
        cp_last_ = cp_c_;
        cp_skips_last_ = cp_skips_;
    }

    // ---- car_select's memo (B3VITA_GXM_CARSEL_MEMO, default 1; under B3VITA_GXM_FAST) ----
    // car_select's result depends on a part's few CarParams decisions, the frame's fog / sun switches, the car switches and
    // which variants are ready; parts whose result depends on geometry are never memoised. Keyed by all of it and dropped when
    // a variant is adopted (cs_epoch_). B3VITA_GXM_CARSEL_CHECK=<n> (default 300): every n-th frame each hit is chosen afresh
    // and compared; a difference turns the memo off.
    bool cs_on_ = [] { const char* e = std::getenv("B3VITA_GXM_CARSEL_MEMO"); return !(e && *e == '0'); }();
    const int cs_check_ = [] { const char* e = std::getenv("B3VITA_GXM_CARSEL_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 300; }();
    std::uint32_t cs_epoch_ = 1;
    struct CsKey {
        std::uint32_t flags = 0, fix = 0, fade = 0;
        bool operator==(const CsKey& o) const { return flags == o.flags && fix == o.fix && fade == o.fade; }
    };
    struct CsMemo {
        CsKey k;
        std::uint32_t epoch = 0;
        bool ok = false;
        CarSel s;
    };
    static constexpr unsigned kCsSlots = 64;
    CsMemo cs_tab_[kCsSlots];
    std::uint64_t cs_hit_ = 0, cs_miss_ = 0, cs_checked_ = 0, cs_last_hit_ = 0, cs_last_miss_ = 0;
    // false: not memoisable
    bool cs_key(const FrameParams& fp, const CarParams& c, CsKey& k) const {
        if (!cs_on_ || !fast_) return false;
        if (caropq_ && c.alpha_as && c.fade == 1.0f) return false;   // CARAS (the part's texels and geometry)
        if (fogproof_ && !fogproof_force_off_) return false;
        const int em = p4_car_noenv_ && live_pass_ ? 0 : c.env_mode;
        const unsigned emk = em < 1 ? 0u : em == 1 ? 1u : em == 2 ? 2u : 3u;   // (car_select reads env_mode < 1 / == 1 / else; float(env_mode) in mode.z)
        if (em > 2 || em < 0) return false;
        std::uint32_t f = 0;
        auto bit = [&f](int n, bool v) { if (v) f |= 1u << n; };
        bit(0, c.alpha_as);
        f |= emk << 1;
        bit(3, c.reflect > 0.0f);
        bit(4, c.env_colour[0] > 100.0f);
        bit(5, c.env_texture < textures_.size());
        bit(6, c.env_frame_units);
        bit(7, c.zones <= 0 || (cz0_on_ && cz0_part_));   // (car_select set cz0_part_ for this part)
        bit(8, fp.fog_colour[3] > 0.5f);
        bit(9, fp.sun_colour[3] > 0.5f);
        bit(10, fog_tab_ != nullptr);
        bit(11, carvar_ && !carvar_force_off_);
        bit(12, carfold_ && !carfold_force_off_);
        bit(13, carfast_ && !carfast_force_off_);
        bit(14, vfog_live());
        bit(15, vfog_car_off_);
        bit(16, carvv_ && !carvv_force_off_);
        bit(17, carshare_);
        bit(18, caropq_);
        bit(19, g2_carmsk_live());
        bit(20, hza_part_);
        bit(22, fp_msaa_ != SCE_GXM_MULTISAMPLE_NONE);   // MSAA (b3gfx_gxm_msaa.inc): the MSAA scene's programs (0 without B3VITA_MSAA)
        bit(23, fp_msaa_ == SCE_GXM_MULTISAMPLE_2X);     // 2X and 4X programs apart (L1's 2X scene beside L0's 4X)
        if (rd_cs_key(c, f, k.fix, k.fade)) {
            k.flags = f;
            return true;
        }
        k.flags = f;
        std::memcpy(&k.fix, &c.fix, 4);
        std::memcpy(&k.fade, &c.fade, 4);
        return true;
    }
    static unsigned cs_slot(const CsKey& k) {
        std::uint32_t h = k.flags * 0x9E3779B1u ^ k.fix * 0x85EBCA77u ^ k.fade * 0xC2B2AE3Du;
        return (h ^ (h >> 15)) % kCsSlots;
    }
    // ---- The memo 4-way (B3VITA_GXM_HV_MEMO, default 0) ----
    // 1: the same keys and epochs in 64 sets of 4 ways (the direct 64 slots thrash when a vehicle alternates two keys sharing
    // a slot); a hit returns what a direct slot would. 2: also every hit chosen afresh and compared each frame.
    const int hvm_mode_ = [] { const char* e = std::getenv("B3VITA_GXM_HV_MEMO"); return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0; }();
    static constexpr unsigned kHvmSets = 64, kHvmWays = 4;
    struct HvmSet {
        CsKey k[kHvmWays];
        std::uint32_t epoch[kHvmWays] = {};
        std::uint32_t used[kHvmWays] = {};   // the last use's tick (LRU)
        bool ok[kHvmWays] = {};
    };
    HvmSet hvm_set_[kHvmSets];
    CarSel hvm_sel_[kHvmSets][kHvmWays];
    std::uint32_t hvm_tick_ = 0;
    std::uint64_t hvm_cold_ = 0, hvm_evict_ = 0, hvm_last_cold_ = 0, hvm_last_evict_ = 0;
    static_assert(kHvmSets == kCsSlots, "HV-REC M1: cs_slot() picks the set");
    // true: the set holds `ck` in this epoch (`way` its way; its last use bumped)
    bool hvm_find(const CsKey& ck, unsigned set, unsigned& way) {
        HvmSet& h = hvm_set_[set];
        for (unsigned w = 0; w < kHvmWays; ++w)
            if (h.epoch[w] == cs_epoch_ && h.k[w] == ck) {
                h.used[w] = ++hvm_tick_;
                way = w;
                return true;
            }
        return false;
    }
    void hvm_put(const CsKey& ck, unsigned set, bool ok, const CarSel& s) {
        HvmSet& h = hvm_set_[set];
        unsigned w = 0, live = 0;
        for (unsigned i = 0; i < kHvmWays; ++i) {
            if (h.epoch[i] != cs_epoch_) { w = i; live = kHvmWays + 1; break; }   // a way of another epoch: free
            ++live;
            if (h.used[i] < h.used[w]) w = i;
        }
        if (live == kHvmWays) ++hvm_evict_;
        else ++hvm_cold_;
        h.k[w] = ck;
        h.epoch[w] = cs_epoch_;
        h.used[w] = ++hvm_tick_;
        h.ok[w] = ok;
        hvm_sel_[set][w] = s;
    }
    void hvm_line() {
        const double n = 300.0;
        std::printf("[b3gfx] HV-REC M1 car_select memo (B3VITA_GXM_HV_MEMO %d: %s) a frame: misses %.1f cold, %.1f evicted (the slot / set held "
                    "other keys)\n",
                    hvm_mode_, hvm_mode_ ? "64 sets x 4 ways" : "direct, 64 slots", double(hvm_cold_ - hvm_last_cold_) / n,
                    double(hvm_evict_ - hvm_last_evict_) / n);
        hvm_last_cold_ = hvm_cold_;
        hvm_last_evict_ = hvm_evict_;
    }
    static bool cs_same(const CarSel& a, const CarSel& b) {
        return a.cvf == b.cvf && a.cvv == b.cvv && a.cfp == b.cfp && a.f == b.f && a.cb.key() == b.cb.key() && a.opq_drawn == b.opq_drawn &&
               a.use_var == b.use_var && a.var_fog == b.var_fog && a.env == b.env && a.env_mode == b.env_mode && a.vform == b.vform && a.cnt == b.cnt &&
               a.hza == b.hza && a.venv == b.venv && a.skynd == b.skynd;   // (CARHZA, CARVENV, SKYND)
    }
    void cs_line() {
        if (!cs_on_ && !cs_checked_) return;
        const double n = 300.0;
        std::printf("[b3gfx] WP-I car_select memo (B3VITA_GXM_CARSEL_MEMO %d) a frame: %.1f hits, %.1f chosen afresh; %llu hits checked: identical\n",
                    cs_on_ ? 1 : 0, double(cs_hit_ - cs_last_hit_) / n, double(cs_miss_ - cs_last_miss_) / n, (unsigned long long)cs_checked_);
        cs_last_hit_ = cs_hit_;
        cs_last_miss_ = cs_miss_;
        hvm_line();
    }
