    // ==== The alpha-tested draws split by triangle (B3VITA_GPU_ATSPLIT=<bits>, default 0) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: the ALATE flush in scene_pass's phase 1 (ats_draw), draw_item
    // (ats_nodisc_, ats_idx_ / ats_cnt_), clear_resources (ats_clear), draw_frame (ats_frame, ats_verify), the 300-frame log.
    // The discard is the cost (a punch-through object breaks the tile's deferral). For each draw ALATE defers, once per draw
    // and texture (cached by buffers, write serials, index range, alpha grid, TEST_1, instance alpha, UV scroll), each
    // triangle is classed by its own UV box over the AlphaGrid of every level and its vertices' alpha:
    //   bit 1: PASS (atest_passes' rule with the triangle's bounds): drawn first, without the discard (FV_ATEST 0);
    //   bit 2: FAIL (every pixel fails; AFAIL KEEP): not drawn;
    //   the rest: drawn after, with the discard.
    // The parts come from one index array of the draw's own (pool memory, at most B3VITA_GPU_ATSPLIT_KB, default 4096), drawn
    // with the item itself at its own place. Exact but for a same-depth tie inside one draw (ALATE's own kind of tie).
    // B3VITA_GPU_ATSPLIT_BUDGET=<n> (default 300000): alpha-grid blocks visited a frame for new entries. Off with PRE,
    // FRAMEUB, the replay, probe 4 / probe modes. B3VITA_GPU_ATSPLIT_VERIFY=<n> (default 1): checked offscreen; a difference
    // turns it off unless B3VITA_GPU_ATSPLIT_KEEP=1. A/B: B3VITA_GPU_AB=ATSPLIT.
    static int ats_env_i(const char* k, int d) { const char* e = std::getenv(k); return e && *e ? std::atoi(e) : d; }
    const int ats_bits_env_ = std::clamp(ats_env_i("B3VITA_GPU_ATSPLIT", 0), 0, 3);
    int ats_bits_ = ats_bits_env_;   // this frame's (the A/B harness: B3VITA_GPU_AB=ATSPLIT, gpu960_values)
    const int ats_verify_ = std::max(0, ats_env_i("B3VITA_GPU_ATSPLIT_VERIFY", 1));
    const bool ats_keep_ = ats_env_i("B3VITA_GPU_ATSPLIT_KEEP", 0) == 1;
    const long ats_budget_frame_ = std::max(1000, ats_env_i("B3VITA_GPU_ATSPLIT_BUDGET", 300000));
    const std::size_t ats_cap_ = std::size_t(std::max(64, ats_env_i("B3VITA_GPU_ATSPLIT_KB", 4096))) << 10;
    // B3VITA_GPU_ATSPLIT_ENTRIES (default 4096): the cache's entries at most (a prop whose instance alpha fades makes a new
    // key each value); past it a new key is drawn as before (counted "map full")
    const std::size_t ats_max_ents_ = std::size_t(std::max(64, ats_env_i("B3VITA_GPU_ATSPLIT_ENTRIES", 4096)));
    bool ats_dead_ = false, ats_force_off_ = false;
    const std::uint32_t* ats_idx_ = nullptr;   // draw_item: the index pointer / count in place of the item's (one part)
    std::uint32_t ats_cnt_ = 0;
    bool ats_nodisc_ = false;                  // draw_item: the part's triangles all pass (the variant without discard)
    long ats_budget_ = 0;
    std::size_t ats_bytes_ = 0;
    int ats_vstate_ = 0;                       // 0 the first check to do, 1 done
    struct AtsKey {
        std::uint32_t v, i, first, count, tex, test, inst, scroll, bits;
        std::uint64_t vver, iver;
        const void* ag;
        bool operator==(const AtsKey& o) const {
            return v == o.v && i == o.i && first == o.first && count == o.count && tex == o.tex && test == o.test && inst == o.inst &&
                   scroll == o.scroll && bits == o.bits && vver == o.vver && iver == o.iver && ag == o.ag;
        }
    };
    struct AtsHash {
        std::size_t operator()(const AtsKey& k) const {
            std::uint64_t h = 1469598103934665603ull;
            auto mix = [&h](std::uint64_t x) { h = (h ^ x) * 1099511628211ull; };
            mix(k.v); mix(k.i); mix(k.first); mix(k.count); mix(k.tex); mix(k.test); mix(k.inst); mix(k.scroll); mix(k.bits); mix(k.vver); mix(k.iver);
            mix(std::uint64_t(reinterpret_cast<std::uintptr_t>(k.ag)));
            return std::size_t(h ^ (h >> 32));
        }
    };
    struct AtsEnt {
        std::shared_ptr<const Tex::AlphaGrid> ag;   // held: the key's grid pointer stays this grid's
        const std::uint32_t* idx = nullptr;          // pass part [0, np), rest [np, np + nr)
        std::uint32_t np = 0, nr = 0, nf = 0;        // indices
        bool none = false;                           // drawn as before (no gain / past the budget / no memory)
    };
    std::unordered_map<AtsKey, AtsEnt, AtsHash> ats_map_;
    struct AtsCount { std::uint64_t seen = 0, split = 0, np = 0, nr = 0, nf = 0, alldrop = 0; };
    AtsCount ats_c_;                                  // the 300-frame window
    std::uint64_t ats_split_total_ = 0, ats_nogain_ = 0, ats_toobig_ = 0, ats_nomem_ = 0, ats_checks_ = 0, ats_check_bad_ = 0, ats_full_ = 0;

    bool ats_live() const {
        return ats_bits_ > 0 && !ats_dead_ && !ats_force_off_ && fast_ && ub_mode_ == 0 && !pre_live() && !rr_on_ && !p4_filter_ &&
               !p4_half_ && !p4_nodiscard_ && probe_mode_ == 0 && probe3_ == 0;
    }
    void ats_clear() {   // clear_resources: the pool (and so every index array) goes
        ats_map_.clear();
        ats_bytes_ = 0;
    }
    void ats_frame() { ats_budget_ = ats_budget_frame_; }
    // the smallest / largest texel alpha byte the sampling of `tx` can read over a UV box (false: not known)
    static bool ats_box(const Tex& tx, double u0, double u1, double v0, double v1, bool cu, bool cv, long& budget, int& lo, int& hi) {
        if (!tx.ag) return false;
        int l = 255, m = 0;
        for (const Tex::AlphaGrid::Level& L : tx.ag->lv) {
            int xr[4], yr[4];
            const int nx = tex_ranges(u0, u1, L.w, cu, xr), ny = tex_ranges(v0, v1, L.h, cv, yr);
            if (!nx || !ny) return false;
            for (int a = 0; a < ny; ++a)
                for (int b = 0; b < nx; ++b) {
                    const int by0 = yr[2 * a] >> 2, by1 = yr[2 * a + 1] >> 2, bx0 = xr[2 * b] >> 2, bx1 = xr[2 * b + 1] >> 2;
                    budget -= long(by1 - by0 + 1) * long(bx1 - bx0 + 1);
                    if (budget < 0) return false;
                    for (int y = by0; y <= by1; ++y)
                        for (int x = bx0; x <= bx1; ++x) {
                            const std::size_t q = std::size_t(y) * L.gw + x;
                            l = std::min(l, int(L.mn[q]));
                            m = std::max(m, int(L.mx[q]));
                        }
                }
        }
        lo = l;
        hi = m;
        return true;
    }
    // every pixel of a triangle with these bounds fails the test (mesh_f.cg: a = floor(t.a x 128 x v_color.a), v_color.a
    // = the vertex (or instance) alpha byte / 128; t.a <= (hi + 1) / 255 with the filter's byte, the vertex value one
    // above for the interpolation)
    static bool ats_fails(const DrawItem& it, unsigned test, bool textured, int tex_hi, int vmax) {
        const unsigned atst = (test >> 1) & 7u, aref = (test >> 4) & 255u;
        if (atst != 5 && atst != 6) return false;
        const double thi = textured ? double(std::min(256, tex_hi + 1)) / 255.0 : 1.0;
        const double ahi = it.instance[3] >= 0.0f ? double(it.instance[3]) + 1.0 : double(vmax + 1);
        const double a = std::floor((textured ? thi * ahi : ahi) + 1e-3);
        return atst == 5 ? a < double(aref) : a <= double(aref);
    }
    const AtsEnt* ats_get(const DrawItem& it) {
        if (it.overlay || it.effect || it.shading == Shading::kCar || is_line(it)) return nullptr;
        const int model = int(it.shading);
        if (model != 1 && model != 2) return nullptr;
        if (model == 1 && (it.track_type == 1 || it.track_type == 2)) return nullptr;   // (the alpha is the specular term / texgen UVs)
        if (!it.index_count || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) return nullptr;
        const Buf& vb = buffers_[it.vertices];
        const Buf& ib = buffers_[it.indices];
        if (vb.dyn || ib.dyn || !vb.mem || !ib.mem || std::size_t(it.first_index + it.index_count) * 4 > ib.cap) return nullptr;
        const unsigned test = it.gs_test;
        const unsigned atst = (test >> 1) & 7u;
        if (atst != 5 && atst != 6) return nullptr;
        const bool textured = it.textured;
        const Tex& tx = it.texture < textures_.size() ? textures_[it.texture] : white_;
        if (textured && !tx.ag) return nullptr;
        AtsKey k{};
        k.v = it.vertices;
        k.i = it.indices;
        k.first = it.first_index;
        k.count = it.index_count;
        k.tex = textured ? it.texture : 0xFFFFFFFFu;
        k.test = test;
        k.bits = std::uint32_t(ats_bits_);
        std::memcpy(&k.inst, &it.instance[3], 4);
        std::memcpy(&k.scroll, &it.uv_scroll, 4);
        k.vver = vb.ver;
        k.iver = ib.ver;
        k.ag = textured ? static_cast<const void*>(tx.ag.get()) : nullptr;
        auto f = ats_map_.find(k);
        if (f != ats_map_.end()) return &f->second;
        if (ats_budget_ <= 0) return nullptr;   // (a later frame)
        if (ats_map_.size() >= ats_max_ents_) {
            ++ats_full_;
            return nullptr;
        }
        const bool whole = ats_budget_ >= ats_budget_frame_;
        AtsEnt e;
        if (textured) e.ag = tx.ag;
        const std::uint32_t* x = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
        const Vertex* vv = static_cast<const Vertex*>(vb.mem);
        const std::size_t nv = vb.cap / sizeof(Vertex);
        const bool cu = it.effect && it.clamp_uv, cv = cu;   // draw_item's sampling (non-overlay)
        const double scroll = double(it.uv_scroll);
        const float tint[4] = {it.tint[0], it.tint[1], it.tint[2], it.blend_fix};
        const float params[4] = {it.blend == Blend::kAlphaTest ? it.alpha_ref : 0.0f, it.lighting, 0.0f, float(model)};
        std::vector<std::uint32_t> pass, rest;
        pass.reserve(it.index_count);
        rest.reserve(it.index_count);
        std::uint32_t nf = 0;
        bool bad = false, over = false;
        for (std::uint32_t i = 0; i + 2 < it.index_count; i += 3) {
            double u0 = 1e30, u1 = -1e30, v0 = 1e30, v1 = -1e30;
            int vmin = 255, vmax = 0;
            for (int j = 0; j < 3; ++j) {
                const std::uint32_t q = x[i + std::uint32_t(j)];
                if (q >= nv) { bad = true; break; }
                const Vertex& V = vv[q];
                if (!std::isfinite(V.uv[0]) || !std::isfinite(V.uv[1])) { bad = true; break; }
                u0 = std::min(u0, double(V.uv[0]));
                u1 = std::max(u1, double(V.uv[0]));
                v0 = std::min(v0, double(V.uv[1]));
                v1 = std::max(v1, double(V.uv[1]));
                const int a = int((V.rgba >> 24) & 255u);
                vmin = std::min(vmin, a);
                vmax = std::max(vmax, a);
            }
            if (bad) break;
            int tl = 255, th = 255;
            bool known = true;
            if (textured) {
                known = ats_box(tx, u0 + scroll, u1 + scroll, v0, v1, cu, cv, ats_budget_, tl, th);
                if (!known && ats_budget_ < 0) { over = true; break; }
            }
            int kind = 0;   // 0 rest, 1 pass, 2 fail
            if (known && (ats_bits_ & 1) && at_rule(it, model, test, textured, tint, params, tl, vmin)) kind = 1;
            else if (known && (ats_bits_ & 2) && ats_fails(it, test, textured, th, vmax)) kind = 2;
            std::vector<std::uint32_t>* dst = kind == 1 ? &pass : kind == 0 ? &rest : nullptr;
            if (dst) dst->insert(dst->end(), x + i, x + i + 3);
            else nf += 3;
        }
        if (bad) e.none = true;
        else if (over) {
            if (!whole) return nullptr;   // (the next frame, with a whole budget)
            e.none = true;
            ++ats_toobig_;
        } else if (pass.empty() && !nf) {
            e.none = true;
            ++ats_nogain_;
        } else {
            const std::size_t n = pass.size() + rest.size(), bytes = std::max<std::size_t>(n, 4) * 4;
            void* m = ats_bytes_ + bytes <= ats_cap_ ? pool_.alloc(unsigned(bytes), 16) : nullptr;
            if (!m) {
                e.none = true;
                ++ats_nomem_;
            } else {
                ats_bytes_ += bytes;
                std::uint32_t* d = static_cast<std::uint32_t*>(m);
                if (!pass.empty()) std::memcpy(d, pass.data(), pass.size() * 4);
                if (!rest.empty()) std::memcpy(d + pass.size(), rest.data(), rest.size() * 4);
                e.idx = d;
                e.np = std::uint32_t(pass.size());
                e.nr = std::uint32_t(rest.size());
                e.nf = nf;
            }
        }
        if (e.none) e.ag.reset();
        return &(ats_map_[k] = std::move(e));
    }
    // ALATE's flush: true when the draw went through its split (or was wholly dropped)
    bool ats_draw(const FrameParams& fp, const DrawItem& it, const float ld[3]) {
        if (!ats_live()) return false;
        ++ats_c_.seen;
        const AtsEnt* e = ats_get(it);
        if (!e || e->none) return false;
        q_flush(fp, ld);   // (the runs before it, in order)
        ++ats_c_.split;
        ++ats_split_total_;
        ats_c_.np += e->np;
        ats_c_.nr += e->nr;
        ats_c_.nf += e->nf;
        if (!e->np && !e->nr) ++ats_c_.alldrop;
        if (e->np) {
            ats_idx_ = e->idx;
            ats_cnt_ = e->np;
            ats_nodisc_ = true;
            draw_item(fp, it, ld);
        }
        if (e->nr) {
            ats_idx_ = e->idx + e->np;
            ats_cnt_ = e->nr;
            ats_nodisc_ = false;
            draw_item(fp, it, ld);
        }
        ats_idx_ = nullptr;
        ats_cnt_ = 0;
        ats_nodisc_ = false;
        return true;
    }
    // draw_frame, before the live scenes: the check (see above)
    void ats_verify(const FrameParams& fp, const Items& items) {
        if (ats_bits_ <= 0 || ats_verify_ <= 0 || ats_dead_ || !ats_split_total_) return;   // (A/B: on the B side's frames)
        if (ats_vstate_ == 1 && (ats_verify_ <= 1 || frames_ % std::uint64_t(ats_verify_) != 0)) return;
        const AtsCount keep_c = ats_c_;
        const std::uint64_t keep_total = ats_split_total_;
        std::vector<std::uint8_t> s0, s1;
        ats_force_off_ = true;
        const bool c = draw_offscreen(kW, kH, fp, items, s0);
        ats_force_off_ = false;
        const std::uint64_t n0 = ats_c_.split;
        const bool d = draw_offscreen(kW, kH, fp, items, s1);
        const std::uint64_t used = ats_c_.split - n0;
        ats_c_ = keep_c;
        ats_split_total_ = keep_total;
        const bool ok = c && d && s0.size() == s1.size() && !s0.empty();
        if (ok && used == 0) return;   // (no split draw in this frame: a later one)
        ats_vstate_ = 1;
        ++ats_checks_;
        std::size_t differ = 0, rgb = 0, px = 0;
        int maxd = 0;
        for (std::size_t i = 0; ok && i < s0.size(); i += 4) {
            bool p = false;
            for (int ch = 0; ch < 4; ++ch) {
                const int dd = std::abs(int(s0[i + ch]) - int(s1[i + ch]));
                if (!dd) continue;
                ++differ;
                rgb += ch != 3;
                maxd = std::max(maxd, dd);
                p = true;
            }
            px += p;
        }
        if (!ok || differ) ++ats_check_bad_;
        const bool off = (!ok || differ) && !ats_keep_;
        if (off) ats_dead_ = true;
        std::printf("[b3gfx] GPU-13 ATSPLIT check (B3VITA_GPU_ATSPLIT_VERIFY %d) frame %llu: %llu draws split: %s (%zu bytes, %zu pixels, "
                    "RGB bytes %zu, max %d)%s\n",
                    ats_verify_, (unsigned long long)frames_, (unsigned long long)used, !ok ? "NOT CHECKED" : differ ? "DIFFER" : "identical",
                    differ, px, rgb, maxd, off ? ": off for the run" : (!ok || differ) ? " (B3VITA_GPU_ATSPLIT_KEEP 1: kept)" : "");
        std::fflush(stdout);
    }
    void ats_line() {
        if (ats_bits_env_ <= 0 && !ab_is("ATSPLIT")) return;
        std::printf("[b3gfx] GPU-13 ATSPLIT (B3VITA_GPU_ATSPLIT %d%s%s): deferred discard draws %.1f a frame, split %.1f a frame (no-discard part "
                    "%.2f k tris, discard part %.2f k tris, dropped %.2f k tris a frame; draws all dropped %.1f); entries %zu (no gain %llu, past "
                    "the budget %llu, no memory %llu; map full %llu), index memory %zu KB; checks %llu (%llu differ)\n",
                    ats_bits_env_, ab_is("ATSPLIT") ? ", A/B by frame parity" : "", ats_dead_ ? ", OFF for the run" : "", double(ats_c_.seen) / 300.0, double(ats_c_.split) / 300.0,
                    double(ats_c_.np) / 3.0 / 300e3, double(ats_c_.nr) / 3.0 / 300e3, double(ats_c_.nf) / 3.0 / 300e3, double(ats_c_.alldrop) / 300.0,
                    ats_map_.size(), (unsigned long long)ats_nogain_, (unsigned long long)ats_toobig_, (unsigned long long)ats_nomem_,
                    (unsigned long long)ats_full_, ats_bytes_ >> 10, (unsigned long long)ats_checks_, (unsigned long long)ats_check_bad_);
        ats_c_ = AtsCount{};
    }
