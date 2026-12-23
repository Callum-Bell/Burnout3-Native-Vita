// HUD / 2D capture for the native renderer (docs/native-renderer.md), backend-independent since pic1
// (include/b3gameview/gameview.h)
// 0x217850-0x21A4F0), which append GS register writes (GIF PACKED A+D for state, REGLIST primitives with XYZ in GS 12.4
// after adding _gGsOffsetXYXY) to a 512-quadword buffer and copy it into RenderWare's DMA stream in _Dispatch 0x21A4F0
// [C asm; only these functions reference _gpu64Current (decomp asm scan)].
//   Begin 0x21A0F0        a new 2D pass; the first observation after it records Gt2d's state copies
//                         0x67CF80 (5 qw), _gGsOffsetXYXY 0x67CD90, the gp block 0x4E28D8..0x4E2910 (current pointer,
//                         prim type, RGBAQ, texture, palette, Z values, GS offsets) and skyTextureRaster 0x4E2860
//   SetTexture 0x219A20   (CGtTexture* a0, palette a1): recorded when it changes the texture or the palette
//                         0x219A48, 0x219B30, 0x219B74]. The reader pairs the buffer's TEX0 writes with these in order
// Hook mechanism: the adapter observes these entries without changing what runs (native: b3host's watch hook, called at
// a watched function's entry, then the function runs as always).
//   Resume 0x219CA0       state re-emitted into the buffer by the function itself
//   Suspend 0x219D50, End 0x219F20   markers (both restore RenderWare's state and flush)
//   _Dispatch 0x21A4F0    the batch: (_gpu64Current + 8 - buffer) / 16 quadwords from *_gau128Buffer 0x4E1950 [C asm]
#include "b3gameview/gameview.h"
#include "b3host/movie_lazy.h"       // B3NATIVE_MOVIE_LAZYGUEST (the slot flushed before its bytes are read)
#include "b3host/movie_pictures.h"   // the platform's movie pictures, by reference
#include "b3host/movie_serial.h"     // a picture by serial is not grabbed
#include "b3live/clock.h"            // the grabs' time
#include "b3live/hud_prewarm.h"      // the keys file's rasters grabbed ahead of their first use

#include <atomic>
#include <memory>
#include <algorithm>
#include <iterator>
#include <map>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace {

constexpr std::uint32_t kBegin = 0x0021A0F0U, kSetTexture = 0x00219A20U, kResume = 0x00219CA0U, kSuspend = 0x00219D50U,
                        kEnd = 0x00219F20U, kDispatch = 0x0021A4F0U;
constexpr std::uint32_t kBufferPtr = 0x004E1950U;    // _gau128Buffer (pointer to the 512-qw buffer)
constexpr std::uint32_t kGpBlock = 0x004E28D8U;      // _gpu64Current .. _gnGSOffY (0x38 bytes)
constexpr std::uint32_t kCurrent = 0x004E28D8U, kCurTexture = 0x004E28F0U, kCurPalette = 0x004E28F4U;
constexpr std::uint32_t kSkyTexture = 0x004E2860U;   // skyTextureRaster (gp 0x4E8670 - 0x5E10)
constexpr std::uint32_t kStateCopies = 0x0067CF80U;  // _gu128Alpha_1, Tex1_1, Clamp_1, Scissor_1, Frame_1
constexpr std::uint32_t kGsOffset = 0x0067CD90U;     // _gGsOffsetXYXY
constexpr std::uint32_t kHudBase = 0x40000000U, kHudMax = 0x00100000U;   // host-only region, 1 MB
constexpr std::uint32_t kSlotBase = 0x40100000U, kSlotSize = 0x2000U, kSlots = 1024U;   // batch slots (512 qw each)

enum Kind : std::uint32_t { kEvBegin = 1, kEvState = 2, kEvTexture = 3, kEvResume = 4, kEvSuspend = 5, kEvEnd = 6, kEvBatch = 7,
                            kEvBatchRef = 8, kEvScene = 9, kEvObject = 10, kEvMarker = 11, kEvVideo = 12, kEvFeCar = 13,
                            kEvGlobe = 14, kEvTicker = 15, kEvGauge = 16, kEvBlur2d = 17 };

// The front end's 3D. CB3FrontEnd::Render 0x1312D0 (E map [high]) calls CB3World::RenderFrontEnd 0x275EF0 (E map
// [high]; $a0 gWorld, $a1 the car index) on the car pages, before the menu pages' 2D
// 0x19EA70) [L]: the scene capture's camera already. Recorded at the entry: a FECAR event {index, car, viewport 1's
// RwCamera}; at the next poll the car is grabbed as a race car (b3scene_grab_vehicle + [0x18E0, 0x19A0)).
constexpr std::uint32_t kRenderFrontEnd = 0x00275EF0U;
// tools/native/car_viewer.h: the retail CAR VIEWER draws the player's race car (*kWorldCars, set up for it) outside
// RenderFrontEnd (its Render 0x24D520 is reached through dispatch only at its first frame, so it is not watched).
constexpr std::uint32_t kViewerIndex = 0x100U;
constexpr std::uint32_t kWorldCars = 0x00522660U + 0x12AD28U;
// the car select page (tools/native/car_select.h kCarSelectPage: its player at +0x18) and the menus' current page word
// (tools/native/fast_load.h kMenuCurrentPage)
constexpr std::uint32_t kCarSelectPage = 0x01E94EF0U, kMenuCurrentPage = 0x01E90430U;
// The World Tour globe: CB3Globe2dObject::_Render 0x3B2EE0 (an object callback, hooked below) draws through B3Im3d's
// own VIF packets between Gt2d Suspend / Resume, so its triangles never reach Gt2d's buffer [L draft].
constexpr std::uint32_t kGlobeRender = 0x003B2EE0U;
constexpr std::uint32_t kGlobeTextures[5] = {0x01EA4608U, 0x01EA460CU, 0x01EA4618U, 0x01EA4614U, 0x01EA461CU};
constexpr std::uint32_t kGlobeSpherePos = 0x004CA140U, kViewport0 = 0x00665EC0U + 0x310U;

// Movies (docs/native-renderer.md): CGt2dObjectVideoImage::_Render 0x326960 (one of the object callbacks below) draws
// the decoder's current picture as 64 x 64 tiles: per tile Suspend, CGtVideoImage::SetTileTexture
// 0x325BD0 (an IMAGE transfer of four 16 x 64 strips straight from RAM into VRAM, in RenderWare's own packet, not
// Gt2d's buffer: so the tiles reach the reader without a texture), Resume, RenderSpritesTex [L draft
// src/nonmatching/_Render__21CGt2dObjectVideoImage...; SetTileTexture's arithmetic C from its near-miss draft].
constexpr std::uint32_t kVideoRender = 0x00326960U;
constexpr std::uint32_t kMovieBase = 0x40A00000U, kMovieSlot = 0x00140000U, kMovieSlots = 4U;   // 4 x 1.25 MB (640 x 480 x 4 fits)

// FX-1: the World Tour map's zoom blur. CB3RadialBlur2dObject::_Render 0x3D2FD0 (an object callback, hooked below):
// Suspend, the open viewport's CB3RadialBlur params from its object space (centre kRadialBlurCenter 0x4CA678, mask
// extent = the space's top left, zoom = its size, colour = colour.x, amount = colour.y, +0x30 = 1), CB3RadialBlur::Render
// 0x2FA9A0 over the frame drawn so far (GS-direct), Resume [L draft src/nonmatching/_Render__21CB3RadialBlur2dObject...].
// CB3SatNavComponent::UpdateCustomLeadIn asks amount 0.7 while the region zooms in. Recorded: {object, space (8 words),
// kRadialBlurCenter (2), D_00665F2A (Render returns while it is 0), the data block (6)}; the reader places it at the next
// Resume.
constexpr std::uint32_t kRadialBlur2dRender = 0x003D2FD0U, kRadialBlurCenter = 0x004CA678U, kRadialBlurOn = 0x00665F2AU;

