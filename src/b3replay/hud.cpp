// b3replay HUD / 2D reader (hud.h). The event layout is hud_capture.cpp's; the GS register semantics are the GS
// manual's (PRIM, RGBAQ, ST, UV, XYZ2, TEX0, TEX1, CLAMP, SCISSOR, ALPHA, FRAME) [C research/ext/PS2Docs]
#include <array>
#include "b3port/fileio.h"   // UTF-8 paths
#include "hud.h"

#include <cmath>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <array>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iterator>

#include <zlib.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "b3asset/gs_memory.h"
#include "b3asset/raster.h"
#include "capture.h"
#include "b3live/clock.h"         // the decode timer
#include "b3live/hud_prewarm.h"
#include "b3host/movie_pictures.h"   // the movie worker's linear images, by serial
#include "b3host/movie_csc.h"        // B3_FEED_MOVIE_LINEAR_CHECK on an image of planes
#include "b3host/movie_serial.h"     // the slot not grabbed for a picture by serial

namespace b3replay {
namespace {

enum Kind : std::uint32_t { kEvBegin = 1, kEvState = 2, kEvTexture = 3, kEvResume = 4, kEvSuspend = 5, kEvEnd = 6, kEvBatch = 7,
                            kEvBatchRef = 8, kEvScene = 9, kEvObject = 10, kEvMarker = 11, kEvVideo = 12, kEvFeCar = 13, kEvGlobe = 14,
                            kEvTicker = 15, kEvGauge = 16, kEvBlur2d = 17 };
constexpr std::uint32_t kMovieBase = 0x40A00000U, kMovieSlot = 0x00140000U;   // hud_capture.cpp
constexpr std::uint32_t kVideoRender = 0x00326960U;   // CGt2dObjectVideoImage::_Render [C name, decomp tables]
// fe3: C2dObjectBoostBar::_Render and the two boost bar components (_gBoostBarComponentP1 / P2) [C names, decomp
// tables]
constexpr std::uint32_t kBoostBarRender = 0x001A6290U, kBoostBarP1 = 0x0066A610U, kBoostBarP2 = 0x0066B7B0U;

std::uint64_t fnv(const std::uint8_t* p, std::size_t n, std::uint64_t h = 14695981039346656037ULL) {
    for (std::size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
std::uint64_t rd64(const std::uint8_t* p) { std::uint64_t v; std::memcpy(&v, p, 8); return v; }
std::uint32_t rd32(const std::uint8_t* p) { std::uint32_t v; std::memcpy(&v, p, 4); return v; }
float f32_of(std::uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }

// The guest raster at `r` as a self-contained "file" for b3asset (raster.h: offsets in place of pointers): the header,
// its upload block and every DMAref'd packet copied from the image, the pointers rewritten to offsets.
bool raster_file(const Image& im, std::uint32_t r, std::vector<std::uint8_t>& f, std::string* why) {
    f.assign(0x100, 0);
    if (!im.read(r, f.data(), 0xC8)) { *why = "raster header not captured"; return false; }
    const std::uint32_t up = im.u32(r + 0x24) & 0x0FFFFFFFU;
    const std::uint32_t n = im.u32(up);
    if (!up || n == 0 || n > 16 || !im.has(up, 16 + 64 * n)) { *why = "upload block not captured"; return false; }
    const std::uint32_t at = 0x100;
    f.resize(at + 16 + 64 * n);
    im.read(up, f.data() + at, 16 + 64 * n);
    std::memcpy(f.data() + 0x24, &at, 4);
    // In RAM the texture cache has made TEX0's TBP0 / CBP absolute (its VRAM slot; CBP = slot + palOffset), while the
    // upload chain stays slot-relative (BITBLTBUF DBP from 0) [hud_element01 TBP 14848, CBP 14876, palOffset 28]
    std::uint64_t tex0 = rd64(f.data() + 0x3C);
    tex0 &= ~(0x3FFFULL | (0x3FFFULL << 37));
    std::memcpy(f.data() + 0x3C, &tex0, 8);
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::size_t e = at + 16 + 64 * k;
        const std::uint32_t ref = rd32(f.data() + e + 48), src = rd32(f.data() + e + 52) & 0x0FFFFFFFU;
        const std::uint32_t qwc = ref & 0xFFFF;
        if (((ref >> 28) & 7) != 3) continue;   // decode_raster reports it
        const std::uint32_t off = std::uint32_t(f.size());
        f.resize(off + 16 * qwc);
        if (!im.read(src, f.data() + off, 16 * qwc)) { *why = "upload packet not captured"; return false; }
        std::memcpy(f.data() + e + 52, &off, 4);
    }
    return true;
}

struct Gs {
    std::uint64_t prim = 0, rgbaq = 0x3F80000080808080ULL, st = 0, uv = 0, tex0 = 0, tex1 = 0, clamp = 0;
    std::uint64_t scissor = 0, alpha = 0x44, frame = 0, test = 0;
    std::uint64_t tex_key = 0;
    const HudTexture* tex = nullptr;
    HudVertex q[3];
    int nq = 0, strip = 0;
};

}  // namespace

void hud_marker_project(HudMarker& m) {
    // DrawPositionMarker [L draft from the asm]: p = TransformPoint(viewport +0x00, point); culled unless near < p.z <
    // far; x = p.x / p.z x sw, y = p.y / p.z x sh (the marker is drawn `height` above it)
    // 74) / p.z) +0x50, at most 320
    float p[3];
    for (int i = 0; i < 3; ++i) p[i] = m.world[0] * m.screen[0][i] + m.world[1] * m.screen[1][i] + m.world[2] * m.screen[2][i] + m.screen[3][i];
    m.z = p[2];
    m.valid = p[2] > m.znear && p[2] < m.zfar && p[2] > 0;
    if (!m.valid) return;
    const float inv = 1.0f / p[2];
    m.x = p[0] * inv * float(m.sw);
    m.y = p[1] * inv * float(m.sh);
    m.size = std::min(320.0f, 0.5f * (float(m.sw) * (inv * (1.5f * (1.0f + (p[2] - 1.0f) / 74.0f))) * m.k[2]));
}

bool hud_project(const float vp[16], float aspect, int width, int height, const float w[3], float* x, float* y, float* depth) {
    float c[4];
    for (int i = 0; i < 4; ++i) c[i] = vp[i] * w[0] + vp[4 + i] * w[1] + vp[8 + i] * w[2] + vp[12 + i];
    if (!(c[3] > 1e-4f)) return false;
    // hud_list's mapping without its half-pixel correction: x_ndc = sx x - fw, y_ndc = fh - sy y
    const float fw = std::min(1.0f, (4.0f / 3.0f) / aspect), fh = std::min(1.0f, aspect / (4.0f / 3.0f));
    const float sx = 2.0f * fw / float(width), sy = 2.0f * fh / float(height);
    *x = (c[0] / c[3] + fw) / sx;
    *y = (fh - c[1] / c[3]) / sy;
    if (depth) *depth = c[3];
    return true;
}

bool hud_project_split(const float vp[16], int view, float aspect, int width, int height, const float w[3], float* x, float* y,
                       float* depth) {
    float c[4];
    for (int i = 0; i < 4; ++i) c[i] = vp[i] * w[0] + vp[4 + i] * w[1] + vp[8 + i] * w[2] + vp[12 + i];
    if (!(c[3] > 1e-4f)) return false;
    // the view's NDC -> the output's: x spans the width, y the view's half (top: 0..1, bottom: -1..0)
    const float xn = c[0] / c[3], yn = 0.5f * c[1] / c[3] + (view == 0 ? 0.5f : -0.5f);
    const float fw = std::min(1.0f, (4.0f / 3.0f) / aspect), fh = std::min(1.0f, aspect / (4.0f / 3.0f));
    const float sx = 2.0f * fw / float(width), sy = 2.0f * fh / float(height);
    *x = (xn + fw) / sx;
    *y = (fh - yn) / sy;
    if (depth) *depth = c[3];
    return true;
}

float hud_marker_size_rule(float z) { return (1.0f + (z - 1.0f) / 74.0f) / z; }

// 16 movie pixels (64 bytes, RGBA) from `src` to `dst`, alpha a -> min(255, 2 a) (PS2 0x80 -> 0xFF).
static inline void movie_pixels16(std::uint8_t* dst, const std::uint8_t* src) {
#if defined(__ARM_NEON)
    uint8x16x4_t px = vld4q_u8(src);
    px.val[3] = vqaddq_u8(px.val[3], px.val[3]);
    vst4q_u8(dst, px);
#else
    std::memcpy(dst, src, 64);
    for (int x = 0; x < 16; ++x) dst[4 * x + 3] = std::uint8_t(std::min(255, 2 * int(src[4 * x + 3])));
#endif
}

void hud_anchor_markers(HudFrame& hf, const std::vector<HudAnchorRef>& refs) {
    for (HudMarker& m : hf.markers) {
        const HudAnchorRef* best = nullptr;
        float bd = 1e30f;
        for (const HudAnchorRef& r : refs) {
            const float dx = m.world[0] - r.pos[0], dz = m.world[2] - r.pos[2], d = std::sqrt(dx * dx + dz * dz);
            if (m.car != 0 ? r.id == m.car : d < bd) { best = &r; bd = d; if (m.car != 0) break; }
        }
        // a vehicle value (no car): the vehicle whose position is under the point (within 0.5 m horizontally) [L]
        if (!best || (m.car == 0 && bd > 0.5f)) continue;
        m.vehicle = best->id;
        m.match = bd;
        for (int k = 0; k < 3; ++k) m.offset[k] = m.world[k] - best->pos[k];
    }
}

// The decoder's texture for raster `r` with palette argument `pal` (decode()'s texture(), a member so that prewarm()
// runs the very same path): its key (0: no raster / header not captured), `found` the entry (null if none).
std::uint64_t HudDecoder::texture_at(const Image& im, std::uint32_t r, int pal, std::unique_ptr<b3asset::GsMemory>& gsmem,
                                     bool& fresh, const HudTexture*& found) {
    found = nullptr;
    if (!r) return 0;
    std::uint8_t h[0xC8];
    if (!im.read(r, h, 0xC8)) return 0;
    // the header's stable fields (hud_capture.cpp grab_texture): size / format, upload pointer, TEX0, palette table,
    // name (TEX0 +0x3C left out: the texture cache rewrites its TBP); b3live/hud_prewarm.h header_key
    const std::uint64_t key = b3live::hud_prewarm::header_key(h, r, pal);
    if (const auto it = textures.find(key); it != textures.end()) {
        found = it->second.get();
        found->used_epoch = epoch;
        return key;
    }
    const std::uint64_t t0 = b3live::clock_ns();   // the decode timer
    auto t = std::make_shared<HudTexture>();
    t->raster = r;
    t->palette = pal;
    for (int i = 0; i < 32 && h[0xA8 + i] >= 0x20 && h[0xA8 + i] < 0x7F; ++i) t->name += char(h[0xA8 + i]);
    std::vector<std::uint8_t> f;
    if (raster_file(im, r, f, &t->why)) {
        std::uint32_t add = 0;
        if (pal > 0) add = im.u16(r + 0x90 + 2 * std::uint32_t(pal));
        b3asset::DecodedRaster d;
        b3asset::GsMemory* gs = nullptr;
        if (b3live::hud_prewarm::gsmem_reuse()) {
            if (!gsmem_) { gsmem_ = std::make_unique<b3asset::GsMemory>(); b3live::hud_prewarm::timer().gsmem_made.fetch_add(1, std::memory_order_relaxed); }
            else if (!fresh) gsmem_->reset();
            gs = gsmem_.get();
            gsmem_idle_ = 0;
        } else {
            if (!gsmem) { gsmem = std::make_unique<b3asset::GsMemory>(); b3live::hud_prewarm::timer().gsmem_made.fetch_add(1, std::memory_order_relaxed); }
            gs = gsmem.get();
        }
        fresh = true;
        if (b3asset::decode_raster_clut(b3asset::Bytes{f.data(), f.size()}, 0, *gs, d, add, &t->why) && !d.levels.empty()) {
            t->ok = true;
            t->w = int(d.hdr.width);
            t->h = int(d.hdr.height);
            t->img_w = d.levels[0].w;
            t->img_h = d.levels[0].h;
            t->rgba = std::move(d.levels[0].rgba);
            if (!d.original.empty() && d.original[0].w == t->w && d.original[0].h == t->h) t->original = std::move(d.original[0].rgba);   // hdkey
            t->tw = 1 << ((d.hdr.tex0 >> 26) & 0xF);
            t->th = 1 << ((d.hdr.tex0 >> 30) & 0xF);
            t->psm = d.hdr.psm();
            t->tfx = d.hdr.tfx();
            t->tcc = d.hdr.tcc();
        }
    }
    if (b3live::hud_prewarm::keys_on() && t->ok)   // the bytes it was decoded from, for the keys file
        t->content = b3live::hud_prewarm::content_hash(r, [&im](std::uint32_t a, std::uint8_t* p, std::uint32_t n) { return im.read(a, p, n); });
    t->used_epoch = epoch;
    if (!evicted_.empty()) {   // a dropped key decoded again: the same bytes as the decode it replaces?
        if (const auto ev = evicted_.find(key); ev != evicted_.end()) {
            const std::uint64_t c = t->content ? t->content
                                               : b3live::hud_prewarm::content_hash(r, [&im](std::uint32_t a, std::uint8_t* p, std::uint32_t n) { return im.read(a, p, n); });
            if (c == ev->second) ++redecoded_same;
            else ++redecoded_differ;
            evicted_.erase(ev);
        }
    }
    textures[key] = t;
    found = t.get();
    b3live::hud_prewarm::Timer& tm = b3live::hud_prewarm::timer();
    tm.decoded.fetch_add(1, std::memory_order_relaxed);
    tm.ns.fetch_add(b3live::clock_ns() - t0, std::memory_order_relaxed);
    return key;
}

// b3live/hud_prewarm.h: the entries the game thread grabbed, taken from the shared state; each decoded by texture_at
// once the image holds its header (same key) and its bytes (same content hash).
int HudDecoder::prewarm(const Image& im, int max_decodes) {
    namespace hp = b3live::hud_prewarm;
    if (b3live::hud_prewarm::gsmem_reuse() && gsmem_ && ++gsmem_idle_ > 600) gsmem_.reset();   // 4 MB not held idle
    if (!hp::keys_on()) return 0;
    hp::State& s = hp::state();
    {
        std::unique_lock<std::mutex> l(s.mu, std::try_to_lock);
        if (l.owns_lock() && !s.grabbed.empty()) {
            prewarm_.insert(prewarm_.end(), s.grabbed.begin(), s.grabbed.end());
            s.grabbed.clear();
        }
    }
    if (prewarm_.empty()) return 0;
    const std::uint64_t t0 = b3live::clock_ns();
    int decoded = 0, checks = 0;
    std::unique_ptr<b3asset::GsMemory> gsmem;
    bool fresh = false;
    for (std::size_t i = 0; i < prewarm_.size() && decoded < max_decodes && checks < 32;) {
        hp::Entry& e = prewarm_[i];
        ++checks;
        if (textures.count(e.key)) { prewarm_.erase(prewarm_.begin() + std::ptrdiff_t(i)); continue; }   // (its first use came first)
        std::uint8_t h[0xC8];
        const auto rd = [&im](std::uint32_t a, std::uint8_t* p, std::uint32_t n) { return im.read(a, p, n); };
        if (im.read(e.raster, h, 0xC8) && hp::header_key(h, e.raster, e.palette) == e.key && hp::content_hash(e.raster, rd) == e.content) {
            const HudTexture* found = nullptr;
            texture_at(im, e.raster, e.palette, gsmem, fresh, found);
            if (found && found->ok) s.n_decoded.fetch_add(1, std::memory_order_relaxed);
            ++decoded;
            prewarm_.erase(prewarm_.begin() + std::ptrdiff_t(i));
            continue;
        }
        if (++e.tries > 600) { s.n_dropped.fetch_add(1, std::memory_order_relaxed); prewarm_.erase(prewarm_.begin() + std::ptrdiff_t(i)); continue; }
        ++i;
    }
    s.prewarm_ns.fetch_add(b3live::clock_ns() - t0, std::memory_order_relaxed);
    return decoded;
}

// hud.h
std::size_t HudDecoder::drop_pictures(std::size_t* mapped) {
    std::size_t n = 0, m = 0;
    for (const auto& [addr, pic] : pictures) {
        if (!pic) continue;
        ++n;
        if (pic->ext && pic->ext->mapped()) ++m;
    }
    pictures.clear();
    picture_raw_.clear();
    picture_mark_.clear();
    if (mapped) *mapped = m;
    return n;
}

// REL-2 MEM-EVICT (hud.h)
HudDecoder::Evict HudDecoder::evict_old(const Image& im, std::uint32_t keep, bool next_epoch, std::size_t min_bytes,
                                        const std::vector<std::uint32_t>& protect, std::vector<std::uint64_t>& gone) {
    Evict e;
    if (next_epoch) ++epoch;
    (void)im;
    for (auto it = textures.begin(); it != textures.end();) {
        const HudTexture* t = it->second.get();
        const std::size_t b = t ? t->rgba.capacity() + t->original.capacity() + sizeof(HudTexture) : 0;
        const auto keep_it = [&](std::size_t& why) {
            ++why;
            ++e.left;
            e.left_bytes += b;
            ++it;
        };
        if (!t || std::uint64_t(t->used_epoch) + keep >= epoch) { keep_it(e.kept_recent); continue; }
        if (b < min_bytes || !t->ok) { keep_it(e.kept_small); continue; }
        // (a host font: looked up by raster, the first key at it; every key at such a raster stays)
        if (std::find(protect.begin(), protect.end(), t->raster) != protect.end()) { keep_it(e.kept_raster); continue; }
        if (t->content == 0) ++e.unverified;   // (no content hash: B3NATIVE_HUD_KEYS_CACHE off; its decode again is not compared)
        else evicted_[it->first] = t->content;
        gone.push_back(it->first);
        ++e.n;
        e.bytes += b;
        it = textures.erase(it);
    }
    evicted_total += e.n;
    return e;
}

std::shared_ptr<const HudFrame> HudDecoder::decode(const Image& im, std::shared_ptr<const HudFrame> prev,
                                                   const std::vector<HudAnchorRef>* refs) {
    std::uint8_t head[16];
    if (!im.read(kHudBase, head, 16) || rd32(head) != 0x31445548U) return nullptr;
    const std::uint32_t serial = rd32(head + 4), bytes = rd32(head + 8);
    if (prev && prev->serial == serial) return prev;
    // a reused buffer, not a zeroed one per frame: on success every byte is read over, on failure it is unused
    std::vector<std::uint8_t>& ev = ev_;
    ev.resize(bytes);
    if (bytes && !im.read(kHudBase + 16, ev.data(), bytes)) return prev;
    auto out = std::make_shared<HudFrame>();
    HudFrame& hf = *out;
    if (prev) hf.draws.reserve(prev->draws.size());   // capacity only
    hf.serial = serial;
    hf.missed = rd32(head + 12);

    Gs gs;
    float offx = 0, offy = 0;   // _gGsOffsetXYXY (pixels)
    int pass_ox = 0, pass_oy = 0;   // the current pass's origin (Begin's scissor)
    std::deque<std::pair<std::uint32_t, int>> pending;   // SetTexture calls whose TEX0 writes are still ahead
    std::pair<std::uint32_t, int> ident{0, -1};          // the raster the current TEX0 belongs to
    std::pair<std::uint32_t, int> deferred{0, -2};       // a cache texture taking effect after the next batch
    bool tex0_unannounced = false;                       // the current TEX0 came with no SetTexture event
    // the GS memory (4 MB, zeroed) only when a new texture is decoded
    std::unique_ptr<b3asset::GsMemory> gsmem;   // (unused, the decoder's gsmem_ instead)
    // the object whose callback wrote the bytes being interpreted; object events since the last batch switch it at
    // their byte offset in the next batch (the callback's first write goes there)
    int cur_object = -1;
    std::vector<std::pair<std::uint32_t, int>> switches;
    std::size_t next_switch = 0;
    // the same for the marker that is drawing (DrawPositionMarker's draws: its triangle and its text objects); a new 2D
    // pass (Begin) ends it
    int cur_marker = -1;
    std::vector<int> object_video;   // per hf.objects entry its HudFrame::videos index (-1 none)
    // A movie tile's texture is the raster its Resume made current; a movie object's prim with another texture is an
    // unhooked callback's sprite (CB3Icon2dObject::_Render 0x3B0160), not a tile.
    std::pair<std::uint32_t, int> resume_ident{~0U, -3};
    static const bool movie_tile_tex = [] { const char* e = std::getenv("B3_HUD_MOVIE_TILE_TEX"); return !(e && *e == '0'); }();
    int globe_open = -1;             // fe2: the GLOBE event whose callback has not resumed Gt2d yet
    int blur_open = -1;              // FX-1: the BLUR2D event whose callback has not resumed Gt2d yet
    std::size_t no_merge = ~std::size_t(0);   // fe2: a draw count at which a new draw starts (a globe drew in between)
    std::vector<std::pair<std::uint32_t, int>> marker_switches;
    std::size_t next_marker = 0;
    auto at_byte = [&](std::uint32_t b) {
        while (next_switch < switches.size() && switches[next_switch].first <= b) cur_object = switches[next_switch++].second;
        while (next_marker < marker_switches.size() && marker_switches[next_marker].first <= b) cur_marker = marker_switches[next_marker++].second;
    };

    // the entry texture() last returned (null with key 0): set_texture_state takes it, not a second lookup
    const HudTexture* found = nullptr;
    // b3live/hud_prewarm.h: the decoder's GsMemory, reset at this call's first new texture (a fresh one's state)
    bool gsmem_fresh = false;
    auto texture = [&](std::uint32_t r, int pal) -> std::uint64_t {
        return texture_at(im, r, pal, gsmem, gsmem_fresh, found);
    };
    auto set_texture_state = [&]() {
        tex0_unannounced = false;
        gs.tex_key = texture(ident.first, ident.second);
        gs.tex = found && found->ok ? found : nullptr;   // keys are odd: key 0 is never in `textures`
    };

    auto emit = [&](const HudVertex* v, int n) {
        // n = 3: a triangle; the draw's state from the registers now
        HudDraw st;
        const bool tme = (gs.prim >> 4) & 1;
        st.texture = tme ? gs.tex_key : 0;
        if (tme && !gs.tex) ++hf.stats.unknown_texture;
        if (tme && tex0_unannounced && gs.tex_key == 0) ++hf.stats.unbound_texture;
        st.alpha = std::uint8_t(gs.alpha & 0xFF);
        st.fix = std::uint8_t(gs.alpha >> 32);
        st.abe = (gs.prim >> 6) & 1;
        const std::uint32_t fbmsk = std::uint32_t(gs.frame >> 32);
        st.alpha_only = (fbmsk & 0xFF000000U) == 0 && st.alpha == 0x6A;
        st.rgb_masked = (fbmsk & 0x00FFFFFFU) == 0x00FFFFFFU;
        st.linear = (gs.tex1 >> 5) & 1;
        st.tfx_decal = ((gs.tex0 >> 35) & 3) == 1;
        st.tcc = (gs.tex0 >> 34) & 1;
        st.wms = std::uint8_t(gs.clamp & 3);
        st.wmt = std::uint8_t((gs.clamp >> 2) & 3);
        st.fbp = std::uint32_t(gs.frame & 0x1FF);
        st.fbw = std::uint32_t((gs.frame >> 16) & 0x3F);
        st.object = cur_object;
        st.marker = cur_marker;
        HudVertex vv[3];
        const bool movie_obj = tme && cur_object >= 0 && std::size_t(cur_object) < object_video.size() && object_video[std::size_t(cur_object)] >= 0;
        if (movie_obj && movie_tile_tex && ident != resume_ident) ++hf.stats.movie_not_tile;
        else if (movie_obj) {
            // a movie tile (SetTileTexture's VRAM upload, no Gt2d texture): u, v over the whole picture from the
            // vertex's place in the object's space, which _Render tiles with the picture's size in tiles [L draft]
            st.video = object_video[std::size_t(cur_object)];
            st.texture = 0;
            const HudVideo& hv = hf.videos[std::size_t(st.video)];
            const HudObject& o = hf.objects[std::size_t(cur_object)];
            const float fu = hv.mb_w > 0 && hv.tiles_w > 0 ? hv.tiles_w * 64.0f / float(16 * hv.mb_w) : 1.0f, fv = hv.mb_h > 0 && hv.tiles_h > 0 ? hv.tiles_h * 64.0f / float(16 * hv.mb_h) : 1.0f;
            for (int i = 0; i < n && i < 3; ++i) {
                vv[i] = v[i];
                vv[i].u = o.size[0] != 0 ? (v[i].x - o.pos[0]) / o.size[0] * fu : 0.0f;
                vv[i].v = o.size[1] != 0 ? (v[i].y - o.pos[1]) / o.size[1] * fv : 0.0f;
            }
            v = vv;
        }
        st.scissor[0] = int(gs.scissor & 0x7FF) - hf.ox;
        st.scissor[2] = int((gs.scissor >> 16) & 0x7FF) - hf.ox;
        st.scissor[1] = int((gs.scissor >> 32) & 0x7FF) - hf.oy;
        st.scissor[3] = int((gs.scissor >> 48) & 0x7FF) - hf.oy;
        st.pass_ox = pass_ox;
        st.pass_oy = pass_oy;
        HudDraw* d = hf.draws.empty() ? nullptr : &hf.draws.back();
        if (!d || hf.draws.size() == no_merge || d->texture != st.texture || d->alpha != st.alpha || d->fix != st.fix || d->abe != st.abe ||
            d->alpha_only != st.alpha_only || d->rgb_masked != st.rgb_masked || d->linear != st.linear ||
            d->tfx_decal != st.tfx_decal || d->tcc != st.tcc || d->wms != st.wms || d->wmt != st.wmt || d->fbp != st.fbp || d->fbw != st.fbw || d->object != st.object || d->marker != st.marker || d->video != st.video || std::memcmp(d->scissor, st.scissor, sizeof st.scissor) != 0 ||
            d->pass_ox != st.pass_ox || d->pass_oy != st.pass_oy) {
            hf.draws.push_back(std::move(st));
            d = &hf.draws.back();
            // capacity only (the A9's allocator): the last frame's draw at this index usually holds as many
            if (prev && hf.draws.size() <= prev->draws.size()) d->tri.reserve(prev->draws[hf.draws.size() - 1].tri.size());
        }
        d->tri.insert(d->tri.end(), v, v + n);
        ++hf.stats.triangles;
    };
    auto kick = [&](std::uint64_t xyz) {
        HudVertex v;
        v.x = float(xyz & 0xFFFF) / 16.0f - offx;
        v.y = float((xyz >> 16) & 0xFFFF) / 16.0f - offy;
        v.z = std::uint32_t(xyz >> 32);
        for (int k = 0; k < 4; ++k) v.rgba[k] = std::uint8_t(gs.rgbaq >> (8 * k));
        float s, t;
        if ((gs.prim >> 8) & 1) {   // FST: UV in texels (12.4)
            const float tw = gs.tex ? float(gs.tex->tw) : 1.0f, th = gs.tex ? float(gs.tex->th) : 1.0f;
            s = float(gs.uv & 0x3FFF) / 16.0f / tw;
            t = float((gs.uv >> 16) & 0x3FFF) / 16.0f / th;
        } else {
            const float q = f32_of(std::uint32_t(gs.rgbaq >> 32));
            s = f32_of(std::uint32_t(gs.st));
            t = f32_of(std::uint32_t(gs.st >> 32));
            if (q != 0 && std::isfinite(q)) { s /= q; t /= q; }
        }
        if (gs.tex) { s *= float(gs.tex->tw) / float(gs.tex->w); t *= float(gs.tex->th) / float(gs.tex->h); }
        v.u = s;
        v.v = t;
        const int type = int(gs.prim & 7);
        const bool flat = !((gs.prim >> 3) & 1);
        auto flat_colour = [&](HudVertex* tri, int n) {
            if (!flat) return;
            for (int i = 0; i < n - 1; ++i) std::memcpy(tri[i].rgba, tri[n - 1].rgba, 4);   // the last vertex's colour
        };
        switch (type) {
        case 6: {   // sprite: two corners
            gs.q[gs.nq++] = v;
            if (gs.nq < 2) return;
            const HudVertex a = gs.q[0], b = gs.q[1];
            gs.nq = 0;
            HudVertex c[4] = {a, b, a, b};   // a (x0,y0), b (x1,y1); colour of b
            c[2].x = b.x; c[2].u = b.u;      // (x1, y0)
            c[3].x = a.x; c[3].u = a.u;      // (x0, y1)
            c[2].y = a.y; c[2].v = a.v;
            c[3].y = b.y; c[3].v = b.v;
            for (auto& x : c) std::memcpy(x.rgba, b.rgba, 4);
            const HudVertex t1[3] = {c[0], c[2], c[1]}, t2[3] = {c[0], c[1], c[3]};
            emit(t1, 3);
            emit(t2, 3);
            ++hf.stats.sprites;
            ++hf.stats.prims;
            return;
        }
        case 3: {   // triangle list
            gs.q[gs.nq++] = v;
            if (gs.nq < 3) return;
            gs.nq = 0;
            HudVertex t[3] = {gs.q[0], gs.q[1], gs.q[2]};
            flat_colour(t, 3);
            emit(t, 3);
            ++hf.stats.prims;
            return;
        }
        case 4: case 5: {   // strip / fan
            if (gs.nq < 2) { gs.q[gs.nq++] = v; return; }
            HudVertex t[3] = {gs.q[0], gs.q[1], v};
            flat_colour(t, 3);
            emit(t, 3);
            if (type == 4) { gs.q[0] = gs.q[1]; gs.q[1] = v; } else gs.q[1] = v;
            ++hf.stats.prims;
            ++hf.stats.strips;
            return;
        }
        default:    // points and lines: not drawn (Gt2d writes none [C its PRIM table])
            ++hf.stats.lines;
            return;
        }
    };
    auto write_reg = [&](std::uint32_t reg, std::uint64_t v) {
        switch (reg) {
        case 0x00: gs.prim = v; gs.nq = 0; break;
        case 0x01: gs.rgbaq = v; break;
        case 0x02: gs.st = v; break;
        case 0x03: gs.uv = v; break;
        case 0x04: case 0x05: case 0x0C: case 0x0D: kick(v); break;   // XYZF2 / XYZ2 (and the no-kick forms, treated alike)
        case 0x06: {
            gs.tex0 = v;
            const bool announced = !pending.empty();
            if (announced) { ident = pending.front(); pending.pop_front(); }
            else ident = {0, -1};   // End / Suspend restoring RenderWare's texture: no draws follow
            set_texture_state();
            tex0_unannounced = !announced;
            break;
        }
        case 0x08: gs.clamp = v; break;
        case 0x14: gs.tex1 = v; break;
        case 0x40: gs.scissor = v; break;
        case 0x42: gs.alpha = v; break;
        case 0x47: gs.test = v; break;
        case 0x4C: gs.frame = v; break;
        default: break;
        }
    };
    auto run_batch = [&](const std::uint8_t* p, std::uint32_t qwc) {
        ++hf.stats.batches;
        std::uint32_t q = 0;
        while (q < qwc) {
            at_byte(16 * q);
            const std::uint64_t tag = rd64(p + 16 * q), regs = rd64(p + 16 * q + 8);
            ++q;
            const std::uint32_t nloop = tag & 0x7FFF, flg = (tag >> 58) & 3;
            std::uint32_t nreg = (tag >> 60) & 0xF;
            if (nreg == 0) nreg = 16;
            if ((tag >> 46) & 1) write_reg(0x00, (tag >> 47) & 0x7FF);   // PRE: PRIM from the tag
            if (flg == 0) {        // PACKED
                for (std::uint32_t l = 0; l < nloop && q < qwc; ++l)
                    for (std::uint32_t r = 0; r < nreg && q < qwc; ++r, ++q) {
                        at_byte(16 * q);
                        const std::uint32_t reg = (regs >> (4 * r)) & 0xF;
                        const std::uint8_t* d = p + 16 * q;
                        const std::uint64_t lo = rd64(d), hi = rd64(d + 8);
                        if (reg == 0xE) write_reg(std::uint32_t(hi & 0xFF), lo);
                        else if (reg == 0x1) write_reg(0x01, (lo & 0xFF) | ((lo >> 24) & 0xFF00) | ((hi & 0xFF) << 16) | (((hi >> 32) & 0xFF) << 24) | (gs.rgbaq & 0xFFFFFFFF00000000ULL));
                        else if (reg == 0x2) { write_reg(0x02, lo); gs.rgbaq = (gs.rgbaq & 0xFFFFFFFFULL) | (hi << 32); }
                        else if (reg == 0x3) write_reg(0x03, (lo & 0x3FFF) | (((lo >> 32) & 0x3FFF) << 16));
                        else if (reg == 0x4 || reg == 0x5) write_reg(0x05, (lo & 0xFFFF) | (((lo >> 32) & 0xFFFF) << 16) | (((hi >> 4) & 0xFFFFFFFULL) << 32));
                        else if (reg != 0xF) write_reg(reg, lo);
                    }
            } else if (flg == 1) { // 64-bit registers, two per quadword
                const std::uint64_t total = std::uint64_t(nloop) * nreg;
                for (std::uint64_t k = 0; k < total; ++k) {
                    const std::uint32_t qi = q + std::uint32_t(k / 2);
                    if (qi >= qwc) break;
                    const std::uint32_t reg = (regs >> (4 * (k % nreg))) & 0xF;
                    at_byte(16 * qi + 8 * std::uint32_t(k % 2));
                    if (reg != 0xE && reg != 0xF) write_reg(reg, rd64(p + 16 * qi + 8 * (k % 2)));
                }
                q += std::uint32_t((total + 1) / 2);
            } else {               // IMAGE / disabled: skip the data
                q += nloop;
            }
        }
    };

    std::vector<std::uint8_t>& slot = slot_;   // reused; only used after a read that filled it
    std::size_t at = 0;
    while (at + 8 <= ev.size()) {
        const std::uint32_t kind = rd32(ev.data() + at), n = rd32(ev.data() + at + 4);
        const std::uint8_t* p = ev.data() + at + 8;
        at += 8 + ((n + 3) & ~3U);
        if (at > ev.size()) break;
        switch (kind) {
        case kEvBegin:
            ++hf.stats.passes;
            cur_marker = -1;
            break;
        case kEvState: {
            if (n < 0xA0) break;
            gs.alpha = rd64(p + 0x00);
            gs.tex1 = rd64(p + 0x10);
            gs.clamp = rd64(p + 0x20);
            gs.scissor = rd64(p + 0x30);
            gs.frame = rd64(p + 0x40);
            offx = f32_of(rd32(p + 0x50));
            offy = f32_of(rd32(p + 0x54));
            pass_ox = int(gs.scissor & 0x7FF);
            pass_oy = int((gs.scissor >> 32) & 0x7FF);
            const std::uint8_t* g = p + 0x60;   // _gpu64Current 0x4E28D8 ..
            ident = {rd32(g + 0x18), -1};       // _gpCurrentTexture = skyTextureRaster after Begin
            pending.clear();
            deferred = {0, -2};
            gs.prim = 0;
            gs.nq = 0;
            set_texture_state();
            if (hf.width == 0) {
                hf.ox = int(gs.scissor & 0x7FF);
                hf.oy = int((gs.scissor >> 32) & 0x7FF);
                hf.width = int((gs.scissor >> 16) & 0x7FF) - hf.ox + 1;
                hf.height = int((gs.scissor >> 48) & 0x7FF) - hf.oy + 1;
                hf.frame_reg = gs.frame;
            }
            break;
        }
        case kEvTexture: {
            // +0x8C as the call saw it (it changes at run time: the image's copy of the header can be stale), and
            // whether SetTexture flushes first; 8-byte events only queue
            std::uint32_t c8c = 1, flush = 0;
            if (n >= 16) { c8c = rd32(p + 8); flush = rd32(p + 12); }
            if (c8c == 0 && int(rd32(p + 4)) <= 0) {
                // a texture-cache raster without a palette: RenderWare sets TEX0 outside the Gt2d buffer
                deferred = {rd32(p), int(rd32(p + 4))};
                if (flush == 0) { ident = deferred; deferred = {0, -2}; set_texture_state(); }
            } else if (n >= 8) {
                pending.emplace_back(rd32(p), int(rd32(p + 4)));
            }
            break;
        }
        case kEvResume:
            // fe2: the globe callback's Resume: its draws go after what its Suspend flushed
            if (globe_open >= 0) { hf.globes[std::size_t(globe_open)].draw_index = no_merge = hf.draws.size(); globe_open = -1; }
            // FX-1: the map blur's Resume: the draws before it (flushed by its Suspend) are what it blurs
            if (blur_open >= 0) { hf.blurs2d[std::size_t(blur_open)].draw_index = no_merge = hf.draws.size(); blur_open = -1; }
            if (n >= 4) ident = {rd32(p), -1};
            resume_ident = ident;
            pending.clear();
            set_texture_state();
            break;
        case kEvBatchRef:   // the batch in its slot ({qwc, address}; hud_capture.cpp kSlotBase)
        case kEvBatch:
            if (kind == kEvBatchRef && n >= 8) {
                const std::uint32_t qwc = std::min<std::uint32_t>(rd32(p), 512);
                slot.resize(16 * std::size_t(qwc));
                if (im.read(rd32(p + 4), slot.data(), 16 * qwc)) run_batch(slot.data(), qwc);
            } else if (kind == kEvBatch && n >= 4) {
                run_batch(p + 4, std::min<std::uint32_t>(rd32(p), (n - 4) / 16));
            }
            at_byte(~0U);   // object events past the batch's end (nothing written yet): current from here
            switches.clear();
            next_switch = 0;
            marker_switches.clear();
            next_marker = 0;
            if (deferred.second != -2) { ident = deferred; deferred = {0, -2}; set_texture_state(); }
            break;
        case kEvScene: {
            // {scene, manager, hud index, n, rect[4], root frame, align table [18]}, n x {component, vtable, frame,
            // flags, align, player} (hud_capture.cpp observe_scene, at CB3HUDManager::Render)
            if (n < 4 * 27) break;
            ++hf.stats.scenes;
            const std::uint32_t hud = rd32(p + 8), nc = rd32(p + 12), root = rd32(p + 32);
            if (hud == ~0U) break;
            ++hf.stats.hud_scenes;
            for (int k = 0; k < 4; ++k) hf.hud_rect[k] = f32_of(rd32(p + 16 + 4 * k));
            float table[18];
            for (int k = 0; k < 18; ++k) hf.align_table[k] = table[k] = f32_of(rd32(p + 36 + 4 * k));
            for (std::uint32_t c = 0; c < nc && 108 + 24 * (c + 1) <= n; ++c) {
                const std::uint8_t* e = p + 108 + 24 * c;
                HudComponent hc;
                hc.addr = rd32(e);
                hc.vtable = rd32(e + 4);
                hc.frame = rd32(e + 8);
                hc.flags = rd32(e + 12);
                hc.align = int(rd32(e + 16));
                hc.player = int(rd32(e + 20));
                hc.hud = int(hud);
                hc.root = root;
                if (hc.align >= 0 && hc.align < 8) { hc.fx = table[2 * hc.align]; hc.fy = table[2 * hc.align + 1]; }
                hf.components.push_back(hc);
            }
            break;
        }
        case kEvObject: {
            // {pc, object, byte offset (~0: none), space pos x, y, size x, y, frames[8]}
            if (n < 64) break;
            hf.has_objects = true;
            ++hf.stats.objects;
            HudObject o;
            o.pc = rd32(p);
            o.addr = rd32(p + 4);
            for (int k = 0; k < 2; ++k) { o.pos[k] = f32_of(rd32(p + 12 + 4 * k)); o.size[k] = f32_of(rd32(p + 20 + 4 * k)); }
            for (int k = 0; k < 8; ++k) o.frames[k] = rd32(p + 28 + 4 * k);
            for (int k = 0; k < 8 && o.component < 0 && o.frames[k]; ++k)
                for (std::size_t c = 0; c < hf.components.size(); ++c)
                    if (hf.components[c].frame == o.frames[k]) { o.component = int(c); break; }
            // fe3: in HUD mode 3 (the crash / takedown camera's letterbox)
            if (o.component < 0 && o.pc == kBoostBarRender) {
                std::uint32_t top = 0;
                for (int k = 0; k < 8 && o.frames[k]; ++k) top = o.frames[k];
                for (std::size_t c = 0; c < hf.components.size(); ++c) {
                    const HudComponent& hc = hf.components[c];
                    if ((hc.addr == kBoostBarP1 || hc.addr == kBoostBarP2) && hc.root != 0 && hc.root == top) { o.component = int(c); break; }
                }
            }
            // the same object again (a callback calling another hooked one): one entry
            int idx = int(hf.objects.size());
            if (!hf.objects.empty() && hf.objects.back().addr == o.addr) idx = idx - 1;
            else {
                hf.objects.push_back(o);
                object_video.push_back(-1);
                if (o.pc == kVideoRender) {   // a movie object (hud2+ captures); its VIDEO event fills it
                    HudVideo hv;
                    hv.object = o.addr;
                    object_video.back() = int(hf.videos.size());
                    hf.videos.push_back(hv);
                }
            }
            const std::uint32_t off = rd32(p + 8);
            if (off == ~0U) { ++hf.stats.objects_no_offset; switches.emplace_back(0, idx); }
            else switches.emplace_back(off, idx);
            break;
        }
        case kEvMarker: {
            // {pc, byte offset (~0: none), slot, car, player, points, world xyz, viewport, viewport +0x00 x 16, +0x48 x
            // 4, +0x78, +0x7C, +0x84, +0x88} (hud_capture.cpp, at DrawPositionMarker 0x1531C0)
            if (n < 4 * 34) break;
            HudMarker mk;
            mk.pass_ox = pass_ox;   // the pass it is drawn in (split screen: its view)
            mk.pass_oy = pass_oy;
            mk.slot = rd32(p + 8);
            mk.car = rd32(p + 12);
            mk.player = rd32(p + 16);
            mk.points = rd32(p + 20) != 0;
            for (int k = 0; k < 3; ++k) mk.world[k] = f32_of(rd32(p + 24 + 4 * k));
            for (int k = 0; k < 16; ++k) mk.screen[k / 4][k % 4] = f32_of(rd32(p + 40 + 4 * k));
            for (int k = 0; k < 4; ++k) mk.k[k] = f32_of(rd32(p + 104 + 4 * k));
            mk.sw = int(rd32(p + 120));
            mk.sh = int(rd32(p + 124));
            mk.znear = f32_of(rd32(p + 128));
            mk.zfar = f32_of(rd32(p + 132));
            hud_marker_project(mk);
            const int idx = int(hf.markers.size());
            hf.markers.push_back(mk);
            const std::uint32_t off = rd32(p + 4);
            marker_switches.emplace_back(off == ~0U ? 0U : off, idx);
            break;
        }
        case kEvGauge: {   // {component, 1, car, revs, limit, low, gear, manual} / {component, 2, score, boosting}
            if (n < 16) break;
            HudGauge g;
            g.component = rd32(p);
            g.kind = int(rd32(p + 4));
            g.car = rd32(p + 8);
            if (g.kind == 1 && n >= 32) {
                g.revs = f32_of(rd32(p + 12));
                g.limit = f32_of(rd32(p + 16));
                g.low = f32_of(rd32(p + 20));
                g.gear = int(rd32(p + 24));
                g.manual = rd32(p + 28) != 0;
            } else if (g.kind == 2) {
                g.boosting = rd32(p + 12) != 0;
            } else {
                break;
            }
            hf.gauges.push_back(g);
            break;
        }
        case kEvFeCar: {   // {index, car, viewport 1's RwCamera, 0}
            if (n < 16) break;
            HudFeCar c;
            c.index = rd32(p);
            c.car = rd32(p + 4);
            c.rwcamera = rd32(p + 8);
            c.player = rd32(p + 12);   // padpaint
            hf.fe_cars.push_back(c);
            break;
        }
        case kEvTicker: {   // menu-font: {object, text address, data +0x04, +0x08, +0x0C, recip x, y, font raster, n, n codes}
            if (n < 4 * 9 || hf.objects.empty() || hf.objects.back().addr != rd32(p)) break;
            HudObject& o = hf.objects.back();
            o.ticker_scroll = f32_of(rd32(p + 8));
            o.ticker_extent = f32_of(rd32(p + 12));
            o.ticker_gap = f32_of(rd32(p + 16));
            o.ticker_recip[0] = f32_of(rd32(p + 20));
            o.ticker_recip[1] = f32_of(rd32(p + 24));
            o.ticker_font = rd32(p + 28);
            const std::uint32_t nc = std::min<std::uint32_t>(rd32(p + 32) & 0xFFFFU, (n - 36) / 2);
            o.ticker_port = (rd32(p + 32) & 0x80000000U) != 0;   // the port's text (the game drew its own)
            o.ticker_text.clear();
            for (std::uint32_t k = 0; k < nc; ++k) o.ticker_text.push_back(char16_t(rd32(p + 36 + 4 * (k / 2)) >> (16 * (k & 1)) & 0xFFFFU));
            break;
        }
        case kEvGlobe: {   // hud_capture.cpp observe_globe
            if (n < 4 * 46) break;
            HudGlobe g;
            g.object = rd32(p);
            for (int k = 0; k < 3; ++k) g.pos[k] = f32_of(rd32(p + 4 + 4 * k));
            const std::uint32_t w3 = rd32(p + 16), w4 = rd32(p + 20), w5 = rd32(p + 24);
            g.lat = std::uint16_t(w3); g.lon = std::uint16_t(w3 >> 16);
            g.shape[0] = std::uint16_t(w4); g.shape[1] = std::uint16_t(w4 >> 16);
            g.alpha = std::uint8_t(w5); g.reveal = std::uint8_t(w5 >> 8); g.highlight = std::uint8_t(w5 >> 16); g.region = std::int8_t(w5 >> 24);
            for (int k = 0; k < 8; ++k) g.space[k] = f32_of(rd32(p + 28 + 4 * k));
            for (int k = 0; k < 4; ++k) g.sphere_pos[k] = f32_of(rd32(p + 60 + 4 * k));
            for (int k = 0; k < 5; ++k) g.texture[k] = rd32(p + 76 + 4 * k);
            for (int k = 0; k < 16; ++k) g.view[k / 4][k % 4] = f32_of(rd32(p + 96 + 4 * k));
            for (int k = 0; k < 4; ++k) g.k[k] = f32_of(rd32(p + 160 + 4 * k));
            g.znear = f32_of(rd32(p + 176));
            g.zfar = f32_of(rd32(p + 180));
            for (int k = 0; k < 5; ++k) g.tex_key[k] = texture(g.texture[k], -1);   // fe2: the rasters as the HUD's
            g.draw_index = hf.draws.size();
            globe_open = int(hf.globes.size());
            hf.globes.push_back(g);
            break;
        }
        case kEvBlur2d: {   // hud_capture.cpp observe_blur2d: {object, space (8), centre (2), on}
            if (n < 4 * 12) break;
            HudBlur2d b;
            b.object = rd32(p);
            for (int k = 0; k < 8; ++k) b.space[k] = f32_of(rd32(p + 4 + 4 * k));
            b.centre[0] = f32_of(rd32(p + 36));
            b.centre[1] = f32_of(rd32(p + 40));
            b.on = rd32(p + 44) != 0;
            if (n >= 4 * 18) {
                for (int k = 0; k < 6; ++k) b.data[k] = f32_of(rd32(p + 48 + 4 * k));
                b.has_data = true;
            }
            b.draw_index = hf.draws.size();
            blur_open = int(hf.blurs2d.size());
            hf.blurs2d.push_back(b);
            break;
        }
        case kEvVideo: {
            // {object, decoder, slot index, slot +0x00 .. +0x14, decoder +0x30, +0x38 .. +0x48, 0, host slot (~0: not
            // grabbed), bytes, data +0x00, +0x04, +0x14}
            if (n < 4 * 21) break;
            HudVideo hv;
            hv.object = rd32(p);
            hv.decoder = rd32(p + 4);
            hv.slot = rd32(p + 8);
            hv.pic = rd32(p + 12);
            hv.tiles_x = int(rd32(p + 16));
            hv.tiles_y = int(rd32(p + 20));
            hv.mb_w = int(rd32(p + 24));
            hv.mb_h = int(rd32(p + 28));
            hv.decoded = rd32(p + 40);
            const std::uint32_t host = rd32(p + 64), bytes = rd32(p + 68);
            hv.tiles_w = f32_of(rd32(p + 72));
            hv.tiles_h = f32_of(rd32(p + 76));
            hv.backing = (rd32(p + 80) & 0xFF) != 0;
            const bool sane = hv.mb_w > 0 && hv.mb_h > 0 && hv.mb_w <= 64 && hv.mb_h <= 64 && bytes == std::uint32_t(hv.mb_w * hv.mb_h) * 1024U;
            static const bool stamp_fast = [] { const char* e = std::getenv("B3_FEED_MOVIE_STAMP"); return !(e && *e == '0'); }();
            // B3_FEED_MOVIE_LINEAR, default 1: the event's serial (word 15; hud_capture.cpp observe_video) names the
            // movie worker's linear image of the bytes the capture put in the image's slot this poll
            static const bool linear_feed = [] { const char* e = std::getenv("B3_FEED_MOVIE_LINEAR"); return !(e && *e == '0'); }();
            static const bool linear_check = [] { const char* e = std::getenv("B3_FEED_MOVIE_LINEAR_CHECK"); return e && *e && *e != '0'; }();
            // b3host/movie_serial.h: kSlotNotGrabbed in the serial word: the capture left the slot out of this poll's
            // grabs (the picture only by its serial)
            const std::uint32_t serial_word = rd32(p + 60);
            const bool slot_stale = (serial_word & b3host::kSlotNotGrabbed) != 0;
            const std::uint32_t serial = serial_word & ~b3host::kSlotNotGrabbed;
            bool by_ref = false, stale_miss = false;
            if (sane && host != ~0U && host < 4 && stamp_fast && linear_feed && serial != 0) {
                auto& last = pictures[hv.pic];
                PictureMark& mk = picture_mark_[hv.pic];
                const std::uint32_t base = kMovieBase + kMovieSlot * host;
                if (last && last->serial == serial && mk.serial == serial && last->w == 16 * hv.mb_w && last->h == 16 * hv.mb_h) {
                    by_ref = true;   // (the same picture: the image's slot holds its bytes still)
                    mk = PictureMark{im.stamp(), im.clears(), slot_stale ? ~0U : host, bytes, serial};
                } else if (auto px = b3host::movie_pictures().take(serial, hv.mb_w, hv.mb_h); px && px->size() == bytes) {
                    auto pic = std::make_shared<HudPicture>();
                    pic->src = hv.pic;
                    pic->w = 16 * hv.mb_w;
                    pic->h = 16 * hv.mb_h;
                    pic->ext = std::move(px);
                    pic->serial = serial;
                    if (linear_check) {   // the image's bytes untiled as below, compared
                        std::vector<std::uint8_t> u(bytes);
                        alignas(16) std::uint8_t mb[1024];
                        bool ok = true;
                        // the slot not grabbed: the capture's strips of this serial (the bytes the slot would hold)
                        const auto strips = slot_stale ? b3host::movie_serial_only().strips_of(serial) : nullptr;
                        if (slot_stale && (!strips || strips->size() != bytes)) ok = false;
                        for (int c = 0; c < hv.mb_w && ok; ++c)
                            for (int r = 0; r < hv.mb_h; ++r) {
                                if (slot_stale) std::memcpy(mb, strips->data() + std::size_t(c * hv.mb_h + r) * 1024U, 1024);
                                else if (!im.read(base + std::uint32_t(c * hv.mb_h + r) * 1024U, mb, 1024)) { ok = false; break; }
                                for (int yy = 0; yy < 16; ++yy)
                                    movie_pixels16(u.data() + (std::size_t(r * 16 + yy) * pic->w + std::size_t(c) * 16) * 4, mb + yy * 64);
                            }
                        ++linear_checked;
                        // B3NATIVE_MOVIE_GPUCSC: an image of planes compared through their CPU conversion
                        std::vector<std::uint8_t> conv;
                        if (pic->ext->planes()) {
                            conv.resize(bytes);
                            b3host::movie_csc_ref(pic->ext->data(), pic->w, pic->h, conv.data());
                        }
                        const bool differ = !ok || std::memcmp(u.data(), conv.empty() ? pic->ext->data() : conv.data(), bytes) != 0;
                        if (differ) ++linear_bad;
                        if (linear_checked % 600 == 0 || (differ && linear_bad <= 4)) {
                            std::printf("[b3live] FE-7 feed linear check (B3_FEED_MOVIE_LINEAR_CHECK): %llu pictures compared, %llu differ\n",
                                        static_cast<unsigned long long>(linear_checked), static_cast<unsigned long long>(linear_bad));
                            std::fflush(stdout);
                        }
                    }
                    last = pic;
                    mk = PictureMark{im.stamp(), im.clears(), slot_stale ? ~0U : host, bytes, serial};
                    by_ref = true;
                    ++linear_taken;
                    if (linear_taken % 1800 == 1) {
                        std::printf("[b3live] FE-7 feed: movie pictures by reference (B3_FEED_MOVIE_LINEAR 1): %llu taken, %llu made from the image\n",
                                    static_cast<unsigned long long>(linear_taken), static_cast<unsigned long long>(linear_missed));
                        std::fflush(stdout);
                    }
                } else {
                    ++linear_missed;
                    if (slot_stale) {   // not in the slot either: the last picture stays; the next one grabbed whole
                        stale_miss = true;
                        b3host::movie_serial_only().regrab.store(true, std::memory_order_release);
                        const std::uint64_t m = b3host::movie_serial_only().missed.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (m <= 4 || m % 100 == 0) {
                            std::printf("[b3live] FE-9 feed: movie picture %u missed by serial with its slot not grabbed (%llu missed): the last picture kept\n",
                                        serial, static_cast<unsigned long long>(m));
                            std::fflush(stdout);
                        }
                    }
                }
            }
            if (by_ref || stale_miss) {
                // (the picture set above, or kept: FE-9 A2's miss)
            } else if (sane && host != ~0U && host < 4 && stamp_fast) {   // hud.h picture_mark_
                const std::uint32_t base = kMovieBase + kMovieSlot * host;
                auto& last = pictures[hv.pic];
                PictureMark& mk = picture_mark_[hv.pic];
                const bool same = last && last->w == 16 * hv.mb_w && last->h == 16 * hv.mb_h && mk.host == host && mk.bytes == bytes &&
                                  mk.clears == im.clears() && im.unchanged_since(base, bytes, mk.stamp);
                if (!same) {
                    const std::uint32_t st = im.stamp();
                    auto pic = std::make_shared<HudPicture>();
                    pic->src = hv.pic;
                    pic->w = 16 * hv.mb_w;
                    pic->h = 16 * hv.mb_h;
                    pic->rgba.resize(std::size_t(pic->w) * pic->h * 4);   // (every byte written below, as the copy's untile)
                    alignas(16) std::uint8_t mb[1024];
                    bool ok = true;
                    // macroblock k = c x rows + r: strip c's rows 16 r .. 16 r + 15, 64 bytes each [L SetTileTexture]
                    for (int c = 0; c < hv.mb_w && ok; ++c)
                        for (int r = 0; r < hv.mb_h; ++r) {
                            if (!im.read(base + std::uint32_t(c * hv.mb_h + r) * 1024U, mb, 1024)) { ok = false; break; }
                            for (int yy = 0; yy < 16; ++yy)
                                movie_pixels16(pic->rgba.data() + (std::size_t(r * 16 + yy) * pic->w + std::size_t(c) * 16) * 4, mb + yy * 64);
                        }
                    if (ok) {
                        last = pic;
                        mk = PictureMark{st, im.clears(), host, bytes, 0};
                    }
                }
            } else if (sane && host != ~0U && host < 4) {
                std::vector<std::uint8_t>& scratch = video_scratch_;
                scratch.resize(bytes);
                if (im.read(kMovieBase + kMovieSlot * host, scratch.data(), bytes)) {
                    auto& last = pictures[hv.pic];
                    std::vector<std::uint8_t>& built = picture_raw_[hv.pic];   // the bytes `last` was made from
                    const bool same = last && built.size() == scratch.size() && std::memcmp(built.data(), scratch.data(), scratch.size()) == 0;
                    if (!same || last->w != 16 * hv.mb_w || last->h != 16 * hv.mb_h) {
                        built.swap(scratch);
                        const std::vector<std::uint8_t>& raw = built;
                        auto pic = std::make_shared<HudPicture>();
                        pic->src = hv.pic;
                        pic->w = 16 * hv.mb_w;
                        pic->h = 16 * hv.mb_h;
                        // not zeroed first (NoInitAlloc): the strips below write every byte (mb_w strips of 16 columns,
                        // each row of the w = 16 mb_w)
                        pic->rgba.resize(std::size_t(pic->w) * pic->h * 4);
                        // strip c (16 px wide, the full height) at c x rows x 1024, 64 bytes a row [L SetTileTexture]
                        for (int c = 0; c < hv.mb_w; ++c)
                            for (int r = 0; r < pic->h; ++r) {
                                const std::uint8_t* src = raw.data() + std::size_t(c) * hv.mb_h * 1024 + std::size_t(r) * 64;
                                std::uint8_t* dst = pic->rgba.data() + (std::size_t(r) * pic->w + std::size_t(c) * 16) * 4;
                                movie_pixels16(dst, src);   // 16 pixels, alpha 0x80 -> 0xFF
                            }
                        last = pic;
                    }
                }
            }
            if (const auto it = pictures.find(hv.pic); it != pictures.end() && it->second && it->second->w == 16 * hv.mb_w && it->second->h == 16 * hv.mb_h)
                hv.picture = it->second;
            int vi = -1;
            for (std::size_t o = hf.objects.size(); o-- > 0;)
                if (hf.objects[o].addr == hv.object) { vi = object_video[o]; if (vi < 0) object_video[o] = vi = int(hf.videos.size()); break; }
            if (vi >= 0 && std::size_t(vi) < hf.videos.size()) hf.videos[std::size_t(vi)] = std::move(hv);
            else hf.videos.push_back(std::move(hv));
            break;
        }
        default:
            break;
        }
    }
    // a 2-player split screen (Is2PlayerSplitScreen: *0x51BA88 == 0x51AEC0).
    if (im.u32(0x51BA88) == 0x51AEC0U && !hf.draws.empty()) {
        hf.split = true;
        int w = 0, h = 0;
        std::uint32_t fbw = 0;
        for (const HudDraw& d : hf.draws) fbw = std::max(fbw, d.fbw);
        for (HudMarker& mk : hf.markers) {   // every marker (drawn or not) to frame space, with its view
            mk.view = mk.pass_oy > 0 ? 1 : 0;
            if (mk.valid) { mk.x += float(mk.pass_ox); mk.y += float(mk.pass_oy); }
        }
        for (HudDraw& d : hf.draws) {
            d.scissor[0] += hf.ox; d.scissor[2] += hf.ox;
            d.scissor[1] += hf.oy; d.scissor[3] += hf.oy;
            if (d.marker >= 0) for (HudVertex& v : d.tri) { v.x += float(d.pass_ox); v.y += float(d.pass_oy); }
            if (d.fbw == fbw) { w = std::max(w, d.scissor[2] + 1); h = std::max(h, d.scissor[3] + 1); }
        }
        hf.ox = hf.oy = 0;
        if (w > 0 && h > 0) { hf.width = w; hf.height = h; }
    }
    if (refs) hud_anchor_markers(hf, *refs);
    return out;
}

// ---- the front end's wide layout --------------------------------------------------------------------------------

HudFrontendRule hud_frontend_rule(const HudDraw& d, float right) {
    HudFrontendRule r;
    if (d.video >= 0 || d.tri.empty()) return r;   // a movie never stretches
    for (std::size_t t0 = 0; t0 + 2 < d.tri.size() && !r.span; t0 += 3) {
        const float lo = std::min({d.tri[t0].x, d.tri[t0 + 1].x, d.tri[t0 + 2].x});
        const float hi = std::max({d.tri[t0].x, d.tri[t0 + 1].x, d.tri[t0 + 2].x});
        r.span = lo <= 0.5f && hi >= right - 0.5f;
    }
    if (r.span || d.texture != 0) return r;
    float dlo = 1e30f, dhi = -1e30f;
    for (const HudVertex& v : d.tri) { dlo = std::min(dlo, v.x); dhi = std::max(dhi, v.x); }
    const bool l = std::fabs(dlo) < 0.5f, rr = std::fabs(dhi - right) < 0.5f;
    // reaching an edge from inside: not a line lying past it (the Crash Nav crosshair's vertical line at 639.9..644.9)
    r.fill = (l && dhi < right - 0.5f) || (rr && dlo > 0.5f) || (l && rr);
    return r;
}

void hud_frontend_vertex(const HudDraw& d, const HudFrontendRule& r, std::size_t vi, float right, float ext, bool repeat,
                         float& x, float& u, float& v) {
    const HudVertex& hv = d.tri[vi];
    x = hv.x; u = hv.u; v = hv.v;
    float dx = 0;
    if (r.span) {
        // its vertices on or past an edge go out by ext, the others stay (the backdrop `bg` is three full-width strips
        // fading into the movie's window: the window keeps its 4:3 place)
        dx = hv.x <= 0.5f ? -ext : hv.x >= right - 0.5f ? ext : 0.0f;
        const std::size_t t0 = vi - vi % 3;
        if (dx != 0 && repeat && t0 + 2 < d.tri.size()) {   // the grid (0..656): u / v follow the triangle's gradient
            const HudVertex &a = d.tri[t0], &b = d.tri[t0 + 1], &c = d.tri[t0 + 2];
            const float det = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
            if (std::fabs(det) > 1e-6f) {
                u += ((b.u - a.u) * (c.y - a.y) - (c.u - a.u) * (b.y - a.y)) / det * dx;
                v += ((b.v - a.v) * (c.y - a.y) - (c.v - a.v) * (b.y - a.y)) / det * dx;
            }
        }
    } else if (r.fill) {   // its vertices on an edge go to the output's edge; the others stay on the piece they meet
        if (r.stretch_dx != 0.0f && hv.x < r.stretch_hi - 0.5f) dx = r.stretch_at(hv.x);   // on the moved curve
        else if (r.end_dx != 0.0f && std::fabs(hv.x - r.end_x) < 0.5f) dx = r.end_dx;   // fe3: meeting a moved cap
        else if (std::fabs(hv.x) < 0.5f) dx = -ext;
        else if (std::fabs(hv.x - right) < 0.5f) dx = ext;
    } else if (r.move != 0.0f) {   // fe3: a cap, whole
        dx = r.move;
    } else if (r.stretch_dx != 0.0f && r.stretch_hi > r.stretch_lo) {   // the curve's linear shift
        dx = r.stretch_at(hv.x);
    }
    x = hv.x + dx;
}

// ---- fe3: the front end's panel layout --------------------------------------------------------------------------------

namespace {
// object render callbacks [C names, decomp config/symbol_addrs_b3names.txt]
constexpr std::uint32_t kBoxRender = 0x001D5EA0U;            // CGt2dObjectBox::_Render
constexpr std::uint32_t kScrollingTextRender = 0x0031C990U;  // CB3ScrollingText2dObject::_Render
constexpr std::uint32_t kSelectionBarRender = 0x003720F0U;   // CB3SelectionBar2dObject::_Render
}

bool hud_overlay_panels(const HudFrame& f) {
    constexpr std::uint32_t kHeadingBarRender = 0x0031B130U, kPromptBarRender = 0x003D7B40U;   // [C names, decomp tables]
    bool panel = false;
    for (const HudDraw& d : f.draws) {
        if (d.object < 0 || std::size_t(d.object) >= f.objects.size()) continue;
        const HudObject& o = f.objects[std::size_t(d.object)];
        if (o.component >= 0) return false;
        panel = panel || o.pc == kHeadingBarRender || o.pc == kPromptBarRender;
    }
    return panel;
}

std::vector<float> hud_overlay_shifts(const HudFrame& f, float right, float ext, std::vector<bool>* vertexwise) {
    constexpr std::uint32_t kHeadingBarRender = 0x0031B130U, kPromptBarRender = 0x003D7B40U;
    constexpr std::uint32_t kRoundedPanelRender = 0x003A2850U;   // CB3RoundedPanel2dObject::_Render [C name]: a dialog
    const std::size_t n = f.draws.size();
    std::vector<float> out(n, 0.0f);
    auto box = [&](const HudDraw& d, float b[4]) {
        b[0] = b[1] = 1e30f; b[2] = b[3] = -1e30f;
        for (const HudVertex& v : d.tri) { b[0] = std::min(b[0], v.x); b[1] = std::min(b[1], v.y); b[2] = std::max(b[2], v.x); b[3] = std::max(b[3], v.y); }
    };
    auto pc = [&](const HudDraw& d) { return d.object >= 0 && std::size_t(d.object) < f.objects.size() ? f.objects[std::size_t(d.object)].pc : 0U; };
    float band[2] = {1e30f, -1e30f}, prompt_top = 1e30f;
    for (const HudDraw& d : f.draws) {
        if (d.tri.empty()) continue;
        float b[4];
        box(d, b);
        if (pc(d) == kHeadingBarRender && d.texture == 0) { band[0] = std::min(band[0], b[1]); band[1] = std::max(band[1], b[3]); }
        if (pc(d) == kPromptBarRender && d.texture == 0) prompt_top = std::min(prompt_top, b[1]);
    }
    enum { kNone, kBand, kPrompt, kBody };
    std::vector<int> group(n, kNone);
    float u[2][2] = {{1e30f, -1e30f}, {1e30f, -1e30f}};   // band / prompt row x extents
    for (std::size_t i = 0; i < n; ++i) {
        const HudDraw& d = f.draws[i];
        if (d.tri.empty() || pc(d) == kHeadingBarRender || pc(d) == kPromptBarRender) continue;
        float b[4];
        box(d, b);
        // at an edge: hud2's (the selection bar, bands): a vertex ON the 4:3 box's edge.
        bool on_edge = false;
        for (const HudVertex& v : d.tri) on_edge = on_edge || std::fabs(v.x) < 0.5f || std::fabs(v.x - right) < 0.5f;
        if (on_edge) continue;
        const int g = b[1] >= prompt_top - 2.0f ? kPrompt : (b[1] >= band[0] - 2.0f && b[3] <= band[1] + 2.0f) ? kBand : kBody;
        group[i] = g;
        if (g != kBody) { float* e = u[g == kBand ? 0 : 1]; e[0] = std::min(e[0], b[0]); e[1] = std::max(e[1], b[2]); }
    }
    // the menu column: body draws entirely left of x 280, and any body draw starting at one of their left edges -- the
    // highlighted row is drawn larger and runs past 280
    constexpr std::uint32_t kStatPlateRender = 0x003CD920U;   // [C capture: crashnav's ELIMINATOR results, objects 7..9]
    std::vector<char> on_plate(n, 0);
    for (std::size_t j = 0; j < n; ++j) {
        if (pc(f.draws[j]) != kStatPlateRender || f.draws[j].tri.empty()) continue;
        float p[4];
        box(f.draws[j], p);
        for (std::size_t i = 0; i < n; ++i) {
            if (group[i] != kBody || i == j) continue;
            float b[4];
            box(f.draws[i], b);
            on_plate[i] = on_plate[i] || (b[0] >= p[0] - 2.0f && b[2] <= p[2] + 2.0f && b[1] >= p[1] - 2.0f && b[3] <= p[3] + 2.0f);
        }
    }
    std::vector<float> lefts;
    float col_lo = 1e30f, col_hi = -1e30f;
    for (std::size_t i = 0; i < n; ++i) {
        if (group[i] != kBody || on_plate[i]) continue;
        float b[4];
        box(f.draws[i], b);
        if (b[2] <= 280.0f) { lefts.push_back(b[0]); col_lo = std::min(col_lo, b[0]); col_hi = std::max(col_hi, b[2]); }
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (group[i] != kBody || on_plate[i]) continue;
        float b[4];
        box(f.draws[i], b);
        const float mid = 0.5f * (b[0] + b[2]);
        bool column = b[2] <= 280.0f || (mid >= col_lo && mid <= col_hi && mid < 280.0f);
        for (float l : lefts) column = column || (b[0] < 200.0f && std::fabs(b[0] - l) < 2.0f);
        if (!column) continue;
        bool covered = false;
        for (std::size_t j = i + 1; j < n && !covered; ++j) {
            if (pc(f.draws[j]) != kRoundedPanelRender || f.draws[j].tri.empty()) continue;
            float c[4];
            box(f.draws[j], c);
            covered = c[0] < b[2] && c[2] > b[0] && c[1] < b[3] && c[3] > b[1];
        }
        if (!covered) out[i] = -ext;
    }
    // the selection bar of a moved row (its brackets beside the item; its lines run to the 4:3 edges)
    if (vertexwise) vertexwise->assign(n, false);
    for (std::size_t i = 0; i < n && vertexwise; ++i) {
        const HudDraw& d = f.draws[i];
        if (pc(d) != kSelectionBarRender || d.tri.empty()) continue;
        float b[4];
        box(d, b);
        for (std::size_t j = 0; j < n; ++j) {
            if (group[j] != kBody || out[j] == 0.0f) continue;
            float c[4];
            box(f.draws[j], c);
            if (c[1] < b[3] && c[3] > b[1]) { out[i] = out[j]; (*vertexwise)[i] = true; break; }
        }
    }
    for (int g = 0; g < 2; ++g) {
        if (u[g][0] > u[g][1]) continue;
        const float c = 0.5f * (u[g][0] + u[g][1]) - 0.5f * right;
        const float s = c > 20.0f ? ext : c < -20.0f ? -ext : 0.0f;
        for (std::size_t i = 0; i < n; ++i) if (group[i] == (g == 0 ? kBand : kPrompt)) out[i] = s;
    }
    return out;
}

HudFrontendPlan hud_frontend_plan(const HudFrame& f, float right, float ext, const std::function<float(const HudDraw&)>& roughness,
                                  const std::function<bool(const HudDraw&)>& tv_static) {
    HudFrontendPlan plan;
    const std::size_t n = f.draws.size();
    plan.rule.resize(n);
    if (!(ext > 0.0f)) return plan;
    auto pc_of = [&](const HudDraw& d) { return d.object >= 0 && std::size_t(d.object) < f.objects.size() ? f.objects[std::size_t(d.object)].pc : 0U; };
    auto extent = [](const HudDraw& d, float& lo, float& hi) {
        lo = 1e30f; hi = -1e30f;
        for (const HudVertex& v : d.tri) { lo = std::min(lo, v.x); hi = std::max(hi, v.x); }
    };
    std::vector<int> cap_side(n, 0);   // a textured one-sided edge piece: -1 left / +1 right
    std::vector<char> picture(n, 0);   // a span that keeps 4:3 because what it samples is not smooth
    for (std::size_t i = 0; i < n; ++i) {
        const HudDraw& d = f.draws[i];
        HudFrontendRule& r = plan.rule[i];
        if (d.video >= 0 || d.tri.empty()) continue;   // movies keep 4:3
        const std::uint32_t pc = pc_of(d);
        if (d.texture == 0) {
            if (pc == kBoxRender) continue;   // content boxes
            r = hud_frontend_rule(d, right);    // spans and fills
            continue;
        }
        if (pc == kScrollingTextRender && hud_in_clip_region(d, right)) { r.fade = true; continue; }
        bool span = false, at_l = false, at_r = false;
        for (std::size_t t0 = 0; t0 + 2 < d.tri.size(); t0 += 3) {
            const float lo = std::min({d.tri[t0].x, d.tri[t0 + 1].x, d.tri[t0 + 2].x});
            const float hi = std::max({d.tri[t0].x, d.tri[t0 + 1].x, d.tri[t0 + 2].x});
            span = span || (lo <= 0.5f && hi >= right - 0.5f);
            at_l = at_l || std::fabs(lo) < 0.5f;
            at_r = at_r || std::fabs(hi - right) < 0.5f;
        }
        const bool repeat = d.wms == 0 || d.wms == 3;
        if (span) {
            // a translucent full-width layer (alpha < 128: drawn over the page, not a picture of its own) is an effect
            // -- the garage's TV static between cars (rough 82, alpha 106) -- and covers the window like the page
            std::uint8_t alpha = 0;
            for (const HudVertex& v : d.tri) alpha = std::max(alpha, v.rgba[3]);
            const bool layer = (alpha > 0 && alpha < 128) || (tv_static && tv_static(d));
            r.span = repeat || pc == kSelectionBarRender || roughness(d) < kFeSmooth || layer;
            r.tile = layer && !repeat && roughness(d) >= kFeSmooth;   // the static's blocks stay square: tiled, not stretched
            picture[i] = !r.span;
            continue;
        }
        if (at_l != at_r) {
            cap_side[i] = at_l ? -1 : 1;
            if (!repeat && roughness(d) < kFeSmooth) r.span = true;   // a uniform piece running off one edge stretches there
        }
    }
    // caps: a one-sided textured piece whose object has an untextured draw ending where the piece begins
    for (std::size_t i = 0; i < n; ++i) {
        if (cap_side[i] == 0 || f.draws[i].object < 0) continue;
        float plo, phi;
        extent(f.draws[i], plo, phi);
        const float inner = cap_side[i] > 0 ? plo : phi;
        for (std::size_t j = 0; j < n; ++j) {
            const HudDraw& g = f.draws[j];
            if (j == i || g.texture != 0 || g.object != f.draws[i].object || g.video >= 0 || !plan.rule[j].fill) continue;
            float glo, ghi;
            extent(g, glo, ghi);
            const float end = cap_side[i] > 0 ? ghi : glo;
            if (std::fabs(end - inner) >= 0.5f) continue;
            plan.rule[i] = HudFrontendRule{};
            plan.rule[i].move = float(cap_side[i]) * ext;
            plan.rule[j].end_x = inner;
            plan.rule[j].end_dx = float(cap_side[i]) * ext;
        }
    }
    // the heading bar's big_curve (a rough piece at the left 4:3 edge, 0..272) hugs the window's left edge: its foot
    // goes out by ext, its top end half as far (moved more than stretched, chosen after seeing a one-sided stretch)
    constexpr std::uint32_t kHeadingBarPc = 0x0031B130U;   // CB3HeadingBar2dObject::_Render [C names, decomp tables]
    for (std::size_t i = 0; i < n; ++i) {
        const HudDraw& d = f.draws[i];
        if (cap_side[i] != -1 || d.texture == 0 || pc_of(d) != kHeadingBarPc || plan.rule[i].extends()) continue;
        float lo, hi;
        extent(d, lo, hi);
        if (!(hi - lo > 1.0f)) continue;
        plan.rule[i] = HudFrontendRule{};
        plan.rule[i].stretch_lo = lo; plan.rule[i].stretch_hi = hi; plan.rule[i].stretch_dx = -ext; plan.rule[i].stretch_dx_hi = -0.5f * ext;
        for (std::size_t j = 0; j < n; ++j) {
            const HudDraw& g = f.draws[j];
            if (j == i || g.texture != 0 || g.object != d.object || !plan.rule[j].fill) continue;
            float glo, ghi;
            extent(g, glo, ghi);
            if (glo <= lo + 0.5f || glo >= hi - 0.5f) continue;   // its left end on the curve
            // every vertex of it over the curve's span moves as the curve does there: the band's body (76) and its
            // lines (161: they kept their x and left a gap once the curve moved)
            plan.rule[j].end_x = glo;
            plan.rule[j].end_dx = plan.rule[i].stretch_at(glo);
            plan.rule[j].stretch_lo = lo; plan.rule[j].stretch_hi = hi;
            plan.rule[j].stretch_dx = plan.rule[i].stretch_dx; plan.rule[j].stretch_dx_hi = plan.rule[i].stretch_dx_hi;
        }
    }
    // pictures (not movies, not full width) reaching a 4:3 edge, at least 48 units each way: side-filled like the
    // backdrop over their own extent (the Crash Nav map's tiles at the left edge)
    for (std::size_t i = 0; i < n; ++i) {
        const HudDraw& d = f.draws[i];
        // one textured quad (an image or a tile of one; text, curves and panels are other shapes or full width)
        if (plan.rule[i].extends() || d.video >= 0 || d.texture == 0 || d.tri.size() != 6) continue;
        float lo, hi;
        extent(d, lo, hi);
        const bool left = std::fabs(lo) <= 0.5f, right_edge = std::fabs(hi - right) <= 0.5f;
        if (left == right_edge || hi - lo < 48.0f) continue;   // one edge, not the full width (a backdrop candidate)
        HudFrontendPlan::EdgeImage e;
        e.draw = int(i);
        e.box[0] = lo; e.box[2] = hi; e.box[1] = 1e30f; e.box[3] = -1e30f;
        std::uint8_t a = 0;
        for (const HudVertex& v : d.tri) { e.box[1] = std::min(e.box[1], v.y); e.box[3] = std::max(e.box[3], v.y); a = std::max(a, v.rgba[3]); }
        // the part the GS draws: the map's tiles run past their panel, clipped by its scissor (0..388)
        e.box[1] = std::max(e.box[1], float(d.scissor[1]));
        e.box[3] = std::min(e.box[3], float(d.scissor[3] + 1));
        if (left && float(d.scissor[0]) > 0.5f) continue;                       // clipped short of the edge
        if (right_edge && float(d.scissor[2] + 1) < right - 0.5f) continue;
        if (a == 0 || e.box[3] - e.box[1] < 48.0f) continue;
        plan.edge_images.push_back(e);
    }
    // the backdrop: the first movie reaching an edge (all its draws), else the first full-width picture
    std::map<int, std::array<float, 4>> movie_box;
    std::map<int, std::size_t> movie_last;
    std::vector<int> movie_order;
    for (std::size_t i = 0; i < n; ++i) {
        const HudDraw& d = f.draws[i];
        if (d.video < 0 || d.tri.empty()) continue;
        auto it = movie_box.find(d.video);
        if (it == movie_box.end()) { it = movie_box.emplace(d.video, std::array<float, 4>{1e30f, 1e30f, -1e30f, -1e30f}).first; movie_order.push_back(d.video); }
        for (const HudVertex& v : d.tri) {
            it->second[0] = std::min(it->second[0], v.x); it->second[1] = std::min(it->second[1], v.y);
            it->second[2] = std::max(it->second[2], v.x); it->second[3] = std::max(it->second[3], v.y);
        }
        movie_last[d.video] = i;
    }
    for (int m : movie_order) {
        const auto& b = movie_box[m];
        if (b[0] <= 0.5f || b[2] >= right - 0.5f) {
            plan.backdrop = int(movie_last[m]);
            std::copy(b.begin(), b.end(), plan.box);
            return plan;
        }
    }
    if (!movie_order.empty()) return plan;
    for (std::size_t i = 0; i < n; ++i) {
        const HudDraw& d = f.draws[i];
        if (!picture[i] || plan.rule[i].extends()) continue;
        float lo, hi;
        extent(d, lo, hi);
        if (lo < -0.5f || lo > 0.5f || hi < right - 0.5f || hi > right + 0.5f) continue;
        std::uint8_t a = 0;
        for (const HudVertex& v : d.tri) a = std::max(a, v.rgba[3]);
        if (a == 0) continue;
        plan.backdrop = int(i);
        plan.box[0] = lo; plan.box[2] = hi; plan.box[1] = 1e30f; plan.box[3] = -1e30f;
        for (const HudVertex& v : d.tri) { plan.box[1] = std::min(plan.box[1], v.y); plan.box[3] = std::max(plan.box[3], v.y); }
        break;
    }
    return plan;
}

std::uint8_t host_skip_hint_decode(const Image& im) {
    std::uint8_t head[16];
    if (!im.read(kHostSkipBase, head, 16) || rd32(head) != 0x314B5348U) return 0;   // 'HSK1'
    return std::uint8_t(std::min<std::uint32_t>(rd32(head + 8), 255U));
}

void picture_from_backgrounds(const std::uint8_t* on_black, const std::uint8_t* on_white, std::size_t n, float gain,
                              std::vector<std::uint8_t>& rgba) {
    rgba.assign(n * 4, 0);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint8_t* b = on_black + 4 * i;
        const std::uint8_t* w = on_white + 4 * i;
        int d = 0;
        for (int c = 0; c < 3; ++c) d = std::max(d, int(w[c]) - int(b[c]));
        const float a = std::clamp(1.0f - float(d) / 255.0f, 0.0f, 1.0f);
        std::uint8_t* q = rgba.data() + 4 * i;
        for (int c = 0; c < 3; ++c) q[c] = a > 0.004f ? std::uint8_t(std::clamp(int(std::lround(float(b[c]) / a * gain)), 0, 255)) : 0;
        q[3] = std::uint8_t(std::lround(a * 255.0f));
    }
}

bool hud_thumbnail_name(const std::string& n) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    return (n.size() == 8 || n.size() == 9) && n.compare(4, 3, "CAR") == 0 && digit(n[7]) && (n.size() == 8 || digit(n[8])) && n[7] != '0' &&
           std::all_of(n.begin(), n.begin() + 4, [](char c) { return c >= 'A' && c <= 'Z'; });
}

