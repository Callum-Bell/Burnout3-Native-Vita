    // ==== The 960 race's texture fetch: a census per class, a start micro-benchmark, one-level textures ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: bind_tex (g15_bind), the variant adoption (g15_label), class_log
    // (g15_census), the start checks (g15_bench), the 300-frame log (g15_line), create_texture / create_prepared
    // (Tex::given), make_tex_mips / prep_mips and make_pal / prep_pal (MIP1).
    // B3VITA_GPU_TEXCENSUS=1 (log only):
    //   (a) with B3VITA_GPU_CLASSLOG, per class: draws, triangles, screen area by format, chain length, LOD bins (each
    //       triangle's isotropic 0.5 log2(texels / pixels) at level 0: GXM takes the larger axis, so the real level is >=
    //       this), texel bytes a pixel, unique texel MB a frame, the working set and where it lives; then the 12 textures
    //       with the most area. The cars' env sky has no UV: area only.
    //   (b) per fragment program: texture unit 0's binds and whether it is a dependent read (the GXP header's texunit flags,
    //       4 bits a unit: 1 non-dependent, 2 dependent).
    // B3VITA_GPU_TEXBENCH=1 (at start, ~4 s): a 256 x 256 16-colour chain in each format drawn as 8 additive full-screen
    //   layers at 0.5 / 1 / 2 / 4 texels a pixel, trilinear and nearest mip, non-dependent and dependent reads: ms a layer.
    // B3VITA_GPU_MIP1=1 (not exact where minified): a texture the game gives with one level (the PS2 drew those with TEX1
    //   MXL 0) is made with that one level, no generated chain: P8 / P4 swizzled (or RGBA past 256 colours), bilinear.
    static int g15_env(const char* k, int d) { const char* e = std::getenv(k); return e && *e ? std::atoi(e) : d; }
    const bool g15_tex_ = g15_env("B3VITA_GPU_TEXCENSUS", 0) == 1;
    const int g15_bench_ = g15_env("B3VITA_GPU_TEXBENCH", 0);
    bool mip1_ = g15_env("B3VITA_GPU_MIP1", 0) == 1;
    std::uint64_t mip1_n_ = 0;   // textures made with one level by MIP1
    // ---- (b) the programs ----
    struct G15Prog { std::string name; std::uint64_t binds = 0; bool said = false; };
    std::unordered_map<const SceGxmProgram*, G15Prog> g15_progs_;
    static std::uint32_t g15_rd32(const SceGxmProgram* p, unsigned off) {
        std::uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const std::uint8_t*>(p) + off, 4);
        return v;
    }
    static std::uint16_t g15_rd16(const SceGxmProgram* p, unsigned off) {
        std::uint16_t v = 0;
        std::memcpy(&v, reinterpret_cast<const std::uint8_t*>(p) + off, 2);
        return v;
    }
    // unit 0's kind from the header's texunit flags (offset 0x1C: units 0-7, 4 bits each)
    static const char* g15_kind(const SceGxmProgram* p, int unit = 0) {
        if (!p) return "-";
        const unsigned f = (g15_rd32(p, 0x1C) >> (4 * unit)) & 0xFu;
        return f & 2u ? "DEPENDENT" : f & 1u ? "non-dependent" : "-";
    }
    void g15_say(const SceGxmProgram* p, const std::string& name) {
        // + the instruction counts (Vita3K's SceGxmProgram: primary_program_instr_count at 0x3C, the phase count at
        // 0x3A, secondary_program_instr_count at 0x44: the per-pixel program and the once-a-draw uniform program)
        std::printf("[b3gfx] GPU-15 program %s: texture units 0x%08x (tex %s, unit 1 %s, unit 2 %s), flags 0x%08x, %u bytes, PA %u SA %u T %u / %u; "
                    "instr %u (phases %u), secondary %u\n",
                    name.c_str(), unsigned(g15_rd32(p, 0x1C)), g15_kind(p, 0), g15_kind(p, 1), g15_kind(p, 2), unsigned(g15_rd32(p, 0x14)),
                    unsigned(g15_rd32(p, 0x08)), unsigned(g15_rd16(p, 0x30)), unsigned(g15_rd16(p, 0x32)), unsigned(g15_rd32(p, 0x34)),
                    unsigned(g15_rd16(p, 0x38)), unsigned(g15_rd32(p, 0x3C)), unsigned(g15_rd16(p, 0x3A)), unsigned(g15_rd32(p, 0x44)));
    }
    // the variant adoption (fragment variants only): its name, and its line once
    void g15_label(const SceGxmProgram* p, bool vertex, int key) {
        if (!g15_tex_ || !p || vertex) return;
        char b[48];
        if (key == kCarUbF) std::snprintf(b, sizeof b, "car_f_ub");
        else if (key == kCarOpqF) std::snprintf(b, sizeof b, "car_f_opq");
        else if (car_var_key(key)) std::snprintf(b, sizeof b, "car_f_%d", key);
        else std::snprintf(b, sizeof b, "mesh_f_%02x", unsigned(key));
        G15Prog& g = g15_progs_[p];
        g.name = b;
        if (!g.said) {
            g.said = true;
            g15_say(p, g.name);
        }
    }
    // bind_tex: a bind of "tex" counted by program (before bind_tex's same-descriptor skip: every draw)
    void g15_bind(const Prog& p, const char* name) {
        if (name[0] != 't' || name[1] != 'e' || name[2] != 'x' || name[3] != 0 || !p.prog) return;
        ++g15_progs_[p.prog].binds;
    }
    std::string g15_name(const SceGxmProgram* p, const G15Prog& g) const {
        if (!g.name.empty()) return g.name;
        if (p == mesh_f_.prog) return "mesh_f (uber)";
        if (p == car_f_.prog) return "car_f (uber)";
        if (p == copy_f_.prog) return "copy_f";
        if (p == present_f_.prog) return "present_f";
        if (p == spec_f_.prog) return "specular_f";
        return "other";
    }
    void g15_line() {
        if (!g15_tex_) return;
        std::vector<std::pair<const SceGxmProgram*, const G15Prog*>> v;
        std::uint64_t all = 0, dep = 0;
        for (const auto& kv : g15_progs_)
            if (kv.second.binds) {
                v.push_back({kv.first, &kv.second});
                all += kv.second.binds;
                if (g15_rd32(kv.first, 0x1C) & 2u) dep += kv.second.binds;
            }
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second->binds > b.second->binds; });
        std::string line;
        char b[160];
        for (std::size_t i = 0; i < v.size() && i < 14; ++i) {
            std::snprintf(b, sizeof b, "%s%s %.1f (%s; PA %u SA %u I %u)", i ? "; " : "", g15_name(v[i].first, *v[i].second).c_str(),
                          double(v[i].second->binds) / 300.0, g15_kind(v[i].first, 0), unsigned(g15_rd16(v[i].first, 0x30)),
                          unsigned(g15_rd16(v[i].first, 0x32)), unsigned(g15_rd32(v[i].first, 0x3C)));
            line += b;
        }
        std::printf("[b3gfx] GPU-15 programs by binds of 'tex' a frame (300 frames; %.1f a frame, %.1f through a DEPENDENT unit 0; MIP1 %d, %llu "
                    "one-level textures): %s\n",
                    double(all) / 300.0, double(dep) / 300.0, mip1_ ? 1 : 0, (unsigned long long)mip1_n_, line.c_str());
        for (auto& kv : g15_progs_) kv.second.binds = 0;
    }
    // ---- (a) the census ----
    static constexpr int kG15Cls = 11;
    static int g15_atest(const DrawItem& it) {   // draw_item's alpha-test choice before the AOPQ proof (p4_skip case 5)
        const unsigned test = it.gs_test;
        if (it.shading == Shading::kSimple) return it.blend == Blend::kAlphaTest && it.alpha_ref > 0.0f;
        return (test & 1u) && ((test >> 12) & 3u) == 0 && ((test >> 1) & 7u) != 1;
    }
    static int g15_class(const DrawItem& it) {
        if (it.overlay) return 10;
        if (is_line(it)) return -1;
        if (it.post_fog) return 9;
        if (it.effect) return 8;
        if (it.shading == Shading::kCar) return 6;
        if (it.shading == Shading::kSky) return 0;
        if (it.blend == Blend::kAlpha) return 5;
        const bool at = g15_atest(it);
        return it.instance[3] >= 0.0f ? (at ? 4 : 3) : (at ? 2 : 1);
    }
    // 0 P4, 1 P8 swizzled, 2 P8 linear, 3 RGBA swizzled, 4 RGBA linear, 5 other
    static int g15_fmt(const Tex& t) {
        const SceGxmTextureFormat f = sceGxmTextureGetFormat(&t.t);
        if (f == SCE_GXM_TEXTURE_FORMAT_P4_ABGR) return 0;
        if (f == SCE_GXM_TEXTURE_FORMAT_P8_ABGR) return t.swz ? 1 : 2;
        if (f == SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR || f == SCE_GXM_TEXTURE_FORMAT_A8B8G8R8) return t.swz ? 3 : 4;
        return 5;
    }
    static double g15_bpt(int fmt) { return fmt == 0 || fmt == 5 ? 0.5 : fmt <= 2 ? 1.0 : 4.0; }   // (other: UBC1's 0.5)
    std::uint64_t g15_chain_bytes(const Tex& t) const {
        const unsigned lv = std::max(1u, unsigned(sceGxmTextureGetMipmapCount(&t.t)));
        const int f = g15_fmt(t);
        std::uint64_t b = f == 1 || f == 2 || f == 0 ? 1024 : 0;
        for (unsigned k = 0; k < lv; ++k) {
            const int lw = std::max(1, t.w >> k), lh = std::max(1, t.h >> k);
            const std::uint64_t px = t.swz ? std::uint64_t(swz_dim(t.w >> k)) * swz_dim(t.h >> k) : std::uint64_t(align_up(unsigned(lw), 8u)) * lh;
            b += f == 0 ? (std::uint64_t(pf4_dim(t.w >> k)) * pf4_dim(t.h >> k) + 1) / 2 : std::uint64_t(double(px) * g15_bpt(f));
        }
        return b;
    }
    struct G15Acc {
        std::uint64_t d = 0, t = 0;
        double area = 0, fmt[7] = {}, lv[3] = {}, gen1 = 0, lam[5] = {}, past = 0, bytes_px = 0, uniq = 0, where[4] = {};
        std::vector<std::uint32_t> tex;
    };
    struct G15Top { std::uint32_t id; int cls; double area, lam_sum; };
    void g15_census(const FrameParams& fp, const Items& items, std::uint64_t rf) {
        if (!g15_tex_) return;
        static const char* const kName[kG15Cls] = {"sky", "track opaque", "track alpha-tested", "instances opaque", "instances alpha-tested",
                                                   "blended track", "cars", "cars' env sky", "effects", "post-fog", "2D"};
        G15Acc acc[kG15Cls];
        std::vector<G15Top> top;
        const double kPx = double(kW) * double(kH);
        for (const DrawItem& it : items) {
            const int c = g15_class(it);
            if (c < 0) continue;
            G15Acc& A = acc[c];
            ++A.d;
            A.t += it.index_count / 3;
            const bool has = it.textured && it.texture < textures_.size() && textures_[it.texture].mem;
            const Tex* tx = has ? &textures_[it.texture] : nullptr;
            const int fmt = tx ? g15_fmt(*tx) : 6;
            const int n = tx ? std::max(1, int(sceGxmTextureGetMipmapCount(&tx->t))) : 1;
            const int where = tx ? pool_.where_of(tx->mem) : 0;
            if (tx) A.tex.push_back(it.texture);
            if (c == 10 || it.vertices >= buffers_.size() || it.indices >= buffers_.size()) continue;   // (2D: no area)
            const Buf& vb = buffers_[it.vertices];
            const Buf& ib = buffers_[it.indices];
            if (!vb.mem || !ib.mem || std::size_t(it.first_index + it.index_count) * 4 > ib.cap) continue;
            float M[16];
            for (int cc = 0; cc < 4; ++cc)
                for (int r = 0; r < 4; ++r) {
                    float s = 0.0f;
                    for (int k = 0; k < 4; ++k) s += fp.view_proj[k * 4 + r] * it.model[cc * 4 + k];
                    M[cc * 4 + r] = s;
                }
            const std::uint32_t* x = static_cast<const std::uint32_t*>(ib.mem) + it.first_index;
            const Vertex* vv = static_cast<const Vertex*>(vb.mem);
            const std::size_t nv = vb.cap / sizeof(Vertex);
            const double tw = tx ? double(tx->w) : 1.0, th = tx ? double(tx->h) : 1.0;
            double darea = 0, dlam = 0;
            for (std::uint32_t i = 0; i + 2 < it.index_count; i += 3) {
                float sx[3], sy[3], ux[3], uy[3], cxs[3], cys[3];
                bool ok = true;
                for (int j = 0; j < 3 && ok; ++j) {
                    const std::uint32_t q = x[i + std::uint32_t(j)];
                    if (q >= nv) { ok = false; break; }
                    const float* p = vv[q].pos;
                    const float cx = M[0] * p[0] + M[4] * p[1] + M[8] * p[2] + M[12], cy = M[1] * p[0] + M[5] * p[1] + M[9] * p[2] + M[13];
                    const float cw = M[3] * p[0] + M[7] * p[1] + M[11] * p[2] + M[15];
                    if (!(cw > 1e-3f)) { ok = false; break; }
                    sx[j] = cx / cw;
                    sy[j] = cy / cw;
                    cxs[j] = std::clamp(sx[j], -1.0f, 1.0f);
                    cys[j] = std::clamp(sy[j], -1.0f, 1.0f);
                    ux[j] = vv[q].uv[0];
                    uy[j] = vv[q].uv[1];
                }
                if (!ok) continue;
                const double a = 0.5 * std::fabs(double((cxs[1] - cxs[0]) * (cys[2] - cys[0]) - (cxs[2] - cxs[0]) * (cys[1] - cys[0]))) * kPx / 4.0;
                if (a <= 0.0) continue;
                darea += a;
                A.area += a;
                A.fmt[fmt] += a;
                A.where[where] += a;
                if (!tx) continue;
                A.lv[n == 1 ? 0 : n <= 4 ? 1 : 2] += a;
                if (tx->given == 1 && n > 1) A.gen1 += a;
                if (c == 6 || c == 0 || c == 1 || c == 2 || c == 3 || c == 4 || c == 5 || c == 8 || c == 9) {
                    const double full = 0.5 * std::fabs(double((sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]))) * kPx / 4.0;
                    const double ta = 0.5 * std::fabs(double((ux[1] - ux[0]) * (uy[2] - uy[0]) - (ux[2] - ux[0]) * (uy[1] - uy[0]))) * tw * th;
                    const double tpp = full > 1e-9 ? ta / full : 0.0;
                    const double lam = tpp > 1e-12 ? 0.5 * std::log2(tpp) : -20.0;
                    const double lvl = std::clamp(lam, 0.0, double(n - 1));
                    const double tl = tpp / std::pow(4.0, lvl);
                    A.lam[lam < 0 ? 0 : lam < 1 ? 1 : lam < 2 ? 2 : lam < 3 ? 3 : 4] += a;
                    if (tl > 2.0) A.past += a;
                    A.bytes_px += a * g15_bpt(fmt);
                    A.uniq += a * tl * g15_bpt(fmt);
                    dlam += a * lam;
                }
            }
            if (tx && darea > 0) top.push_back({it.texture, c, darea, dlam});
            if (c == 6 && darea > 0) {   // the cars' env sky: the part's area, its texture
                const CarParams& cp = it.car();
                if (cp.env_texture < textures_.size() && textures_[cp.env_texture].mem) {
                    const Tex& e = textures_[cp.env_texture];
                    G15Acc& E = acc[7];
                    ++E.d;
                    E.area += darea;
                    const int ef = g15_fmt(e);
                    E.fmt[ef] += darea;
                    E.where[pool_.where_of(e.mem)] += darea;
                    E.bytes_px += darea * g15_bpt(ef);
                    E.tex.push_back(cp.env_texture);
                }
            }
        }
        double tot_area = 0, tot_uniq = 0, tot_past = 0, tot_rgba = 0;
        for (int c = 0; c < kG15Cls; ++c) {
            G15Acc& A = acc[c];
            if (!A.d) continue;
            std::sort(A.tex.begin(), A.tex.end());
            A.tex.erase(std::unique(A.tex.begin(), A.tex.end()), A.tex.end());
            std::uint64_t ws = 0;
            for (std::uint32_t id : A.tex) ws += g15_chain_bytes(textures_[id]);
            const double ar = A.area > 0 ? A.area : 1.0;
            auto pc = [&](double v) { return 100.0 * v / ar; };
            if (c != 7) {
                tot_area += A.area;
                tot_uniq += A.uniq;
                tot_past += A.past;
                tot_rgba += A.fmt[3] + A.fmt[4];
            }
            std::printf("[b3gfx] GPU-15 texture census race frame %llu %s: %llu draws, %.1f k t, %.2f screens; by area P4 %.0f / P8 swizzled %.0f / P8 "
                        "linear %.0f / RGBA swizzled %.0f / RGBA linear %.0f / other %.0f / untextured %.0f %%; one level %.0f / 2-4 %.0f / 5+ %.0f %%, a "
                        "one-level texture's generated chain %.0f %%; LOD <0 %.0f / 0-1 %.0f / 1-2 %.0f / 2-3 %.0f / 3+ %.0f %%, past the last level "
                        "%.0f %%; texel bytes a pixel %.2f, unique texel MB a frame %.2f; %zu textures, %llu KB; CDRAM %.0f / phycont %.0f / user %.0f "
                        "/ ? %.0f %%\n",
                        (unsigned long long)rf, kName[c], (unsigned long long)A.d, double(A.t) / 1e3, A.area / kPx, pc(A.fmt[0]), pc(A.fmt[1]),
                        pc(A.fmt[2]), pc(A.fmt[3]), pc(A.fmt[4]), pc(A.fmt[5]), pc(A.fmt[6]), pc(A.lv[0]), pc(A.lv[1]), pc(A.lv[2]), pc(A.gen1),
                        pc(A.lam[0]), pc(A.lam[1]), pc(A.lam[2]), pc(A.lam[3]), pc(A.lam[4]), pc(A.past), A.bytes_px / ar, A.uniq / 1048576.0,
                        A.tex.size(), (unsigned long long)(ws >> 10), pc(A.where[1]), pc(A.where[2]), pc(A.where[3]), pc(A.where[0]));
        }
        // the textures with the most area (one row per texture: its draws' area summed)
        std::sort(top.begin(), top.end(), [](const G15Top& a, const G15Top& b) { return a.id != b.id ? a.id < b.id : a.cls < b.cls; });
        std::vector<G15Top> by;
        for (const G15Top& t : top) {
            if (!by.empty() && by.back().id == t.id) {
                by.back().area += t.area;
                by.back().lam_sum += t.lam_sum;
            } else by.push_back(t);
        }
        std::sort(by.begin(), by.end(), [](const G15Top& a, const G15Top& b) { return a.area > b.area; });
        static const char* const kF[7] = {"P4", "P8s", "P8l", "RGBAs", "RGBAl", "other", "-"};
        std::string line;
        char b[200];
        for (std::size_t i = 0; i < by.size() && i < 12; ++i) {
            const Tex& t = textures_[by[i].id];
            std::snprintf(b, sizeof b, "%s#%u %dx%d %s %d/%d lv (%s) %.3f scr LOD %.1f", i ? "; " : "", unsigned(by[i].id), t.w, t.h, kF[g15_fmt(t)],
                          std::max(1, int(sceGxmTextureGetMipmapCount(&t.t))), int(t.given), kName[by[i].cls], by[i].area / kPx,
                          by[i].area > 0 ? by[i].lam_sum / by[i].area : 0.0);
            line += b;
        }
        std::printf("[b3gfx] GPU-15 texture census race frame %llu: 3D %.2f screens, RGBA %.0f %%, past the last level %.0f %%, unique texel MB "
                    "%.2f; most area (levels made / given): %s\n",
                    (unsigned long long)rf, tot_area / kPx, tot_area > 0 ? 100.0 * tot_rgba / tot_area : 0.0, tot_area > 0 ? 100.0 * tot_past / tot_area : 0.0,
                    tot_uniq / 1048576.0, line.c_str());
        std::fflush(stdout);
    }
    // ---- the start micro-benchmark ----
    Prog g15_bv_, g15_bf_[3];
    SceGxmVertexProgram* g15_bvp_ = nullptr;
    void g15_bench() {
        if (g15_bench_ <= 0) return;
        static const char* kV =
            "void main(float2 corner : POSITION, uniform float4 uvs, out float4 o_pos : POSITION, out float2 v_uv : TEXCOORD0)\n"
            "{ v_uv = corner * uvs.xy + uvs.zw; o_pos = float4(corner.x * 2.0 - 1.0, 1.0 - corner.y * 2.0, 0.0, 1.0); }\n";
        static const char* kF[3] = {
            "float4 main(float2 v_uv : TEXCOORD0, uniform float4 k) : COLOR { return float4(v_uv * k.x, k.y, k.z); }\n",
            "float4 main(float2 v_uv : TEXCOORD0, uniform sampler2D scene : TEXUNIT0, uniform float4 k) : COLOR { return tex2D(scene, v_uv) * k.x; }\n",
            "float4 main(float2 v_uv : TEXCOORD0, uniform sampler2D scene : TEXUNIT0, uniform float4 k) : COLOR { return tex2D(scene, v_uv * k.yz + k.ww) * k.x; }\n"};
        static const char* kFn[3] = {"g15_bench_f0.cg", "g15_bench_f1.cg", "g15_bench_f2.cg"};
        g15_bv_.prog = compile("g15_bench_v.cg", kV, true);
        bool ok = g15_bv_.prog && sceGxmShaderPatcherRegisterProgram(patcher_, g15_bv_.prog, &g15_bv_.id) >= 0 &&
                  (g15_bvp_ = vertex_program(g15_bv_, true)) != nullptr;
        for (int i = 0; ok && i < 3; ++i) {
            g15_bf_[i].prog = compile(kFn[i], kF[i], false);
            ok = g15_bf_[i].prog && sceGxmShaderPatcherRegisterProgram(patcher_, g15_bf_[i].prog, &g15_bf_[i].id) >= 0;
        }
        Off* o = ok ? offscreen_target(kW, kH) : nullptr;
        if (!o) {
            std::printf("[b3gfx] GPU-15 texture bench: NOT RUN (programs or the target not made)\n");
            return;
        }
        g15_say(g15_bf_[1].prog, "g15_bench_f1 (non-dependent)");
        g15_say(g15_bf_[2].prog, "g15_bench_f2 (dependent)");
        // the textures (the counters kept and put back, as pf4_selftest)
        const TexCount tc0 = tc_;
        const std::uint64_t pn0 = pal_n_, sn0 = swz_n_, mm0 = mipmapped_, pfn0 = pf4_n_, pfe0 = pf4_elig_, pfs0 = pf4_saved_, m10 = mip1_n_;
        const std::int64_t ps0 = pal_saved_;
        const auto st0 = stats_;
        const int pal0 = pal_;
        const bool swz0 = swz_on_, pf40 = pf4_on_, mip10 = mip1_;
        std::uint32_t seed = 1515u;
        auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
        std::uint32_t pal[16];
        for (std::uint32_t& c : pal) c = rnd() | 0xFF000000u;
        constexpr int kS = 256;
        std::vector<std::vector<std::uint8_t>> lv;
        std::vector<TextureLevel> tl;
        for (int k = 0;; ++k) {
            const int s = std::max(1, kS >> k);
            std::vector<std::uint8_t> v(std::size_t(s) * s * 4);
            for (std::size_t i = 0; i < v.size(); i += 4) std::memcpy(&v[i], &pal[rnd() % 16], 4);
            lv.push_back(std::move(v));
            if (s == 1) break;
        }
        for (std::size_t k = 0; k < lv.size(); ++k) tl.push_back({std::max(1, kS >> int(k)), std::max(1, kS >> int(k)), lv[k].data()});
        const std::vector<TextureLevel> tl1 = {tl[0]};
        struct Case { const char* name; Tex t; bool ok = false; };
        Case cs[8] = {{"P4 swizzled", {}}, {"P8 swizzled", {}}, {"P8 linear", {}}, {"RGBA swizzled", {}}, {"RGBA linear", {}},
                      {"UBC1 swizzled", {}}, {"P8 swizzled one level", {}}, {"RGBA swizzled one level", {}}};
        auto mk = [&](Case& c, int palv, bool swz, bool p4, bool one, int want) {
            pal_ = palv;
            swz_on_ = swz && swz0;
            pf4_on_ = p4 && pf40;
            mip1_ = one;
            c.ok = make_tex_mips(c.t, one ? tl1 : tl) && g15_fmt(c.t) == want;
        };
        mk(cs[0], pal0 > 0 ? pal0 : 1, true, true, false, 0);
        mk(cs[1], pal0 > 0 ? pal0 : 1, true, false, false, 1);
        mk(cs[2], pal0 > 0 ? pal0 : 1, false, false, false, 2);
        mk(cs[3], 0, true, false, false, 3);
        mk(cs[4], 0, false, false, false, 4);
        mk(cs[6], pal0 > 0 ? pal0 : 1, true, false, true, 1);
        mk(cs[7], 0, true, false, true, 3);
        {   // UBC1: random blocks (timing only), the levels' blocks of the padded sides
            std::size_t bytes = 4096;
            int n = 0;
            for (int k = 0; (kS >> k) >= 1; ++k, ++n) bytes += std::size_t(std::max(1u, (swz_dim(kS >> k) + 3) / 4)) * std::max(1u, (swz_dim(kS >> k) + 3) / 4) * 8;
            std::uint8_t* mem = static_cast<std::uint8_t*>(pool_.alloc(unsigned(bytes), 128));
            if (mem) {
                for (std::size_t i = 0; i < bytes; i += 4) {
                    const std::uint32_t r = rnd();
                    std::memcpy(mem + i, &r, 4);
                }
                cs[5].ok = sceGxmTextureInitSwizzled(&cs[5].t.t, mem, SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR, kS, kS, unsigned(n)) >= 0;
                cs[5].t.mem = mem;
                cs[5].t.w = cs[5].t.h = kS;
                cs[5].t.swz = true;
            }
        }
        pal_ = pal0;
        swz_on_ = swz0;
        pf4_on_ = pf40;
        mip1_ = mip10;
        tc_ = tc0;
        pal_n_ = pn0;
        swz_n_ = sn0;
        mipmapped_ = mm0;
        pal_saved_ = ps0;
        stats_ = st0;
        pf4_n_ = pfn0;
        pf4_elig_ = pfe0;
        pf4_saved_ = pfs0;
        mip1_n_ = m10;
        // one timed scene: 8 additive full-screen layers
        const BlendKey add = blend(SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FUNC_ADD,
                                   SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ONE);
        constexpr int kLayers = 8;
        auto scene = [&](int fi, const SceGxmTexture* t, float d) -> double {
            SceGxmFragmentProgram* f = fragment_program(g15_bf_[fi], g15_bv_, add);
            if (!f) return -1.0;
            double best = 1e30;
            for (int rep = 0; rep < 3; ++rep) {
                cur_w_ = kW;
                cur_h_ = kH;
                const std::uint64_t t0 = now_ns();
                sceGxmBeginScene(ctx_, 0, o->rt, nullptr, nullptr, nullptr, &o->out_surf, &o->ds);
                state_forget();
                set_full_viewport();
                set_vp(g15_bvp_);
                set_fp(f);
                set_depth(SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_WRITE_DISABLED);
                set_cull(SCE_GXM_CULL_NONE);
                if (t) bind_tex(g15_bf_[fi], "scene", *t);
                for (int l = 0; l < kLayers; ++l) {
                    const float uvs[4] = {d * float(kW) / float(kS), d * float(kH) / float(kS), 0.37f * float(l), 0.11f * float(l)};
                    const float k[4] = {1.0f / 8.0f, 1.0f, 1.0f, 0.0f};
                    void* vb = nullptr;
                    reserve_v(&vb);
                    set(vb, g15_bv_, "uvs", uvs, 4);
                    void* fb = nullptr;
                    reserve_f(&fb);
                    set(fb, g15_bf_[fi], "k", k, 4);
                    vu_ok_ = fu_ok_ = 0;
                    set_stream(corners_);
                    sceGxmDraw(ctx_, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, tri_idx_, 3);
                }
                sceGxmEndScene(ctx_, nullptr, nullptr);
                sceGxmFinish(ctx_);
                best = std::min(best, double(now_ns() - t0) / 1e6);
            }
            state_forget();
            return best / kLayers;
        };
        static const float kD[4] = {0.5f, 1.0f, 2.0f, 4.0f};
        double base[4];
        for (int j = 0; j < 4; ++j) base[j] = scene(0, nullptr, kD[j]);
        std::printf("[b3gfx] GPU-15 texture bench (B3VITA_GPU_TEXBENCH 1; 960x544, %d additive full-screen layers a scene, min of 3; a 256x256 "
                    "chain of 16 colours): the untextured layer %.3f / %.3f / %.3f / %.3f ms at 0.5 / 1 / 2 / 4 texels a pixel\n",
                    kLayers, base[0], base[1], base[2], base[3]);
        for (Case& c : cs) {
            if (!c.ok) {
                std::printf("[b3gfx] GPU-15 texture bench %s: not made\n", c.name);
                continue;
            }
            std::string line;
            char b[160];
            for (int mip = 0; mip < 2; ++mip)
                for (int dep = 0; dep < 2; ++dep) {
                    SceGxmTexture t = c.t.t;
                    sceGxmTextureSetMinFilter(&t, SCE_GXM_TEXTURE_FILTER_LINEAR);
                    sceGxmTextureSetMagFilter(&t, SCE_GXM_TEXTURE_FILTER_LINEAR);
                    sceGxmTextureSetUAddrMode(&t, SCE_GXM_TEXTURE_ADDR_REPEAT);
                    sceGxmTextureSetVAddrMode(&t, SCE_GXM_TEXTURE_ADDR_REPEAT);
                    if (sceGxmTextureGetMipmapCount(&t) > 1)
                        sceGxmTextureSetMipFilter(&t, mip ? SCE_GXM_TEXTURE_MIP_FILTER_DISABLED : SCE_GXM_TEXTURE_MIP_FILTER_ENABLED);
                    double v[4];
                    for (int j = 0; j < 4; ++j) v[j] = scene(1 + dep, &t, kD[j]) - base[j];
                    std::snprintf(b, sizeof b, "%s%s %s %.3f / %.3f / %.3f / %.3f", line.empty() ? "" : "; ", mip ? "nearest mip" : "trilinear",
                                  dep ? "dependent" : "non-dependent", v[0], v[1], v[2], v[3]);
                    line += b;
                }
            std::printf("[b3gfx] GPU-15 texture bench %s (%llu KB, %d levels): ms a layer over the untextured one at 0.5 / 1 / 2 / 4 texels a "
                        "pixel: %s\n",
                        c.name, (unsigned long long)(g15_chain_bytes(c.t) >> 10), std::max(1, int(sceGxmTextureGetMipmapCount(&c.t.t))), line.c_str());
            std::fflush(stdout);
        }
        cur_w_ = kW;
        cur_h_ = kH;
    }