// The front end's ticker (menu-font): CB3ScrollingText2dObject::_Render 0x31C990 (an object callback, hooked below)
// lays its text out itself, word by word, only over its clip region (16..623 on a 4:3 screen)
constexpr std::uint32_t kScrollingTextRender = 0x0031C990U;
constexpr std::uint32_t kHelpBarRecipSize = 0x004C51F0U, kTickerFont = 0x00665ED0U;

// World-anchored HUD markers (docs/native-renderer.md): CB3RacePosition::DrawPositionMarker 0x1531C0 [C name, decomp
// tables] draws the marker over another car
constexpr std::uint32_t kDrawPositionMarker = 0x001531C0U;
constexpr std::uint32_t kActiveViewport = 0x00666270U;   // D_00666270: CGtViewport* [L drafts]

// Component identity. CGt2dScene::Render 0x1D75C0 walks its layers ({flags, ?, object list, clip frame}, 16 bytes at
// +0x2C, count +0x30) and calls each object's render callback (object +0x44) with (object space, object + 0x28)
constexpr std::uint32_t kHudManagerRender = 0x001A0790U;
constexpr std::uint32_t kHudManager = 0x0066A3D0U;   // gHUDManager [L E map, medium]
constexpr std::uint32_t kAlignTable = 0x004B7650U;   // D_004B7650: 9 x CGtV2d, filled at run time (zero in the ELF [C])
// Every symbol with the object render callback's signature (const CGt2dObject::CGt2dObjectSpace&, const void*) in the
// decomp's name tables
constexpr std::uint32_t kObjectRender[] = {
    0x001A5740U, 0x001A6290U, 0x001D5EA0U, 0x001D5FB0U, 0x001D6170U, 0x001D63F0U, 0x001D65A0U, 0x001D66A0U, 0x001D6E80U,
    0x001D7100U, 0x0031A300U, 0x0031B130U, 0x0031C990U, 0x00326960U, 0x0033C990U, 0x0033CCD0U,
    0x0033CE80U, 0x0033CF80U, 0x0033ED30U, 0x00352AB0U, 0x00371BE0U, 0x003720F0U, 0x003B2EE0U, 0x003D2FD0U, 0x003D5D00U,
    0x0041E120U, 0x00380250U, 0x003A2850U, 0x003CED40U, 0x003CF300U, 0x003CFE40U, 0x003D6050U, 0x003D7B40U,
    // unnamed in every table, found as HUD scene objects' callbacks by this hook's own check (race2 / roadrage1 runs
    // hud2b) [C]: func_00381030, func_00381AB0, func_003D62A0, func_003D6C30, func_003D76C0, func_003CD920
    0x00381030U, 0x00381AB0U, 0x003D62A0U, 0x003D6C30U, 0x003D76C0U, 0x003CD920U};
bool object_render(std::uint32_t pc) { return std::find(std::begin(kObjectRender), std::end(kObjectRender), pc) != std::end(kObjectRender); }

bool env_off(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && std::strcmp(v, "0") == 0;
}
bool env_set(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != 0;
}

struct Hud {
    bool on = false;
    std::vector<std::uint8_t> pending;      // this frame's events
    std::vector<std::uint8_t> published;    // header + events as last published
    std::set<std::uint32_t> textures;       // rasters this frame referenced
    bool want_state = false;
    std::uint32_t last_cur = 0;             // _gpu64Current at the last observation
    std::uint32_t seen_pc = 0, seen_cur = 0, seen_a0 = 0, seen_a1 = 0, seen_a3 = 0, seen_t0 = 0;   // the last observation
    std::uint64_t frames = 0, events = 0, batches = 0, batch_bytes = 0, missed = 0, truncated = 0, max_bytes = 0;
    std::uint64_t scenes = 0, hud_scenes = 0, objects = 0, unhooked_objects = 0, unseen_objects = 0, markers = 0;
    std::set<std::uint32_t> expected;       // this scene's objects with hooked callbacks, not seen yet
    std::set<std::uint32_t> unhooked_fns;   // named once in the log
    // movie pictures copied this frame (picture address -> host slot), published at the next poll
    std::uint32_t movie_every = 0;          // B3PORT_SCENE_MOVIE: 0 off, N: grab on every Nth poll
    std::uint64_t polls = 0, videos = 0, movie_grabs = 0;
    std::vector<std::uint32_t> movie_src;   // per host slot: the picture address (this frame)
    std::vector<std::vector<std::uint8_t>> movie;   // per host slot: its bytes
    // B3PORT_SCENE_MOVIE_REF, default 1; 0: the copies above: per host slot the picture's copy in a buffer handed to
    // the capture by reference (b3scene_grab_host_ref) and never written again while the capture holds it
    int movie_ref = -1;   // (-1: not read yet)
    std::vector<std::shared_ptr<std::vector<std::uint8_t>>> movie_buf;    // per host slot (this frame)
    std::vector<std::shared_ptr<std::vector<std::uint8_t>>> movie_pool;
    std::uint64_t movie_pool_new = 0;
    // B3PORT_SCENE_MOVIE_DIRECT, default 1: per host slot the platform's own buffer of the picture's bytes
    // (b3host/movie_pictures.h: the decode-ahead worker's strips, copied into guest RAM by sceMpegGetPicture)
    std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> movie_direct;
    std::uint64_t movie_direct_n = 0, movie_direct_copied = 0, movie_direct_bad = 0;
    int movie_direct_check = -1;
    // b3host/movie_serial.h, B3PORT_SCENE_MOVIE_SERIAL: per host slot, a grab wanted this frame (an observation of it
    // not handed by serial); a slot only handed by serial is not grabbed
    std::vector<char> movie_grab;
    std::uint64_t movie_serial_only = 0, movie_serial_grab = 0;
    std::vector<std::uint32_t> fe_cars;     // cars RenderFrontEnd drew this frame (grabbed at the next poll)
    std::uint64_t fe_car_calls = 0, globes = 0;
    // MENU-30 full speed P4.1 (B3PORT_SCENE_HUD_TRIM, below hud_trim): the trimmed observer's counts and the check's
    // buffers (kept: no allocation a batch once they have grown)
    std::uint64_t trim_batches = 0, trim_fallback = 0, trim_reads = 0, trim_compared = 0, trim_differ = 0;
    std::vector<std::uint8_t> trim_check, trim_payload, trim_words;
};
Hud& hud() { static Hud& h = *new Hud; return h; }   // never destroyed (read at exit, b3hud_report)

// the readable end: main RAM's (0x02000000), or the backend's RAM view's when it reaches further.
std::uint32_t g_ram_end = 0x02000000U;
bool ram(std::uint32_t a, std::uint32_t n) { return a >= 0x00100000U && a < g_ram_end && n <= g_ram_end - a; }
void ram_bound(const b3gv::Memory& m) { g_ram_end = m.ram != nullptr && m.ram_size > 0x02000000U ? m.ram_size : 0x02000000U; }
// The Gt2d buffer is in the scratchpad (*0x4E1950 = 0x70002000 in races [C capture]); read as plain memory (no device
// state).
bool spr(std::uint32_t a, std::uint32_t n) { return a >= 0x70000000U && a < 0x70004000U && n <= 0x70004000U - a; }