HostRaceTime host_race_time_decode(const Image& im) {   // todrace
    std::uint8_t head[16];
    HostRaceTime r;
    if (!im.read(kHostRaceTimeBase, head, 16) || rd32(head) != 0x31445448U) return r;   // 'HTD1'
    r.race = std::uint8_t(std::min<std::uint32_t>(rd32(head + 8) & 0xFFU, 4U));   // (3 rain, 4 night rain)
    r.game_options = std::uint8_t(rd32(head + 8) >> 9 & 3U);    // the race's GAMEPLAY options
    r.label_choice = std::uint8_t(std::min<std::uint32_t>(rd32(head + 12) & 0xFFU, 2U));
    r.label_opacity = std::uint8_t(rd32(head + 12) >> 8 & 0xFFU);
    r.options = (rd32(head + 12) >> 16) | (rd32(head + 8) >> 16) << 16;   // raceopts (bits 16..31 in the race word)
    if (std::uint8_t hi[4]; im.read(kHostRaceTimeBase + 16, hi, 4)) r.options |= std::uint64_t(rd32(hi)) << 32;
    return r;
}

HostGear host_gear_decode(const Image& im) {   // gearbox
    std::uint8_t head[48];
    HostGear r;
    if (!im.read(kHostGearBase, head, 48) || rd32(head) != 0x31424748U) return r;   // 'HGB1'
    const std::int32_t g = std::int32_t(rd32(head + 8));
    r.gear = g < -2 || g > 9 ? -2 : g;
    r.c30 = rd32(head + 16), r.c40 = rd32(head + 20), r.c50 = rd32(head + 24), r.c60 = rd32(head + 28);
    return r;
}

