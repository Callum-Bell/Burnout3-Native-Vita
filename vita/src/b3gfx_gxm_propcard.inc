    // ==== The alpha-tested instanced props and foliage cards (options, not exact: the picture only; all default off) ====
    // (included in the GXM backend's class body; uses g2_near (punch.inc), draw_bounds, w_row, g19_rows / g19_box_plane
    // (gpu19.inc), item_discards; the hook: q_draw's head)
    // The class: an instance draw that instance_candidate takes and that keeps its alpha test. Its cost is the fill (each
    // discard layer shaded where it passes depth), so these levers leave cards out:
    // - B3NATIVE_PROP_CARD_DIST=<w>: a card whose nearest view depth (g2_near) is beyond w is not drawn.
    // - B3NATIVE_PROP_CARD_FOG=<f> (0 < f <= 1): a fogged card whose fog at its nearest point is >= f is not drawn.
    // - B3NATIVE_PROP_CARD_THIN=<p> (1-99) with B3NATIVE_PROP_CARD_THIN_DIST=<w>: beyond THIN_DIST a card is kept only when a
    //   hash of its placement mod 100 < p (the same cards every frame: no flicker).
    // - B3NATIVE_PROP_CARD_MAXSIZE=<units>: only cards whose box's largest extent is <= this are cut.
    // - B3NATIVE_PROP_CARD_SIDE_DEG=<deg>: the cuts only for cards outside this half-angle of the view axis (nothing ahead).
    // A card left out is left out of every pass (checks' offscreen frames too).
    // - B3VITA_GPU_PROPCARD_CENSUS=1 (measurement): the class's cards a frame by nearest depth band: draws, triangles, screens
    //   (an upper bound), mean fog, wholly off-frame boxes, and each band's cards outside the cone.
    static double pc_env(const char* k, double hi) { const char* e = std::getenv(k); return e && *e ? std::clamp(std::atof(e), 0.0, hi) : 0.0; }
    const double pc_dist_ = pc_env("B3NATIVE_PROP_CARD_DIST", 1e9);
    const double pc_fog_ = pc_env("B3NATIVE_PROP_CARD_FOG", 1.0);
    const int pc_thin_ = int(pc_env("B3NATIVE_PROP_CARD_THIN", 100.0));
    const double pc_thin_dist_ = pc_env("B3NATIVE_PROP_CARD_THIN_DIST", 1e9);
    const double pc_maxsize_ = pc_env("B3NATIVE_PROP_CARD_MAXSIZE", 1e9);
    const bool pc_cut_on_ = pc_dist_ > 0.0 || pc_fog_ > 0.0 || (pc_thin_ > 0 && pc_thin_ < 100);
    const double pc_side_deg_ = pc_env("B3NATIVE_PROP_CARD_SIDE_DEG", 89.0);
    const double pc_side_cos_ = pc_side_deg_ > 0.0 ? std::cos(pc_side_deg_ * 3.14159265358979 / 180.0) : 2.0;
    const double pc_census_cos_ = std::cos((pc_side_deg_ > 0.0 ? pc_side_deg_ : 35.0) * 3.14159265358979 / 180.0);
    std::uint64_t pc_kept_ahead_ = 0;
    const bool pc_census_ = [] { const char* e = std::getenv("B3VITA_GPU_PROPCARD_CENSUS"); return e && *e == '1'; }();
    static constexpr int kPcBands = 6;
    struct PcBand { std::uint64_t n = 0, tris = 0, off = 0, fogged = 0, side = 0; double area = 0.0, fog = 0.0; };
    PcBand pc_band_[kPcBands];
    std::uint64_t pc_seen_ = 0, pc_cut_n_[3] = {}, pc_cut_tris_ = 0, pc_last_frames_ = 0;
    double pc_cut_area_ = 0.0;
    // cg_class 2 (an instance draw) that instance_candidate takes; item_discards is asked last (pc_cut)
    static bool pc_card(const DrawItem& it) {
        return it.instance[3] >= 0.0f && !it.overlay && !it.effect && !it.post_fog && it.shading != Shading::kCar &&
               it.shading != Shading::kSky && !is_line(it) && it.blend != Blend::kAlpha && b3gfx::batch::instance_candidate(it);
    }
    // mesh_f.cg fog_amount (the FOGALU form) at clip w, then the shader's min(., 1)
    static double pc_fog_at(const FrameParams& fp, double w) {
        if (!(w > 0.0)) return 0.0;
        const double z = double(fp.fog[1]) + double(fp.fog[0]) / w;
        if (!(z < 65535.0)) return 0.0;
        const double i = std::floor(std::max(z, 0.0) / 256.0);
        double t = (1.4 / (0.4 + (i - 12.0) / 243.0) - 1.0) * 0.4;
        const double u = 1.0 - t;
        t = t < 0.75 ? t * t * 1.3333334 : 1.0 - 4.0 * u * u;
        double v = i < 12.0 ? double(fp.fog[2]) : t * double(fp.fog[2]);
        if (i < 1.0) v = double(fp.fog[3]);
        return std::min(1.0, std::clamp(std::floor(0.5 + 128.0 * v), 0.0, 255.0) / 128.0);
    }
    static std::uint32_t pc_hash(const DrawItem& it) {
        std::uint32_t h = 2166136261u;
        auto mix = [&h](std::uint32_t v) {
            h ^= v;
            h *= 16777619u;
            h ^= h >> 15;
        };
        for (int j = 12; j < 15; ++j) {
            const float q = std::floor(it.model[j] * 8.0f) + 0.0f;   // (+ 0: -0 and 0 alike)
            std::uint32_t b;
            std::memcpy(&b, &q, 4);
            mix(b);
        }
        mix(std::uint32_t(it.vertices));
        mix(it.first_index);
        h ^= h >> 13;
        h *= 0x5bd1e995u;
        h ^= h >> 15;
        return h;
    }
    static double pc_size(const DrawItem& it, const DB& d) {   // the box's largest world extent (the model's row scales)
        double s = 0.0;
        for (int j = 0; j < 3; ++j) {
            const double r = std::sqrt(double(it.model[j * 4 + 0]) * it.model[j * 4 + 0] + double(it.model[j * 4 + 1]) * it.model[j * 4 + 1] +
                                       double(it.model[j * 4 + 2]) * it.model[j * 4 + 2]);
            s = std::max(s, (double(d.hi[j]) - double(d.lo[j])) * r);
        }
        return s;
    }
    // the screens the box covers (its projected corners' bounding rectangle, clamped; reaching behind the eye: 1)
    static double pc_area(const FrameParams& fp, const DrawItem& it, const DB* d) {
        double rx[4], ry[4], rw[4];
        g19_rows(fp.view_proj, it.model, rx, ry, rw);
        const float z3[3] = {0.0f, 0.0f, 0.0f};
        const float* lo = d && d->box ? d->lo : z3;
        const float* hi = d && d->box ? d->hi : z3;
        double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
        for (int c = 0; c < 8; ++c) {
            const double p[3] = {(c & 1) ? hi[0] : lo[0], (c & 2) ? hi[1] : lo[1], (c & 4) ? hi[2] : lo[2]};
            double x = rx[3], y = ry[3], w = rw[3];
            for (int j = 0; j < 3; ++j) x += rx[j] * p[j], y += ry[j] * p[j], w += rw[j] * p[j];
            if (!(w > 1e-4)) return 1.0;
            x0 = std::min(x0, x / w), x1 = std::max(x1, x / w), y0 = std::min(y0, y / w), y1 = std::max(y1, y / w);
        }
        x0 = std::max(x0, -1.0), y0 = std::max(y0, -1.0), x1 = std::min(x1, 1.0), y1 = std::min(y1, 1.0);
        return x1 > x0 && y1 > y0 ? (x1 - x0) * (y1 - y0) * 0.25 : 0.0;
    }
    // The card's box centre within the cone of cos cs about the frame's view axis (the w row) from fp.eye
    static bool pc_ahead(const FrameParams& fp, const DrawItem& it, const DB* d, double cs) {
        const float* V = fp.view_proj;
        const double l = std::sqrt(double(V[3]) * V[3] + double(V[7]) * V[7] + double(V[11]) * V[11]);
        if (!(l > 0.0)) return true;   // (no axis: treated as ahead, nothing cut)
        double m[3] = {0.0, 0.0, 0.0};
        if (d && d->box)
            for (int j = 0; j < 3; ++j) m[j] = 0.5 * (double(d->lo[j]) + double(d->hi[j]));
        double c[3];
        for (int r = 0; r < 3; ++r) c[r] = double(it.model[12 + r]) + it.model[r] * m[0] + it.model[4 + r] * m[1] + it.model[8 + r] * m[2];
        const double v[3] = {c[0] - fp.eye[0], c[1] - fp.eye[1], c[2] - fp.eye[2]};
        const double vl = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        return !(vl > 0.0) || (v[0] * V[3] + v[1] * V[7] + v[2] * V[11]) / l >= cs * vl;
    }
    // q_draw's head: true = the card is left out
    bool pc_cut(const FrameParams& fp, const DrawItem& it) {
        if (!pc_card(it)) return false;
        const bool census = pc_census_ && live_pass_;
        const double wn = g2_near(fp, it);
        const DB* d = draw_bounds(it);
        const bool fogged = it.shading == Shading::kTrack && fp.fog_colour[3] > 0.5f && fp.fog[0] > 0.0f;
        int why = 0;
        if (pc_cut_on_ && (pc_maxsize_ <= 0.0 || (d && d->box && pc_size(it, *d) <= pc_maxsize_))) {
            if (pc_dist_ > 0.0 && wn > pc_dist_) why = 1;
            else if (pc_fog_ > 0.0 && fogged && pc_fog_at(fp, wn) >= pc_fog_) why = 2;
            else if (pc_thin_ > 0 && pc_thin_ < 100 && wn > pc_thin_dist_ && pc_hash(it) % 100u >= unsigned(pc_thin_)) why = 3;
            if (why && pc_side_cos_ <= 1.0 && pc_ahead(fp, it, d, pc_side_cos_)) {   // never ahead
                why = 0;
                if (live_pass_ && item_discards(it)) ++pc_kept_ahead_;
            }
        }
        if (!why && !census) return false;
        if (!item_discards(it)) return false;   // (an opaque instanced prop: never cut, not counted)
        if (live_pass_) {
            const double area = census || why ? pc_area(fp, it, d) : 0.0;
            ++pc_seen_;
            if (why) {
                ++pc_cut_n_[why - 1];
                pc_cut_tris_ += it.index_count / 3;
                pc_cut_area_ += area;
            }
            if (census) {
                const int b = wn < 25.0 ? 0 : wn < 50.0 ? 1 : wn < 100.0 ? 2 : wn < 200.0 ? 3 : wn < 400.0 ? 4 : 5;
                PcBand& e = pc_band_[b];
                ++e.n;
                e.tris += it.index_count / 3;
                e.area += area;
                if (fogged) {
                    ++e.fogged;
                    e.fog += pc_fog_at(fp, wn);
                }
                if (d && d->box && g19_box_plane(fp.view_proj, it.model, d->lo, d->hi) >= 0) ++e.off;
                if (!pc_ahead(fp, it, d, pc_census_cos_)) ++e.side;
            }
        }
        return why != 0;
    }
    void pc_line() {
        if (!pc_cut_on_ && !pc_census_) return;
        const double fr = double(std::max<std::uint64_t>(1, frames_ - pc_last_frames_));
        pc_last_frames_ = frames_;
        std::string line;
        char buf[224];
        if (pc_cut_on_) {
            std::snprintf(buf, sizeof buf, "; left out a frame %.1f (dist %.1f, fog %.1f, thin %.1f), %.0f triangles, %.3f screens",
                          double(pc_cut_n_[0] + pc_cut_n_[1] + pc_cut_n_[2]) / fr, double(pc_cut_n_[0]) / fr, double(pc_cut_n_[1]) / fr,
                          double(pc_cut_n_[2]) / fr, double(pc_cut_tris_) / fr, pc_cut_area_ / fr);
            line += buf;
            if (pc_side_cos_ <= 1.0) {
                std::snprintf(buf, sizeof buf, "; SIDE_DEG %.0f: kept ahead %.1f a frame", pc_side_deg_, double(pc_kept_ahead_) / fr);
                line += buf;
                pc_kept_ahead_ = 0;
            }
        }
        if (pc_census_) {
            static const char* const kBand[kPcBands] = {"<25", "25-50", "50-100", "100-200", "200-400", "400+"};
            std::snprintf(buf, sizeof buf, "; census by nearest depth (side: outside %.0f deg):", pc_side_deg_ > 0.0 ? pc_side_deg_ : 35.0);
            line += buf;
            for (int b = 0; b < kPcBands; ++b) {
                const PcBand& e = pc_band_[b];
                std::snprintf(buf, sizeof buf, " %s %.1f (%.0f tris, %.3f screens, fog %.2f, off-frame %.1f, side %.1f)", kBand[b], double(e.n) / fr,
                              double(e.tris) / fr, e.area / fr, e.fogged ? e.fog / double(e.fogged) : 0.0, double(e.off) / fr, double(e.side) / fr);
                line += buf;
                pc_band_[b] = PcBand{};
            }
        }
        std::printf("[b3gfx] PROP-CARD (B3NATIVE_PROP_CARD_DIST %.0f, FOG %.2f, THIN %d beyond %.0f, MAXSIZE %.0f; CENSUS %d) over %.0f "
                    "frames: alpha-tested instanced cards %.1f a frame%s\n",
                    pc_dist_, pc_fog_, pc_thin_, pc_thin_dist_, pc_maxsize_, pc_census_ ? 1 : 0, fr, double(pc_seen_) / fr, line.c_str());
        pc_seen_ = pc_cut_tris_ = 0;
        pc_cut_n_[0] = pc_cut_n_[1] = pc_cut_n_[2] = 0;
        pc_cut_area_ = 0.0;
    }