void put(std::vector<std::uint8_t>& b, std::uint32_t v) {
    const std::size_t n = b.size();
    b.resize(n + 4);
    std::memcpy(b.data() + n, &v, 4);
}
// MENU-30 full speed P4.1: B3PORT_SCENE_HUD_TRIM. =1 the observer's copies trimmed: an event is appended with one
// resize and memcpys (not two put()s, an insert and a padding loop)
int hud_trim() {
    static const int v = [] {
        const char* e = std::getenv("B3PORT_SCENE_HUD_TRIM");
        const int t = e != nullptr && *e ? std::atoi(e) : 0;
        const int r = t == 1 || t == 2 ? t : 0;
        if (r != 0) {
            std::printf("[B3HUD] MENU-30 P4.1 observer trim on (B3PORT_SCENE_HUD_TRIM %d): batches by one host-pointer memcpy%s\n", r,
                        r == 2 ? ", each event compared with the original's bytes" : "");
            std::fflush(stdout);
        }
        return r;
    }();
    return v;
}
// the host's bytes of [a, a + n) when Memory::u32 would read every word of it from that same pointer, else null
const std::uint8_t* host_bytes(const b3gv::Memory& m, std::uint32_t a, std::uint32_t n) {
    if ((n & 3U) != 0) return nullptr;
    if (m.in_ram(a, n)) return m.ram + a;
    if (m.ram != nullptr && a < m.ram_size) return nullptr;
    if (m.in_spr(a, n)) return m.spr + (a - b3gv::kSprBase);
    return nullptr;
}
void event_orig(std::vector<std::uint8_t>& out, std::uint32_t kind, const std::uint8_t* p, std::uint32_t n) {
    put(out, kind);
    put(out, n);
    out.insert(out.end(), p, p + n);
    while (out.size() & 3U) out.push_back(0);
}
// P4.1 =2: the bytes appended at `at` against trim_check (the original way's)
void trim_compare(Hud& h, std::size_t at, const char* what) {
    ++h.trim_compared;
    const std::size_t got = h.pending.size() - at;
    if (got == h.trim_check.size() && (got == 0 || std::memcmp(h.pending.data() + at, h.trim_check.data(), got) == 0)) return;
    if (h.trim_differ++ < 10) {
        std::uint32_t kind = 0;
        if (got >= 4) std::memcpy(&kind, h.pending.data() + at, 4);
        std::printf("[B3HUD] MENU-30 P4.1 HUD_TRIM check: %s event kind %u at frame %llu differs (%llu bytes trimmed, %llu the original's)\n",
                    what, kind, static_cast<unsigned long long>(h.frames), static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(h.trim_check.size()));
        std::fflush(stdout);
    }
}
void event(Hud& h, std::uint32_t kind, const std::uint8_t* p, std::uint32_t n) {
    ++h.events;
    const int trim = hud_trim();
    if (trim == 0) { event_orig(h.pending, kind, p, n); return; }
    const std::size_t at = h.pending.size(), padded = (std::size_t(n) + 3U) & ~std::size_t(3);
    h.pending.resize(at + 8 + padded);   // (zero-filled: the padding; pending stays a multiple of 4)
    std::uint8_t* d = h.pending.data() + at;
    std::memcpy(d, &kind, 4);
    std::memcpy(d + 4, &n, 4);
    if (n != 0) std::memcpy(d + 8, p, n);
    if (trim == 2) {
        h.trim_check.clear();
        event_orig(h.trim_check, kind, p, n);
        trim_compare(h, at, "an");
    }
}
void trim_line(const Hud& h, const char* when) {   // P4.1: the counts (stdout)
    std::printf("[B3HUD] MENU-30 P4.1 HUD_TRIM %d %s: frame %llu, %llu events, %llu batches (%llu bytes): %llu by memcpy, %llu by the word loop; "
                "%llu reads by memcpy; check: %llu compared, %llu differ\n", hud_trim(), when, static_cast<unsigned long long>(h.frames),
                static_cast<unsigned long long>(h.events), static_cast<unsigned long long>(h.batches),
                static_cast<unsigned long long>(h.batch_bytes), static_cast<unsigned long long>(h.trim_batches),
                static_cast<unsigned long long>(h.trim_fallback), static_cast<unsigned long long>(h.trim_reads),
                static_cast<unsigned long long>(h.trim_compared), static_cast<unsigned long long>(h.trim_differ));
    std::fflush(stdout);
}
void read_bytes_orig(const b3gv::Memory& m, std::uint32_t a, std::uint32_t n, std::vector<std::uint8_t>& out) {
    out.resize(n);
    for (std::uint32_t k = 0; k < n; k += 4) {
        const std::uint32_t w = m.u32(a + k);
        std::memcpy(out.data() + k, &w, 4);
    }
}
void read_bytes(const b3gv::Memory& m, std::uint32_t a, std::uint32_t n, std::vector<std::uint8_t>& out) {
    const int trim = hud_trim();
    const std::uint8_t* src = trim != 0 ? host_bytes(m, a, n) : nullptr;
    if (src == nullptr) { read_bytes_orig(m, a, n, out); return; }
    out.assign(src, src + n);
    ++hud().trim_reads;
    if (trim == 2) {
        Hud& h = hud();
        read_bytes_orig(m, a, n, h.trim_words);
        ++h.trim_compared;
        if (h.trim_words != out && h.trim_differ++ < 10) {
            std::printf("[B3HUD] MENU-30 P4.1 HUD_TRIM check: the read of 0x%08x (%u bytes) at frame %llu differs\n", a, n,
                        static_cast<unsigned long long>(h.frames));
            std::fflush(stdout);
        }
    }
}

// src/b3replay/hudmods.h: what the renderer's RPM METER and BOOST BAR SHAKE draw from, read where the game's own HUD
// reads it, so each view's HUD gets its own player's values in step with the frame it drew.
//   {component, kind 1, the car, engine revs, rev limit, low revs, gear, manual} for a speedometer: the component's
//     +0x2C is the car whose speed it shows (CB3HUDSpeedo::Update 0x1A3B30 reads its +0xB0 [C]); its transmission is
//     at car +0x1448 (func_001C6F90 [C draft]: +0x54 the engine revs, +0x38 the rev limit (the limiter's base), +0x3C
//     the revs the meter's empty end stands for, +0x80 the gear (-1 reverse, 0 neutral), +0x70 set: no automatic
//     shifts); the revs are in tenths of the limits' unit (func_001C6F90 compares +0x54 with D_004E0D80 x the limits;
//     +0x38 is in rpm: it tests it against 6000), so the meter's fill is (10 revs - low) / (limit - low) [L, checked
//     against a race's values: 0.81 in 2nd gear at the start, 1.0 at the limiter]
//   {component, kind 2, the car's CB3Score, boosting (0 / 1)} for a boost bar: +0x68C is the CB3Score (car +0x10C0)
//     whose CB3Burn (score +0xCC) the bar shows (BarUpdate 0x1A4900: +0x100 the size, +0x104 the boost, +0x11E
//     boosting [C draft], = tools/native/tuning_console.h kBoosting)
constexpr std::uint32_t kSpeedoP1 = 0x0066AE10U, kSpeedoP2 = 0x0066BFB0U, kBoostBarP1 = 0x0066A610U, kBoostBarP2 = 0x0066B7B0U;
constexpr std::uint32_t kTransmission = 0x1448U;
void observe_gauge(Hud& h, const b3gv::Memory& m, std::uint32_t c);

// One HUD scene at CB3HUDManager::Render's entry: {scene, manager ($a0), HUD index, component count, the HUD's rect
// (+0x48, +0x50), its root frame (+0x28), the align table (18 floats)}
void observe_scene(Hud& h, const b3gv::Memory& m, std::uint32_t manager, std::uint32_t i) {
    ++h.scenes;
    const std::uint32_t hud_at = manager + 0x70U * i, scene = hud_at + 0x14U;
    std::vector<std::uint32_t> w = {scene, manager, i, 0U};
    for (std::uint32_t k = 0; k < 4; ++k) w.push_back(hud_at ? m.u32(hud_at + 0x48U + 4U * k) : 0U);
    w.push_back(hud_at ? m.u32(hud_at + 0x28U) : 0U);
    for (std::uint32_t k = 0; k < 18; ++k) w.push_back(m.u32(kAlignTable + 4U * k));
    if (hud_at) {
        ++h.hud_scenes;
        std::uint32_t c = m.u32(hud_at + 0x68U);
        for (int n = 0; n < 64 && c != 0 && ram(c, 0x20); ++n) {
            for (const std::uint32_t off : {0x0U, 0x8U, 0x14U, 0x18U}) w.push_back(m.u32(c + off));
            w.insert(w.begin() + std::ptrdiff_t(w.size() - 4), c);
            w.push_back(m.u32(c + 0x1CU) & 0xFFU);
            ++w[3];
            c = m.u32(c + 0x0CU);
        }
    }
    event(h, kEvScene, reinterpret_cast<const std::uint8_t*>(w.data()), std::uint32_t(4 * w.size()));
    for (std::uint32_t k = 0; k < w[3]; ++k) observe_gauge(h, m, w[27 + 6 * k]);   // after the scene it belongs to (27 header words)
    const std::uint32_t nl = m.u32(scene + 0x30U), layers = m.u32(scene + 0x2CU);
    for (std::uint32_t l = 0; l < nl && l < 64 && ram(layers + 16U * l, 16); ++l) {
        if (m.u32(layers + 16U * l) & 1U) continue;
        std::uint32_t o = m.u32(layers + 16U * l + 8U);
        for (int n = 0; n < 1024 && o != 0 && ram(o, 0x48); ++n, o = m.u32(o)) {
            const std::uint32_t fn = m.u32(o + 0x44U);
            if (object_render(fn)) { h.expected.insert(o); continue; }
            ++h.unhooked_objects;
            if (h.unhooked_fns.insert(fn).second) std::fprintf(stderr, "[B3HUD] unhooked object render callback 0x%08x\n", fn);
        }
    }
}