HostElimTimer host_elim_timer_decode(const Image& im) {
    std::uint8_t head[48];
    HostElimTimer r;
    if (!im.read(kHostElimTimerBase, head, 48) || rd32(head) != 0x314C4548U) return r;   // 'HEL1'
    const std::uint32_t s = rd32(head + 8);
    r.seconds = s > 600U ? -1 : int(s);
    r.c30 = rd32(head + 16), r.c40 = rd32(head + 20), r.c50 = rd32(head + 24), r.c60 = rd32(head + 28);
    for (int i = 0; i < 4; ++i) r.gold[i] = rd32(head + 32 + 4 * i);
    return r;
}

HostPaintSel host_paint_sel_decode(const Image& im) {   // paintsel
    std::uint8_t head[16];
    HostPaintSel r;
    if (!im.read(kHostPaintSelBase, head, 16) || rd32(head) != 0x31535048U) return r;   // 'HPS1'
    r.opacity = std::uint8_t(std::min<std::uint32_t>(rd32(head + 8), 255U));
    r.player = std::uint8_t(std::min<std::uint32_t>(rd32(head + 12), 1U));
    return r;
}

std::shared_ptr<const HostCarousel> host_carousel_decode(const Image& im, std::shared_ptr<const HostCarousel> prev) {
    std::uint8_t head[16];
    if (!im.read(kHostCarouselBase, head, 16) || rd32(head) != 0x314D4348U) return prev;   // 'HCM1'
    const std::uint32_t serial = rd32(head + 4), count = std::min<std::uint32_t>(rd32(head + 8), 4U);
    if (prev && prev->serial == serial) return prev;
    auto c = std::make_shared<HostCarousel>();
    c->serial = serial;
    for (std::uint32_t k = 0; k < count; ++k) {
        std::uint8_t e[32];
        if (!im.read(kHostCarouselBase + 16U + 32U * k, e, 32)) break;
        HostCarouselSlot s;
        s.raster = rd32(e);
        s.cls = e[4];
        s.index = e[5];
        s.paint = e[6];
        s.paintable = (e[7] & 1) != 0;
        for (int i = 8; i < 27 && e[i]; ++i) s.model += char(e[i]);
        s.slot = int(rd32(e + 28));
        c->slots.push_back(std::move(s));
    }
    return c;
}

std::uint8_t host_replay_decode(const Image& im) {   // replayview
    std::uint8_t head[16];
    if (!im.read(kHostReplayBase, head, 16) || rd32(head) != 0x31565248U) return 0;   // 'HRV1'
    return std::uint8_t(std::min<std::uint32_t>(rd32(head + 8), 2U));
}

bool host_hold_decode(const Image& im) {
    std::uint8_t head[16];
    return im.read(kHostHoldBase, head, 16) && rd32(head) == 0x31444848U && rd32(head + 8) != 0;   // 'HHD1'
}

std::shared_ptr<const b3live::MenuRecord> host_menu_decode(const Image& im, std::shared_ptr<const b3live::MenuRecord> prev) {
    std::uint8_t head[16];
    if (!im.read(b3live::kHostMenuBase, head, 16) || rd32(head) != b3live::kMenuMagic) return prev;
    if (prev && prev->serial == rd32(head + 4)) return prev;
    const std::uint32_t n = std::min<std::uint32_t>(rd32(head + 12), b3live::kMenuSelects);
    std::vector<std::uint8_t> b(16 + std::size_t(n) * (4 + b3live::kMenuRows) * 4);
    if (!im.read(b3live::kHostMenuBase, b.data(), b.size())) return prev;
    auto r = std::make_shared<b3live::MenuRecord>();
    if (!b3live::menu_record_parse(b.data(), b.size(), *r)) return prev;
    return r;
}