// a movie object's render ($a1 = its data): the decoder's shown slot, and the picture when movies are grabbed.
void observe_video(Hud& h, const b3gv::Memory& m, std::uint32_t data) {
    ++h.videos;
    std::uint32_t w[21] = {data - 0x28U, 0U, ~0U};
    w[16] = ~0U;
    const std::uint32_t dec = ram(data, 0x18) ? m.u32(data + 0x10U) : 0U;
    w[1] = dec;
    if (dec != 0) {   // the data: +0x00 the picture's size in tiles (CGtV2d), +0x14 the backing-sprite flag [L draft]
        w[18] = m.u32(data);
        w[19] = m.u32(data + 4U);
        w[20] = m.u32(data + 0x14U) & 0xFFU;
    }
    if (ram(dec, 0x50)) {
        const std::uint32_t idx = m.u32(dec + 0x34U);
        w[2] = idx;
        if (idx < 2) for (std::uint32_t k = 0; k < 6; ++k) w[3 + k] = m.u32(dec + 0x18U * idx + 4U * k);
        for (std::uint32_t k = 0; k < 6; ++k) w[9 + k] = m.u32(dec + 0x30U + 4U * (k == 0 ? 0U : k + 1U));   // +0x30, +0x38 .. +0x48
        const std::uint32_t pic = w[3], bytes = w[6] * w[7] * 1024U;
        w[17] = bytes;
        if (h.movie_every != 0 && h.polls % h.movie_every == 0 && idx < 2 && bytes != 0 && bytes <= kMovieSlot && ram(pic, bytes)) {
            std::uint32_t slot = 0;
            while (slot < h.movie_src.size() && h.movie_src[slot] != pic) ++slot;
            if (h.movie_ref < 0) {
                const char* e = std::getenv("B3PORT_SCENE_MOVIE_REF");
                h.movie_ref = e != nullptr && *e == '0' ? 0 : 1;
                std::printf("[B3HUD] FE-3 movie pictures to the capture %s (B3PORT_SCENE_MOVIE_REF %d)\n",
                            h.movie_ref ? "by reference: one copy a picture on the game thread" : "copied (as before)", h.movie_ref);
                std::fflush(stdout);
            }
            if (slot == h.movie_src.size() && slot < kMovieSlots) {
                h.movie_src.push_back(pic);
                if (h.movie_ref) { h.movie_buf.emplace_back(); h.movie_direct.emplace_back(); h.movie_grab.push_back(0); }
                else h.movie.emplace_back();
            }
            if (slot < h.movie_src.size()) {
                // b3host/movie_lazy.h, B3NATIVE_MOVIE_LAZYGUEST: the slot's guest bytes are read below unless the
                // platform's buffer stands for them (a direct entry, DIRECT_CHECK known off): its deferred copy first
                if (b3host::movie_guest_lazy()) {
                    b3host::MoviePictures::Entry probe;
                    const bool by_ref = h.movie_ref && b3host::movie_direct_on() && h.movie_direct_check == 0 &&
                                        b3host::movie_pictures().get_entry(pic, bytes, probe);
                    if (!by_ref) b3host::movie_guest_flush(pic, bytes, "capture");
                }
                const std::uint8_t* v = m.bytes(pic, bytes);
                // the platform's buffer of these bytes, when it has one for this address and length
                std::shared_ptr<const std::vector<std::uint8_t>> direct;
                b3host::MoviePictures::Entry entry;   // with the worker's linear image and its serial
                // B3NATIVE_MPEG_NOSTRIPS, b3host/movie_strips.h: an entry whose strips are made on first use stands for
                // the bytes too (has_direct); its strips are made only where they are read (the check, a grab)
                bool has_direct = false;
                if (h.movie_ref && b3host::movie_direct_on()) {
                    if (b3host::movie_pictures().get_entry(pic, bytes, entry)) {
                        direct = entry.buf;
                        has_direct = direct != nullptr || entry.src != nullptr;
                    }
                    if (h.movie_direct_check < 0) {
                        const char* e = std::getenv("B3PORT_SCENE_MOVIE_DIRECT_CHECK");
                        h.movie_direct_check = e != nullptr && *e && *e != '0' ? 1 : 0;
                        std::printf("[B3HUD] FE-5 movie pictures to the capture from the decoder's buffer (B3PORT_SCENE_MOVIE_DIRECT 1%s)\n",
                                    h.movie_direct_check ? ", each compared with guest RAM" : "");
                        std::fflush(stdout);
                    }
                    if (has_direct && !direct && h.movie_direct_check) direct = entry.strips();   // (the check reads them)
                    if (direct && h.movie_direct_check && (v == nullptr || std::memcmp(v, direct->data(), bytes) != 0)) {
                        if (h.movie_direct_bad++ < 10)
                            std::printf("[B3HUD] FE-5 movie direct check: picture 0x%08x (%u bytes) differs from guest RAM (copied)\n", pic, bytes);
                        direct.reset();
                        has_direct = false;
                    }
                    if (has_direct) ++h.movie_direct_n;
                    else ++h.movie_direct_copied;
                    // the worker's linear image of these bytes handed to the feed by its serial (word 15, 0 before:
                    // src/b3replay/hud.cpp kEvVideo takes it instead of untiling the image's copy)
                    if (has_direct && b3host::movie_linear_on()) w[15] = b3host::movie_pictures().hand(entry);
                    // handed by serial: the slot not grabbed (the flag in the serial word), unless the feed missed one
                    // (regrab: this picture whole)
                    if (w[15] != 0 && w[15] < b3host::kSlotNotGrabbed && b3host::movie_serial_only_on()) {
                        b3host::MovieSerialOnly& so = b3host::movie_serial_only();
                        if (!so.regrab.exchange(false, std::memory_order_acq_rel)) {
                            if (b3host::movie_linear_check_on()) so.keep_strips(w[15], direct ? direct : entry.strips());
                            w[15] |= b3host::kSlotNotGrabbed;
                        }
                    }
                    if (((h.movie_direct_n + h.movie_direct_copied) % 1800) == 0) {
                        std::printf("[B3HUD] FE-5 movie direct: %llu pictures by reference, %llu copied, %llu check differences\n",
                                    static_cast<unsigned long long>(h.movie_direct_n), static_cast<unsigned long long>(h.movie_direct_copied),
                                    static_cast<unsigned long long>(h.movie_direct_bad));
                        if (b3host::movie_serial_only_on())
                            std::printf("[B3HUD] FE-9 movie slots (B3PORT_SCENE_MOVIE_SERIAL 1): %llu grabs left out (the picture by serial), %llu grabbed; "
                                        "%llu feed misses; %llu pictures not copied to the guest (B3NATIVE_MOVIE_NOGUEST %d)\n",
                                        static_cast<unsigned long long>(h.movie_serial_only), static_cast<unsigned long long>(h.movie_serial_grab),
                                        static_cast<unsigned long long>(b3host::movie_serial_only().missed.load()),
                                        static_cast<unsigned long long>(b3host::movie_serial_only().noguest.load()), b3host::movie_noguest_on() ? 1 : 0);
                        std::fflush(stdout);
                    }
                }
                // a grabbed picture's strips made now (the feed missed one, or no serial: the slot's bytes go out)
                if (has_direct && !direct &&
                    (!(w[15] & b3host::kSlotNotGrabbed) || (h.movie_ref && slot < h.movie_grab.size() && h.movie_grab[slot])))
                    direct = entry.strips();
                if (h.movie_ref && slot < h.movie_direct.size()) h.movie_direct[slot] = direct;
                if (h.movie_ref && slot < h.movie_grab.size() && !(w[15] & b3host::kSlotNotGrabbed)) h.movie_grab[slot] = 1;
                if (has_direct) {
                    h.movie_buf[slot].reset();   // (a copy this frame made before, if any, is not handed over)
                } else if (h.movie_ref) {   // a buffer only the pool holds (none still in the capture), else a new one
                    std::shared_ptr<std::vector<std::uint8_t>>& b = h.movie_buf[slot];
                    if (!b) {   // (the same picture twice in a frame: its buffer again, not handed over yet)
                        for (const auto& c : h.movie_pool)
                            if (c.use_count() == 1) { b = c; break; }
                        if (b) std::atomic_thread_fence(std::memory_order_acquire);   // (after the worker's release of it)
                        else {
                            b = std::make_shared<std::vector<std::uint8_t>>();
                            h.movie_pool.push_back(b);
                            ++h.movie_pool_new;
                        }
                    }
                    if (v != nullptr) b->assign(v, v + bytes);
                    else b->assign(bytes, 0);
                } else if (v != nullptr) h.movie[slot].assign(v, v + bytes);
                else h.movie[slot].assign(bytes, 0);   // a backend without a view (never so far)
                w[16] = slot;
                ++h.movie_grabs;
            }
        }
    }
    event(h, kEvVideo, reinterpret_cast<const std::uint8_t*>(w), sizeof w);
}

// the port's help texts shown in place of the game's own (b3gv::set_ticker_text; guest text address -> display)
std::map<std::uint32_t, std::u16string>& ticker_texts() { static std::map<std::uint32_t, std::u16string> m; return m; }

void observe_gauge(Hud& h, const b3gv::Memory& m, std::uint32_t c) {   // hudmods (above)
    if (c == kSpeedoP1 || c == kSpeedoP2) {
        const std::uint32_t car = m.u32(c + 0x2CU), t = car + kTransmission;
        if (!ram(t, 0x84)) return;
        const std::uint32_t w[8] = {c, 1U, car, m.u32(t + 0x54U), m.u32(t + 0x38U), m.u32(t + 0x3CU), m.u32(t + 0x80U), m.u32(t + 0x70U)};
        event(h, kEvGauge, reinterpret_cast<const std::uint8_t*>(w), sizeof w);
    } else if (c == kBoostBarP1 || c == kBoostBarP2) {
        const std::uint32_t score = m.u32(c + 0x68CU);
        static const bool trace = [] { const char* e = std::getenv("B3_HUDMODS_TRACE"); return e && *e && *e != '0'; }();
        if (trace) {
            static std::uint32_t last[2] = {~0U, ~0U};
            const std::uint32_t w = ram(score, 0x120) ? m.u32(score + 0x11CU) : 0xDEADU;
            if (last[0] != score || last[1] != w)
                std::fprintf(stderr, "[B3HUD] hudmods: frame %llu boost bar %08x score %08x boosting %u\n", (unsigned long long)h.frames, c, score, (w >> 16) & 0xFFU);
            last[0] = score;
            last[1] = w;
        }
        if (!ram(score, 0x120)) return;
        const std::uint32_t w[4] = {c, 2U, score, (m.u32(score + 0x11CU) >> 16) & 0xFFU ? 1U : 0U};   // +0x11E: byte 2 of the word
        event(h, kEvGauge, reinterpret_cast<const std::uint8_t*>(w), sizeof w);
    }
}

// menu-font: the ticker's render data ($a1 = object + 0x28), for the renderer's wide layout (above,
// kScrollingTextRender)
void observe_ticker(Hud& h, const b3gv::Memory& m, std::uint32_t data) {
    if (!ram(data, 16)) return;
    const std::uint32_t text = m.u32(data) & 0x01FFFFFFU, font = m.u32(kTickerFont) & 0x01FFFFFFU;
    std::vector<std::uint32_t> w = {data - 0x28U, text, m.u32(data + 4U), m.u32(data + 8U), m.u32(data + 12U),
                                    m.u32(kHelpBarRecipSize), m.u32(kHelpBarRecipSize + 4U), ram(font, 8) ? m.u32(font + 4U) & 0x01FFFFFFU : 0U, 0U};
    std::vector<std::uint16_t> codes;
    const auto sub = ticker_texts().find(text);
    if (sub != ticker_texts().end()) {   // the port's text for the renderer (the game draws its own; view.cpp)
        codes.assign(sub->second.begin(), sub->second.begin() + std::ptrdiff_t(std::min<std::size_t>(sub->second.size(), 1024U)));
    } else {
        for (std::uint32_t k = 0; k < 1024U && ram(text + 2U * k, 2); ++k) {
            const std::uint32_t a = text + 2U * k;
            const std::uint16_t c = std::uint16_t(m.u32(a & ~3U) >> (8U * (a & 3U)));
            if (c == 0) break;
            codes.push_back(c);
        }
    }
    w[8] = std::uint32_t(codes.size()) | (sub != ticker_texts().end() ? 0x80000000U : 0U);
    if (codes.size() & 1U) codes.push_back(0);
    for (std::size_t k = 0; k < codes.size(); k += 2) w.push_back(std::uint32_t(codes[k]) | std::uint32_t(codes[k + 1]) << 16);
    event(h, kEvTicker, reinterpret_cast<const std::uint8_t*>(w.data()), std::uint32_t(4 * w.size()));
}

// the globe object's render ($a0 the object space, $a1 its data block).
void observe_globe(Hud& h, const b3gv::Memory& m, std::uint32_t space, std::uint32_t data) {
    ++h.globes;
    std::uint32_t w[1 + 6 + 8 + 4 + 5 + 16 + 4 + 2] = {data - 0x20U};
    std::uint32_t k = 1;
    for (std::uint32_t i = 0; i < 6; ++i) w[k++] = ram(data, 0x18) ? m.u32(data + 4U * i) : 0U;
    for (std::uint32_t i = 0; i < 8; ++i) w[k++] = ram(space, 0x20) ? m.u32(space + 4U * i) : 0U;
    for (std::uint32_t i = 0; i < 4; ++i) w[k++] = m.u32(kGlobeSpherePos + 4U * i);
    for (const std::uint32_t t : kGlobeTextures) {
        const std::uint32_t r = m.u32(t);
        w[k++] = r;
        if (ram(r, 0xC8)) h.textures.insert(r);
    }
    for (std::uint32_t i = 0; i < 16; ++i) w[k++] = m.u32(kViewport0 + 4U * i);
    for (std::uint32_t i = 0; i < 4; ++i) w[k++] = m.u32(kViewport0 + 0x48U + 4U * i);
    w[k++] = m.u32(kViewport0 + 0x84U);
    w[k++] = m.u32(kViewport0 + 0x88U);
    event(h, kEvGlobe, reinterpret_cast<const std::uint8_t*>(w), sizeof w);
}

void observe_blur2d(Hud& h, const b3gv::Memory& m, std::uint32_t space, std::uint32_t data) {
    std::uint32_t w[1 + 8 + 2 + 1 + 6] = {data - 0x28U};
    std::uint32_t k = 1;
    for (std::uint32_t i = 0; i < 8; ++i) w[k++] = ram(space, 0x20) ? m.u32(space + 4U * i) : 0U;
    w[k++] = m.u32(kRadialBlurCenter);
    w[k++] = m.u32(kRadialBlurCenter + 4U);
    w[k++] = m.u32(kRadialBlurOn & ~3U) >> (8U * (kRadialBlurOn & 3U)) & 0xFFU;
    // the callback's data block (its second argument): Prepare 0x3D30E0's mask extent (2), zoom (2), colour, amount (the
    // object space is the whole screen; an earlier version recorded it as the params by mistake)
    for (std::uint32_t i = 0; i < 6; ++i) w[k++] = ram(data, 0x18) ? m.u32(data + 4U * i) : 0U;
    event(h, kEvBlur2d, reinterpret_cast<const std::uint8_t*>(w), sizeof w);
}