std::shared_ptr<const HostFonts> host_fonts_decode(const Image& im, std::shared_ptr<const HostFonts> prev) {
    std::uint8_t head[16];
    if (!im.read(kHostFontBase, head, 16) || rd32(head) != 0x314E4648U) return prev;   // 'HFN1'
    const std::uint32_t serial = rd32(head + 4), n = rd32(head + 8), nf = rd32(head + 12);
    if (prev && prev->serial == serial) return prev;
    if (n > kHostFontMax - 16 || nf > 8) return prev;
    std::vector<std::uint8_t> b(n);
    if (n && !im.read(kHostFontBase + 16, b.data(), n)) return prev;
    auto f = std::make_shared<HostFonts>();
    f->serial = serial;
    std::size_t at = 0;
    const auto f32 = [&](std::size_t k) { float x; std::memcpy(&x, b.data() + k, 4); return x; };
    for (std::uint32_t k = 0; k < nf; ++k) {
        if (at + 20 > b.size()) return prev;
        HostFont font;
        font.raster = rd32(b.data() + at);
        font.scale_x = f32(at + 4);
        font.scale_y = f32(at + 8);
        font.baseline = f32(at + 12);
        const std::uint32_t ng = rd32(b.data() + at + 16);
        at += 20;
        if (ng > 4096 || at + std::size_t(ng) * 32 > b.size()) return prev;
        for (std::uint32_t g = 0; g < ng; ++g, at += 32) {
            HostFontGlyph gl;
            gl.u = f32(at); gl.v = f32(at + 4); gl.w = f32(at + 8); gl.h = f32(at + 12);
            gl.ox = f32(at + 16); gl.oy = f32(at + 20); gl.advance = f32(at + 24);
            gl.code = std::uint16_t(b[at + 28] | b[at + 29] << 8);
            font.glyphs.push_back(gl);
        }
        font.index_glyphs();   // SET-30 F4 (used only with B3NATIVE_PCPAGE_GLYPHMAP)
        f->fonts.push_back(std::move(font));
    }
    return f;
}

namespace {
int glyphmap_mode() {   // SET-30 F4 (hud.h HostFont::lookup)
    static const int v = [] { const char* e = std::getenv("B3NATIVE_PCPAGE_GLYPHMAP"); return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0; }();
    return v;
}
std::atomic<std::uint64_t> g_glyph_looks{0}, g_glyph_differ{0};
}  // namespace

void host_font_find_check(std::uint64_t* looks, std::uint64_t* differ) {
    if (looks) *looks = g_glyph_looks.load(std::memory_order_relaxed);
    if (differ) *differ = g_glyph_differ.load(std::memory_order_relaxed);
}

void HostFont::index_glyphs() {
    lut.assign(256, 0xFFFFu);
    wide.clear();
    if (glyphs.size() >= 0xFFFFu) { lut.clear(); return; }   // (the decode allows 4096)
    for (std::size_t i = 0; i < glyphs.size(); ++i) {
        const std::uint16_t c = glyphs[i].code;
        if (c < 256) {
            if (lut[c] == 0xFFFFu) lut[c] = std::uint16_t(i);   // the first glyph of a code, as the linear search
        } else {
            wide.push_back(std::uint32_t(c) << 16 | std::uint32_t(i));
        }
    }
    std::sort(wide.begin(), wide.end());   // by code, then index: the first of a code first
}