// One observation at a hooked entry. Idempotent for a resolver called twice.
void observe(std::uint32_t pc, const std::uint32_t* arg, const b3gv::Memory& m) {
    Hud& h = hud();
    ram_bound(m);   // the view's end (the native arena locals)
    const std::uint32_t cur = m.u32(kCurrent);
    const std::uint32_t buf = m.u32(kBufferPtr);
    const std::uint32_t a0 = arg[0], a1 = arg[1], a3 = arg[3], t0 = arg[4];
    // $a3 / $t0 too: CB3RacePosition::Draw passes every car's point at the same stack address, so a marker that wrote
    // nothing (culled) and the next car's call agree in pc, pointer, $a0 and $a1
    if (pc == h.seen_pc && cur == h.seen_cur && a0 == h.seen_a0 && a1 == h.seen_a1 && a3 == h.seen_a3 && t0 == h.seen_t0) return;
    h.seen_pc = pc; h.seen_cur = cur; h.seen_a0 = a0; h.seen_a1 = a1; h.seen_a3 = a3; h.seen_t0 = t0;
    // the scene walk runs before the scene's Begin: no flush check, no state
    if (pc == kHudManagerRender) {
        h.unseen_objects += h.expected.size();
        h.expected.clear();
        // the manager is gHUDManager [L E map]; its HUD count +0x170 [C matched Render]
        const std::uint32_t nhud = a0 == kHudManager ? m.u32(a0 + 0x170U) : 0U;
        for (std::uint32_t i = 0; i < nhud && i < 4; ++i) observe_scene(h, m, a0, i);
        return;
    }
    if (pc == kRenderFrontEnd) {
        const std::uint32_t idx = a1, car = idx < 6 ? m.u32(kWorldCars + 4U * idx) : 0U;
        // w[3] whose car it is: 1 + the car select page's player while that page is the current one, else 0.
        const std::uint32_t page = m.u32(kMenuCurrentPage) & 0x01FFFFFFU;
        const std::uint32_t seat = page == kCarSelectPage ? m.u32(kCarSelectPage + 0x18U) : ~0U;
        const std::uint32_t who = seat == 0U ? 1U : seat == 1U ? 2U : 0U;
        const std::uint32_t w[4] = {idx, car, m.u32(0x00665EC0U + 0x90U + 0x58U), who};
        event(h, kEvFeCar, reinterpret_cast<const std::uint8_t*>(w), sizeof w);
        if (ram(car, 0x27D0) && std::find(h.fe_cars.begin(), h.fe_cars.end(), car) == h.fe_cars.end()) h.fe_cars.push_back(car);
        ++h.fe_car_calls;
        return;   // not a Gt2d function: the write pointer is not checked here
    }
    // A flush we did not see: the write pointer went back without a batch since the last observation.
    if (pc != kBegin && pc != kResume && h.last_cur != 0 && cur != 0 && cur < h.last_cur) ++h.missed;
    if (h.want_state && pc != kBegin) {
        std::vector<std::uint8_t> s, t;
        read_bytes(m, kStateCopies, 0x50, s);
        read_bytes(m, kGsOffset, 0x10, t);
        s.insert(s.end(), t.begin(), t.end());
        read_bytes(m, kGpBlock, 0x38, t);
        s.insert(s.end(), t.begin(), t.end());
        const std::uint32_t sky = m.u32(kSkyTexture);
        s.resize(s.size() + 8, 0);
        std::memcpy(s.data() + 0x50 + 0x10 + 0x38, &sky, 4);
        event(h, kEvState, s.data(), std::uint32_t(s.size()));
        const std::uint32_t curtex = m.u32(kCurTexture);
        if (curtex) h.textures.insert(curtex);
        h.want_state = false;
    }
    if (pc == kDrawPositionMarker) {
        std::uint32_t w[34] = {pc, ~0U, arg[3], arg[4], arg[5], arg[7] & 0xFFU};
        if (cur != 0 && buf != 0 && cur + 8U >= buf && cur + 8U - buf <= 0x2000U) w[1] = cur + 8U - buf;
        if (ram(a1, 12)) for (int k = 0; k < 3; ++k) w[6 + k] = m.u32(a1 + 4U * std::uint32_t(k));
        const std::uint32_t vp = m.u32(kActiveViewport);
        w[9] = vp;
        if (ram(vp, 0x8C)) {
            for (std::uint32_t k = 0; k < 16; ++k) w[10 + k] = m.u32(vp + 4U * k);
            for (std::uint32_t k = 0; k < 4; ++k) w[26 + k] = m.u32(vp + 0x48U + 4U * k);
            w[30] = m.u32(vp + 0x78U);
            w[31] = m.u32(vp + 0x7CU);
            w[32] = m.u32(vp + 0x84U);
            w[33] = m.u32(vp + 0x88U);
        }
        event(h, kEvMarker, reinterpret_cast<const std::uint8_t*>(w), sizeof w);
        ++h.markers;
        h.last_cur = cur;
        return;
    }
    if (object_render(pc)) {
        // {pc, object, byte offset of the next write in the buffer (~0: none), object space position / size, the frame
        // and up to 7 ancestors}
        const std::uint32_t obj = a1 - 0x28U;
        std::uint32_t w[16] = {pc, obj, ~0U};
        if (cur != 0 && buf != 0 && cur + 8U >= buf && cur + 8U - buf <= 0x2000U) w[2] = cur + 8U - buf;
        if (ram(a0, 16)) for (int k = 0; k < 4; ++k) w[3 + k] = m.u32(a0 + 4U * std::uint32_t(k));
        std::uint32_t f = ram(obj, 0x48) ? m.u32(obj + 0x40U) : 0U;
        for (int k = 0; k < 8 && f != 0 && ram(f, 0x4C); ++k) { w[7 + k] = f; f = m.u32(f + 0x48U); }
        event(h, kEvObject, reinterpret_cast<const std::uint8_t*>(w), sizeof w);
        // B3HUD_TRACE_PC=<hex pc> logs the object events recorded for that callback (frame, object, offset)
        static const std::uint32_t trace_pc = [] { const char* e = std::getenv("B3HUD_TRACE_PC"); return e ? std::uint32_t(std::strtoul(e, nullptr, 16)) : 0U; }();
        if (trace_pc && pc == trace_pc)
            std::fprintf(stderr, "[B3HUD] trace: frame %llu object %08x at byte %d on %d\n", (unsigned long long)h.frames, obj, int(w[2]), int(h.on));
        ++h.objects;
        h.last_cur = cur;
        if (pc == kVideoRender) observe_video(h, m, a1);
        if (pc == kGlobeRender) observe_globe(h, m, a0, a1);
        if (pc == kScrollingTextRender) observe_ticker(h, m, a1);
        if (pc == kRadialBlur2dRender) observe_blur2d(h, m, a0, a1);
        return;
    }
    switch (pc) {
    case kBegin:
        if (!h.want_state) event(h, kEvBegin, nullptr, 0);
        h.want_state = true;
        h.last_cur = 0;
        return;
    case kSetTexture: {
        // SetTexture writes TEX0 unless both equal the current ones [C asm 0x219A38, 0x219C28]
        if (a0 == m.u32(kCurTexture) && a1 == m.u32(kCurPalette)) break;
        const std::uint32_t w[4] = {a0, a1, ram(a0, 0x90) ? m.u32(a0 + 0x8C) : 0U, m.u32(0x004E28DCU) != 0U ? 1U : 0U};
        event(h, kEvTexture, reinterpret_cast<const std::uint8_t*>(w), 16);
        if (a0) h.textures.insert(a0);
        break;
    }
    case kResume: {
        const std::uint32_t sky = m.u32(kSkyTexture);
        event(h, kEvResume, reinterpret_cast<const std::uint8_t*>(&sky), 4);
        if (sky) h.textures.insert(sky);
        h.last_cur = 0;
        return;
    }
    case kSuspend:
        event(h, kEvSuspend, nullptr, 0);
        break;
    case kEnd:
        event(h, kEvEnd, nullptr, 0);
        break;
    case kDispatch: {
        if (cur == 0 || buf == 0 || cur < buf || cur - buf > 0x2000U || !(ram(buf, 0x2000U) || spr(buf, 0x2000U))) break;
        const std::uint32_t qwc = (cur - buf + 8U) >> 4;
        if (qwc == 0) break;
        const int trim = hud_trim();   // P4.1 (above): the batch from the host's view by one memcpy
        if (const std::uint8_t* src = trim != 0 ? host_bytes(m, buf, qwc * 16U) : nullptr; src != nullptr) {
            const std::size_t at = h.pending.size();
            const std::uint32_t kind = kEvBatch, n = 4U + qwc * 16U;
            h.pending.resize(at + 8U + n);
            std::uint8_t* d = h.pending.data() + at;
            std::memcpy(d, &kind, 4);
            std::memcpy(d + 4, &n, 4);
            std::memcpy(d + 8, &qwc, 4);
            std::memcpy(d + 12, src, qwc * 16U);
            ++h.events;
            ++h.trim_batches;
            if (trim == 2) {   // the original way: the word loop, the count inserted at the front, event()'s append
                read_bytes_orig(m, buf, qwc * 16U, h.trim_payload);
                h.trim_payload.insert(h.trim_payload.begin(), 4, 0);
                std::memcpy(h.trim_payload.data(), &qwc, 4);
                h.trim_check.clear();
                event_orig(h.trim_check, kEvBatch, h.trim_payload.data(), std::uint32_t(h.trim_payload.size()));
                trim_compare(h, at, "a batch");
            }
            ++h.batches;
            h.batch_bytes += qwc * 16U;
            h.last_cur = buf;   // _Dispatch resets the pointer to the buffer
            return;
        }
        if (trim != 0) ++h.trim_fallback;
        std::vector<std::uint8_t> b;
        read_bytes(m, buf, qwc * 16U, b);
        b.insert(b.begin(), 4, 0);
        std::memcpy(b.data(), &qwc, 4);
        event(h, kEvBatch, b.data(), std::uint32_t(b.size()));
        ++h.batches;
        h.batch_bytes += qwc * 16U;
        h.last_cur = buf;   // _Dispatch resets the pointer to the buffer
        return;
    }
    default:
        break;
    }
    h.last_cur = cur;
}

// A guest raster and everything decode_raster replays (b3asset/raster.h): header [0, 0xC8), the upload block at +0x24
void grab_texture(Hud&, std::uint32_t t) { b3scene_texture(t); }

// b3live/hud_prewarm.h, B3NATIVE_HUD_KEYS_CACHE=1; default 0: never armed, nothing here: while the renderer is not
// drawing a race, the keys file's rasters are checked in guest memory
void prewarm_grabs(Hud& h) {
    namespace hp = b3live::hud_prewarm;
    if (!hp::keys_on()) return;
    hp::State& s = hp::state();
    if (!s.armed.load(std::memory_order_relaxed)) return;
    std::unique_lock<std::mutex> l(s.mu, std::try_to_lock);
    if (!l.owns_lock() || s.guest.empty()) return;
    const std::uint64_t t0 = b3live::clock_ns();
    static std::size_t rr = 0;
    const auto rd = [](std::uint32_t a, std::uint8_t* p, std::uint32_t n) { return b3scene_read(a, p, n); };
    int checks = 0, grabs = 0;
    for (std::size_t k = 0; k < s.guest.size() && checks < 16 && grabs < 8;) {
        if (rr >= s.guest.size()) rr = 0;
        hp::Entry& e = s.guest[rr];
        ++k;
        if (e.tries && (std::uint32_t(h.polls) - e.tries) < 16U) { ++rr; continue; }   // (checked within the last 16 polls)
        ++checks;
        e.tries = std::uint32_t(h.polls) | 1U;
        std::uint8_t hd[0xC8];
        if (!b3scene_read(e.raster, hd, 0xC8) || hp::header_key(hd, e.raster, e.palette) != e.key || hp::content_hash(e.raster, rd) != e.content) {
            ++rr;
            continue;
        }
        b3scene_texture(e.raster);
        hp::Entry g = e;
        g.tries = 0;
        s.grabbed.push_back(g);
        s.guest.erase(s.guest.begin() + std::ptrdiff_t(rr));
        s.n_grabbed.fetch_add(1, std::memory_order_relaxed);
        ++grabs;
    }
    s.grab_ns.fetch_add(b3live::clock_ns() - t0, std::memory_order_relaxed);
}
}  // namespace

// ---- the entries, independent of the backend ----
namespace {
struct Points {
    std::vector<std::uint32_t> pcs;
    std::string who;
};
Points& points() {
    static Points& p = *new Points([] {
        Points q;
        // off without an output or with B3PORT_SCENE_HUD=0
        if (!(env_set("B3PORT_SCENE_OUT") || env_set("B3PORT_SCENE_LIVE") || env_set("B3PORT_RENDER")) || env_off("B3PORT_SCENE_HUD")) return q;
        q.pcs = {kBegin, kSetTexture, kResume, kSuspend, kEnd, kDispatch};
        if (!env_off("B3PORT_SCENE_HUD_OBJECTS")) {   // hud2's component identity: the scene walk and the object callbacks
            q.pcs.push_back(kHudManagerRender);
            if (!env_off("B3PORT_SCENE_HUD_MARKERS")) q.pcs.push_back(kDrawPositionMarker);
            if (!env_off("B3PORT_SCENE_FRONTEND")) q.pcs.push_back(kRenderFrontEnd);
            q.pcs.insert(q.pcs.end(), std::begin(kObjectRender), std::end(kObjectRender));
        }
        return q;
    }());
    return p;
}
b3gv::PublishHook g_publish_override = nullptr;
void* g_publish_ctx = nullptr;
}  // namespace

const std::uint32_t* b3gv::entry_points(std::size_t* count) {
    const Points& p = points();
    *count = p.pcs.size();
    return p.pcs.data();
}

std::uint32_t b3gv::hud_enable(std::size_t hooked, std::size_t wanted, const char* who) {
    Hud& h = hud();
    h.on = wanted != 0 && hooked == wanted;
    // movie pictures: B3PORT_SCENE_MOVIE=N grabs on every Nth poll, 0 never; default every poll with the live feed or
    // the in-process renderer, never for a capture file alone
    if (const char* mv = std::getenv("B3PORT_SCENE_MOVIE"); mv != nullptr && *mv) h.movie_every = std::uint32_t(std::strtoul(mv, nullptr, 10));
    else h.movie_every = env_set("B3PORT_SCENE_LIVE") || env_set("B3PORT_RENDER") ? 1U : 0U;
    points().who = who ? who : "";
    return h.movie_every;
}

bool b3gv::hud_on() { return hud().on; }

void b3gv::on_entry(std::uint32_t pc, const std::uint32_t arg[8], const b3gv::Memory& m) { observe(pc, arg, m); }
void b3gv::set_ticker_text(std::uint32_t text, const std::u16string& display) {   // 1.3.1 (pc_menu.h)
    if (display.empty()) ticker_texts().erase(text & 0x01FFFFFFU);
    else ticker_texts()[text & 0x01FFFFFFU] = display;
}

void b3gv::car_viewer_frame(std::uint32_t car, int background) {
    Hud& h = hud();
    if (!h.on) return;
    const std::uint32_t w[4] = {kViewerIndex + std::uint32_t(background & 0xFF), car, 0U, 0U};
    event(h, kEvFeCar, reinterpret_cast<const std::uint8_t*>(w), sizeof w);
    if (car && std::find(h.fe_cars.begin(), h.fe_cars.end(), car) == h.fe_cars.end()) h.fe_cars.push_back(car);
}
void b3gv::set_hud_publish_override(b3gv::PublishHook hook, void* ctx) { g_publish_override = hook; g_publish_ctx = ctx; }
bool b3hud_overridden() { return g_publish_override != nullptr; }   // the capture stays synchronous then