int HostFont::lookup(std::uint16_t c) const {
    const auto linear = [&]() {
        for (std::size_t i = 0; i < glyphs.size(); ++i)
            if (glyphs[i].code == c) return int(i);
        return -1;
    };
    const int gm = glyphmap_mode();
    if (gm == 0 || lut.size() != 256) return linear();
    int i = -1;
    if (c < 256) {
        i = lut[c] == 0xFFFFu ? -1 : int(lut[c]);
    } else {
        const auto it = std::lower_bound(wide.begin(), wide.end(), std::uint32_t(c) << 16);
        if (it != wide.end() && (*it >> 16) == c) i = int(*it & 0xFFFFu);
    }
    if (gm == 2) {
        g_glyph_looks.fetch_add(1, std::memory_order_relaxed);
        if (linear() != i) g_glyph_differ.fetch_add(1, std::memory_order_relaxed);
    }
    return i;
}

const HostFontGlyph* HostFont::find(std::uint16_t c) const {
    if (glyphs.empty()) return nullptr;
    const int i = lookup(c);
    if (i >= 0) return &glyphs[std::size_t(i)];
    return &glyphs.back();   // [C] the game's lookup stops at the last glyph
}

float HostFont::width(std::u16string_view text, float size) const {
    if (text.empty()) return 0.0f;
    const HostFontGlyph* g = find(text[0]);
    float w = -g->ox;
    for (std::size_t k = 1; k < text.size(); ++k) {
        w += g->advance;
        g = find(text[k]);
    }
    w += g->ox + g->w;
    return w * scale_x * size;
}

bool hud_ticker_layout(const HudObject& o, const HostFont& f, float nu, float nv, float ext, const std::uint8_t rgba[4], std::uint32_t z,
                       std::vector<HudVertex>& out) {
    if (o.ticker_font == 0 || o.ticker_text.empty() || f.glyphs.empty()) return false;
    const float scale[2] = {o.ticker_recip[0] * o.size[0], o.ticker_recip[1] * o.size[1]};
    if (!(scale[0] > 0.0f) || !(scale[1] > 0.0f)) return false;
    const float left = o.pos[0] - ext, top = o.pos[1], end = o.pos[0] + o.size[0] + ext, bottom = o.pos[1] + o.size[1];
    const float strip = 608.0f + 2.0f * ext / scale[0];   // [C] 608: the game's scroll span (its strip at scale 1)
    float offset = 100.0f * o.ticker_scroll - strip;
    if (offset > strip && o.ticker_extent > 0.0f) offset = offset - o.ticker_extent * float(int(offset / o.ticker_extent));
    offset *= scale[0];
    float cx = left - offset;
    const float size[2] = {f.scale_x * scale[0] * 28.0f, f.scale_y * scale[1] * 28.0f}, slant = 0.36f * scale[0];
    const std::u16string& text = o.ticker_text;
    std::size_t at = 0;
    // GS 12.4: the 2D vertices the GS gets are on a 1/16 grid (truncated, as Gt2d's ftoi4)
    const auto q = [](float x) { return std::floor(x * 16.0f) / 16.0f; };
    struct V { float x, y, u, v; };
    std::vector<V> strip_v;
    // one batch (_BuildBatchData): a word's glyphs as a strip; the cursor and the text move on
    const auto build = [&]() {
        strip_v.clear();
        const HostFontGlyph* g = f.find(text[at]);
        std::size_t s = at;
        for (;;) {
            if (g->u >= 0.0f) {
                if (strip_v.size() + 5 >= 0x1FD) break;
                const float x3 = cx + g->ox * size[0], y3 = top + g->oy * size[1];
                const float x2 = x3 + size[0] * g->w, y2 = y3 + size[1] * g->h;
                V v1{x3, y2, g->u, g->v + g->h}, v2{x2, y2, g->u + g->w, g->v + g->h}, v3{x3, y3, g->u, g->v}, v4{x2, y3, g->u + g->w, g->v};
                for (V* v : {&v1, &v2, &v3, &v4}) v->x += slant * (bottom - v->y);
                strip_v.insert(strip_v.end(), {v1, v1, v2, v3, v4});
            }
            cx += g->advance * size[0];
            if (++s >= text.size()) break;
            if (g->u < 0.0f) break;
            strip_v.push_back(strip_v.empty() ? V{} : strip_v.back());
            g = f.find(text[s]);
        }
        if (s >= text.size()) { at = 0; cx += o.ticker_gap * scale[0]; }
        else at = s;
    };
    int guard = 0;
    do {
        do build(); while (!(cx > left) && ++guard < 100000);
        // the join vertex before a glyph that never came (the batch ended on a space) closes nothing: drawn as the GS
        // would, a strip of what was built
        if (strip_v.size() >= 3) {
            for (std::size_t k = 2; k < strip_v.size(); ++k)
                for (const V* v : {&strip_v[k - 2], &strip_v[k - 1], &strip_v[k]}) {
                    HudVertex h;
                    h.x = q(v->x);
                    h.y = q(v->y);
                    h.u = v->u * nu;
                    h.v = v->v * nv;
                    std::memcpy(h.rgba, rgba, 4);
                    h.z = z;
                    out.push_back(h);
                }
        }
    } while (cx <= end && ++guard < 100000);
    return true;
}

std::shared_ptr<const HostSettings> host_settings_decode(const Image& im, std::shared_ptr<const HostSettings> prev) {
    std::uint8_t head[16];
    if (!im.read(kHostSetBase, head, 16) || rd32(head) != 0x54455348U) return prev;   // 'HSET'
    const std::uint32_t serial = rd32(head + 4), n = rd32(head + 8);
    if (prev && prev->serial == serial) return prev;
    if (n > kHostSetMax - 16) return prev;
    auto s = std::make_shared<HostSettings>();
    s->serial = serial;
    s->text.resize(n);
    if (n && !im.read(kHostSetBase + 16, reinterpret_cast<std::uint8_t*>(s->text.data()), n)) return prev;
    return s;
}

bool read_png_rgba(const std::string& path, int& w, int& h, std::vector<std::uint8_t>& rgba) {
    std::ifstream f(b3io::u8path(path), std::ios::binary);
    if (!f && path.size() > 2 && path[1] == ':') {   // C:\x\y -> /mnt/c/x/y
        std::string q = "/mnt/" + std::string(1, char(std::tolower(static_cast<unsigned char>(path[0])))) + path.substr(2);
        for (char& ch : q) if (ch == '\\') ch = '/';
        f.open(b3io::u8path(q), std::ios::binary);
    }
    if (!f) return false;
    const std::vector<std::uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    static const std::uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (d.size() < 33 || std::memcmp(d.data(), sig, 8) != 0) return false;
    const auto be = [&](std::size_t k) { return std::uint32_t(d[k]) << 24 | std::uint32_t(d[k + 1]) << 16 | std::uint32_t(d[k + 2]) << 8 | d[k + 3]; };
    int depth = 0, ctype = 0, inter = 0;
    std::vector<std::uint8_t> z;
    for (std::size_t at = 8; at + 12 <= d.size();) {
        const std::uint32_t n = be(at);
        if (at + 12 + std::size_t(n) > d.size()) return false;
        const std::uint8_t* t = d.data() + at + 4;
        if (!std::memcmp(t, "IHDR", 4) && n >= 13) {
            w = int(be(at + 8)); h = int(be(at + 12));
            depth = d[at + 16]; ctype = d[at + 17]; inter = d[at + 20];
        } else if (!std::memcmp(t, "IDAT", 4)) {
            z.insert(z.end(), t + 4, t + 4 + n);
        } else if (!std::memcmp(t, "IEND", 4)) break;
        at += 12 + n;
    }
    const int ch = ctype == 6 ? 4 : ctype == 2 ? 3 : ctype == 4 ? 2 : ctype == 0 ? 1 : 0;
    if (depth != 8 || ch == 0 || inter != 0 || w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;
    const std::size_t stride = std::size_t(w) * ch;
    std::vector<std::uint8_t> raw((stride + 1) * std::size_t(h));
    uLongf rl = uLongf(raw.size());
    if (uncompress(raw.data(), &rl, z.data(), uLong(z.size())) != Z_OK || rl != raw.size()) return false;
    std::vector<std::uint8_t> img(stride * std::size_t(h));
    for (int y = 0; y < h; ++y) {
        const std::uint8_t ft = raw[std::size_t(y) * (stride + 1)];
        const std::uint8_t* src = raw.data() + std::size_t(y) * (stride + 1) + 1;
        std::uint8_t* row = img.data() + std::size_t(y) * stride;
        const std::uint8_t* up = y > 0 ? row - stride : nullptr;
        for (std::size_t x = 0; x < stride; ++x) {
            const int a = x >= std::size_t(ch) ? row[x - ch] : 0, b = up ? up[x] : 0, c = up && x >= std::size_t(ch) ? up[x - ch] : 0;
            int pr = a;
            if (ft == 4) { const int pp = a + b - c, pa = std::abs(pp - a), pb = std::abs(pp - b), pc = std::abs(pp - c); pr = pa <= pb && pa <= pc ? a : pb <= pc ? b : c; }
            const int add = ft == 0 ? 0 : ft == 1 ? a : ft == 2 ? b : ft == 3 ? (a + b) / 2 : ft == 4 ? pr : -1;
            if (add < 0) return false;
            row[x] = std::uint8_t(src[x] + add);
        }
    }
    rgba.resize(std::size_t(w) * std::size_t(h) * 4);
    for (std::size_t i = 0; i < std::size_t(w) * std::size_t(h); ++i) {
        const std::uint8_t* s = img.data() + i * ch;
        std::uint8_t* o = rgba.data() + i * 4;
        if (ch >= 3) { o[0] = s[0]; o[1] = s[1]; o[2] = s[2]; } else o[0] = o[1] = o[2] = s[0];
        o[3] = ch == 4 ? s[3] : ch == 2 ? s[1] : 255;
    }
    return true;
}

}  // namespace b3replay