// tools/native/pileup_opts.h, B3NATIVE_PILEUP_HALFHUD; non-exact, off by default: a step that did not run HUDRender
// asks the next publish to hold
namespace {
std::atomic<int> g_hud_hold{0};
std::atomic<std::uint64_t> g_hud_held{0};
}  // namespace
void b3hud_hold_frame() { g_hud_hold.store(1, std::memory_order_relaxed); }
std::uint64_t b3hud_held_frames() { return g_hud_held.load(std::memory_order_relaxed); }

// Called from b3scene_poll (the capture writer is valid): publishes the events of the frame(s) since the last poll.
void b3hud_publish() {
    if (g_publish_override) { g_publish_override(g_publish_ctx); return; }   // the replay's pass-through
    Hud& h = hud();
    if (!h.on) return;
    ++h.polls;
    // the backend's host records (gameview_native.cpp publish_host), each when it changed
    if (const b3gv::Host& host = b3gv::host(); host.extra_publish) host.extra_publish();
    if (g_hud_hold.exchange(0, std::memory_order_relaxed) != 0) {   // the last frame held
        h.pending.clear();
        h.textures.clear();
        h.movie_src.clear();
        h.movie.clear();
        h.movie_buf.clear();
        h.movie_direct.clear();
        h.movie_grab.clear();
        h.fe_cars.clear();
        g_hud_held.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    prewarm_grabs(h);   // FIRST-USE F2 (B3NATIVE_HUD_KEYS_CACHE; off: nothing)
    if (h.pending.empty()) return;
    // this frame's movie pictures to their host slots (only the 16-byte blocks that changed go out)
    for (std::size_t k = 0; k < h.movie.size(); ++k)
        if (!h.movie[k].empty()) b3scene_grab_host(kMovieBase + kMovieSlot * std::uint32_t(k), h.movie[k].data(), std::uint32_t(h.movie[k].size()) & ~15U);
    for (std::size_t k = 0; k < h.movie_buf.size(); ++k) {   // the same grabs, by reference
        if (k < h.movie_grab.size() && !h.movie_grab[k]) {   // only handed by serial this frame: not grabbed
            ++h.movie_serial_only;
            continue;
        }
        if (k < h.movie_grab.size()) ++h.movie_serial_grab;
        if (k < h.movie_direct.size() && h.movie_direct[k] && !h.movie_direct[k]->empty())   // the platform's buffer
            b3scene_grab_host_ref(kMovieBase + kMovieSlot * std::uint32_t(k), h.movie_direct[k], std::uint32_t(h.movie_direct[k]->size()) & ~15U);
        else if (h.movie_buf[k] && !h.movie_buf[k]->empty())
            b3scene_grab_host_ref(kMovieBase + kMovieSlot * std::uint32_t(k), h.movie_buf[k], std::uint32_t(h.movie_buf[k]->size()) & ~15U);
    }
    h.movie_src.clear();
    h.movie.clear();
    h.movie_buf.clear();
    h.movie_direct.clear();
    h.movie_grab.clear();
    // the front end's car(s), grabbed as the race cars are (its lighting at +0x5C is the real pass's here)
    for (const std::uint32_t car : h.fe_cars) {
        b3scene_grab_vehicle(car, car + 0x80U);
        b3scene_grab(car + 0x18E0U, 0xC0U);
    }
    h.fe_cars.clear();
    ++h.frames;
    if (hud_trim() != 0 && h.frames % 1800U == 0) trim_line(h, "every 1800 frames");
    for (const std::uint32_t t : h.textures) grab_texture(h, t);
    h.textures.clear();
    // batches to their slots; the index keeps a reference
    std::vector<std::uint8_t> index;
    index.reserve(h.pending.size() / 4);
    std::uint32_t slot = 0;
    for (std::size_t at = 0; at + 8 <= h.pending.size();) {
        std::uint32_t kind, n;
        std::memcpy(&kind, h.pending.data() + at, 4);
        std::memcpy(&n, h.pending.data() + at + 4, 4);
        const std::size_t next = at + 8 + ((n + 3U) & ~3U);
        if (kind == kEvBatch && n >= 4 && slot < kSlots) {
            std::uint32_t qwc;
            std::memcpy(&qwc, h.pending.data() + at + 8, 4);
            qwc = std::min(qwc, std::min<std::uint32_t>((n - 4) / 16, kSlotSize / 16));
            const std::uint32_t addr = kSlotBase + kSlotSize * slot++;
            b3scene_grab_host(addr, h.pending.data() + at + 12, qwc * 16);
            const std::uint32_t r[4] = {kEvBatchRef, 8, qwc, addr};
            index.insert(index.end(), reinterpret_cast<const std::uint8_t*>(r), reinterpret_cast<const std::uint8_t*>(r) + 16);
        } else {
            index.insert(index.end(), h.pending.begin() + std::ptrdiff_t(at), h.pending.begin() + std::ptrdiff_t(std::min(next, h.pending.size())));
        }
        at = next;
    }
    std::vector<std::uint8_t>& p = h.published;
    p.clear();
    std::uint32_t bytes = std::uint32_t(index.size());
    if (bytes > kHudMax - 16) { bytes = 0; ++h.truncated; }   // never seen; the reader then shows no HUD for it
    h.max_bytes = std::max<std::uint64_t>(h.max_bytes, bytes);
    put(p, 0x31445548U);   // 'HUD1'
    put(p, std::uint32_t(h.frames));
    put(p, bytes);
    put(p, std::uint32_t(h.missed));
    p.insert(p.end(), index.begin(), index.begin() + bytes);
    while (p.size() & 15U) p.push_back(0);
    b3scene_grab_host(kHudBase, p.data(), std::uint32_t(p.size()));
    h.pending.clear();
}

void b3hud_report() {
    const Hud& h = hud();
    if (!h.on) return;
    std::fprintf(stderr, "[B3HUD] %llu frames, %llu events, %llu batches (%llu bytes), largest frame %llu bytes, %llu missed flushes,"
                 " %llu truncated, %llu texture grabs; %llu scenes (%llu HUD), %llu object calls, %llu objects with unhooked"
                 " callbacks, %llu hooked objects not seen; %llu markers; %llu movie renders, %llu pictures grabbed (FE-3: %llu buffers made); %llu front-end car renders, %llu globes\n", (unsigned long long)h.frames, (unsigned long long)h.events,
                 (unsigned long long)h.batches, (unsigned long long)h.batch_bytes, (unsigned long long)h.max_bytes,
                 (unsigned long long)h.missed, (unsigned long long)h.truncated, (unsigned long long)b3scene_texture_grabs(),
                 (unsigned long long)h.scenes, (unsigned long long)h.hud_scenes, (unsigned long long)h.objects,
                 (unsigned long long)h.unhooked_objects, (unsigned long long)(h.unseen_objects + h.expected.size()),
                 (unsigned long long)h.markers, (unsigned long long)h.videos, (unsigned long long)h.movie_grabs,
                 (unsigned long long)h.movie_pool_new, (unsigned long long)h.fe_car_calls, (unsigned long long)h.globes);
    if (b3host::movie_serial_only_on())
        std::fprintf(stderr, "[B3HUD] FE-9 movie slots (B3PORT_SCENE_MOVIE_SERIAL 1): %llu grabs left out (the picture by serial), %llu grabbed; "
                     "%llu feed misses; %llu pictures not copied to the guest (B3NATIVE_MOVIE_NOGUEST %d)\n",
                     (unsigned long long)h.movie_serial_only, (unsigned long long)h.movie_serial_grab,
                     (unsigned long long)b3host::movie_serial_only().missed.load(), (unsigned long long)b3host::movie_serial_only().noguest.load(),
                     b3host::movie_noguest_on() ? 1 : 0);
    if (hud_trim() != 0) trim_line(h, "at exit");
    if (const b3gv::Host& host = b3gv::host(); host.extra_report) host.extra_report();
    std::fflush(stderr);
}
