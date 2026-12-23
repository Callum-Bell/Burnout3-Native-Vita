// b3replay effects stage (docs/native-renderer.md): the game's effects drawn from a capture's version-3 state, after
// the track and the cars as CB3World::Render 0x276300 orders them (shadows, then the pre-fog effects).
// 0x303170 builds, with the GS state of BeginShadowPlaneRendering 0x303C10: GLOBAL.TXD "blobbyshadow", ALPHA_1 0x44
// ((Cs - Cd) As + Cd), TEST_1 0x50003 (Z GEQUAL), ZBUF ZMSK, FRAME FBMSK 0xFF000000, CLAMP_1 5.
#ifndef B3REPLAY_EFFECTS_H
#define B3REPLAY_EFFECTS_H

#include <array>
#include <atomic>
#include <functional>
#include <cstdint>
#include <future>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "b3asset/particleshade.h"
#include "b3asset/trailshade.h"   // dlworld fix 5
#include "b3gfx/b3gfx.h"
#include "capture.h"
#include "fxworker.h"   // dlworld fix 2
#include "sparks.h"   // ParticleDraw / ParticleBuildStats (the worker-built particle layer)

namespace b3replay {

// RenderAmbientShadow 0x303170 + RenderAmbientVehicleShadow 0x303A40 [L drafts, every op from the asm]: the strip's 8
// world-space vertices (RGB 0x80, alpha = int(lerp(0, 90, darkness) x opacity)) in the game's order
bool shadow_strip(const Vehicle::Shadow& s, float k, b3gfx::Vertex out[8]);
// fe2: CB3ShadowMgr::RenderFrontEndShadow 0x303750's strip for the front end's car (`s`: its at row, box and wheel
// base; the ground, distance and darkness are not used).
void frontend_shadow_strip(const Vehicle::Shadow& s, b3gfx::Vertex out[8]);

// Scrapes (docs/native-renderer.md): CB3ScrapeRenderer::Render 0x375F90's tristrip for one emitter, 2 x count
// world-space vertices in the game's order (empty when count < 2) [C asm, every op].
void scrape_strip(const ContactFx& c, const ScrapeEmitter& e, std::vector<b3gfx::Vertex>& out);

struct EffectStats {
    int shadows = 0;              // strips drawn this frame
    int trail_emitters = 0, trail_points = 0;   // listed emitters with >= 2 points, their points
    int scrape_emitters = 0, scrape_segments = 0;   // drawn scrape strips, their segments
    int sparks = 0;               // spark sprites drawn
    int popcorn = 0;              // popcorn sprites drawn
    int particles = 0;            // particle quads and triangles drawn
    int explosion_flash = 0;      // the crash explosion's flash fill: its alpha byte (0: none this frame)
};

// one tick's particle inputs (ContactFx's particle fields, the crash flag, the tick's game step): the 60 mode's
// particle builds for the next tick are started from these before its frames come
struct ParticleTickIn {
    bool valid = false;            // the tick has effects and particles
    bool skip = false, crash = false;
    float tick_dt = 1.0f / 60.0f;  // FrameEffects::tick_dt of that tick
    std::shared_ptr<const std::vector<std::uint8_t>> prog;
    std::shared_ptr<const std::array<std::uint8_t, 0x230>> cam;
    std::shared_ptr<const ParticleArrayState> arrays[24];
};

// one tick's spark inputs (ContactFx's spark fields, the spark program's VU 914): the next tick's spark build is
// started from these before its frames come (B3NATIVE_SPARKS_DUE)
struct SparkTickIn {
    bool valid = false;            // the tick has effects (FrameEffects::valid / effects_on) and sparks_valid
    std::uint8_t statics[0x10] = {}, d1e31a20[0x10] = {};
    std::uint32_t cam_index = 0;
    bool history_valid = false;
    std::shared_ptr<const SparkHistory> history;
    std::shared_ptr<const SparkArrayState> sparks[6];
    std::uint32_t cam914[4] = {};
};

// Per-frame inputs of the effects (from the frame's tick).
struct FrameEffects {
    bool valid = false;           // the capture holds them (version 3 / the live feed)
    bool shadows_on = false, effects_on = false;
    float shadow_k = 3.3333333f;
    float now = 0;                // gWorld+0x20 at the displayed time (blended between ticks)
    // the game's step behind this tick (its clock's advance since the previous tick, in whole 60ths: 1/60 at the PS2's
    // 60 Hz, 1/30 with B3NATIVE_STEP_HZ=30), for the effects that integrate per game frame (the popcorn program)
    float tick_dt = 1.0f / 60.0f;
    std::vector<std::shared_ptr<const TrailEmitter>> trails;
    std::uint32_t trail_vu[5][12] = {};
    std::uint32_t trail_alpha[5] = {};
    char trail_name[5][16] = {};
    CoronaInputs coronas;         // the tick's corona inputs (the vehicles' parts are in Vehicle::corona)
    ContactFx contact;            // the tick's scrapes, sparks, popcorn
    std::uint32_t spark_cam914[4] = {};   // camera record 0 (+0x170, +0x174, +0x178, +0x168)
    std::uint32_t trail_cam[10][4] = {};  // camera record 0 +0x120 (popcorn: vu1DataXYZScale / Shift rows)
    ParticleTickIn particle_next;         // tick i + 1's particle inputs when the frame's timeline has it (frame_at)
    int ticks_ahead = 0;                  // the timeline's ticks after this frame's tick when it was made (frame_at)
    SparkTickIn spark_next;               // tick i + 1's spark inputs when the frame's timeline has it (frame_at)
    std::uint32_t tick_vblank = 0;        // the frame's tick's poll VBlank (Tick::vblank; the delay line)
};

class Effects {
public:
    // GLOBAL.TXD textures ("blobbyshadow", the trails' "fxskid"); call after the device's resources were cleared.
    bool load(b3gfx::Device& dev, const std::string& game, std::string* why);
    bool load_txd(b3gfx::Device& dev, std::vector<std::uint8_t> txd, std::string* why);   // the file's bytes read already
    // split screen: player 2's effects from player 1's loaded GLOBAL.TXD (its bytes, the shared blobbyshadow texture);
    // the other effect textures it loads by name as it draws them. False: `from` has none loaded.
    bool load_shared(b3gfx::Device& dev, const Effects& from);
    void clear();   // forget GPU ids
    // The same sparks and draws (the index count is the build's; the buffers are drawn only once a build is in them).
    // Grow line "SPARKS-2 spark (SPARKS_PRESIZE at load) buffer grow".
    static std::size_t sparks_presize_quads();
    void sparks_presize(b3gfx::Device& dev);
    // B3NATIVE_EFFECTS_PRESIZE=1, default 0: the crash debris (popcorn GPU) and the particle buffers made at the load
    // at fixed sizes
    void effects_presize(b3gfx::Device& dev);
    // live.cpp, log only: the spark buffer grows since the start (presize included)
    std::uint64_t spark_grows() const { return s2a_.grows; }
    // Appends the effects stage's draws (DrawItem::effect) for frame `f`. `fades` (traffic-popin, optional): per
    // vehicle, the screen-door fade its car is drawn with; its shadow's alpha follows
    void draw(b3gfx::Device& dev, const std::vector<Vehicle>& vehicles, const FrameEffects& fx, std::vector<b3gfx::DrawItem>& out,
              EffectStats* stats = nullptr, const std::vector<float>* fades = nullptr);
    b3gfx::TextureId texture(b3gfx::Device& dev, const std::string& name);   // GLOBAL.TXD by name, once
    // warmcache.h: the names texture() loaded in this run, and their textures loaded now (with the route) instead of at
    // their first draw
    static std::set<std::string> warm_names();
    static void add_warm_names(const std::set<std::string>& names);
    static void drop_warm_name(const std::string& name);   // a saved name that no longer loads
    void preload(b3gfx::Device& dev);
    // b3replay view.cpp phase 5, B3NATIVE_LOAD_SPLIT: preload in slices of `budget_ms` a call (one texture at least):
    // the first call presizes as preload does and takes the warm list; the textures then in its order. True: done.
    bool preload_step(b3gfx::Device& dev, double budget_ms);
    void preload_reset() { preload_on_ = false; std::vector<std::string>().swap(preload_names_); preload_at_ = 0; }   // (a new load)
    // fe2: RenderFrontEndShadow's strip as an effects-stage draw (the state of RenderShadows' strips).
    void draw_frontend_shadow(b3gfx::Device& dev, const Vehicle::Shadow& s, std::vector<b3gfx::DrawItem>& out);
    bool particles = true;        // scrapes / sparks / popcorn / particles (View::show_particles: --no-particles, K)
    // the live window builds a new tick's spark quads on a worker and draws the last finished build until it is ready
    // (a crash's 50,000 quads take up to 10 ms); offline, the bench and shots build synchronously (identical)
    bool async_sparks = false;
    // wall-scrape / crash sparks appeared up to a second late; B3NATIVE_SPARKS_DUE, default on in the live window, =0
    // the perf1 path above
    bool sparks_due = [] { const char* e = std::getenv("B3NATIVE_SPARKS_DUE"); return e && *e == '1'; }();   // default off: sparks lasted too long / stayed active
    // Only on the A2 path (the live window with B3NATIVE_SPARKS_DUE=1 and B3NATIVE_SPARKS_CUT=1; else a line says it is
    // ignored).
    bool sparks60 = [] { const char* e = std::getenv("B3NATIVE_SPARKS60"); return e && *e == '1'; }();
    Effects() = default;
    Effects(Effects&&) = default;              // (split screen swaps two views' effects; a pending build moves along)
    Effects& operator=(Effects&&) = default;
    ~Effects();
    bool shadows = true, trails = true, scrapes = true;   // one row each
    int sparks = 3, popcorn = 3;   // the levels of SPARKS and CRASH DEBRIS
    // Sparks: the post-fog spark quads of frame `fx` (after the coronas, RenderPostFogEffects 0x261E00).
    void draw_sparks(b3gfx::Device& dev, const FrameEffects& fx, std::vector<b3gfx::DrawItem>& out, EffectStats* stats = nullptr);
    // Popcorn: first of the post-fog effects, only while the player's crash flag is set; `game` = the tick's game
    // camera (the program's set-up), `view` = the displayed camera.
    void draw_popcorn(b3gfx::Device& dev, const FrameEffects& fx, const Camera& game, const Camera& view, std::vector<b3gfx::DrawItem>& out,
                      EffectStats* stats = nullptr);
    // B3NATIVE_POPCORN_ASYNC, default 1 in a native build, 0 in the exact one: the popcorn build of this frame started
    // on its helper thread
    void popcorn_kick(const FrameEffects& fx, const Camera& game, const Camera& view, bool gpu_kick_site = false);
    void popcorn_settle();
    // B3NATIVE_FX_EARLY_KICK=1, default 0; called by View::draw_list next to popcorn_kick: this frame's own tick's
    // particle build and spark build (the A2 path) started now when neither is drawn yet nor started
    void fx_early_kick(const FrameEffects& fx);
    // SIXTY-OPT Batch 2 #1 (B3NATIVE_SPARKS_FEED_KICK=1, default 0: nothing; EXACT: the same build functions on the
    // same inputs, keyed as the draw then asks for them).
    void feed_kick(const SparkTickIn& sn, const ParticleTickIn& pn);
    static bool feed_kick_on();
    // SIXTY-OPT Batch 2 #4 (B3NATIVE_FX_CRASH_LEVELS=<sparks>,<debris>[,<hold ticks>], default unset: nothing; USER
    // OPTION, NOT exact: the picture only, game RAM untouched)
    void crash_levels(bool crashed, std::uint64_t tick_vblank);
    // SIXTY-OPT FX_CRASH_LEVELS: SPARKS / CRASH DEBRIS just written by the settings (apply_view, the battery saver):
    // any lowering dropped, so the written levels stand and are taken as the new setting at the next crash
    void settings_written() { fcl_.lowered = false; fcl_.hold = 0; }
    // B3NATIVE_FX_EARLY_RETAKE=1, default 0; with B3NATIVE_FX_EARLY_KICK=1: a particle / spark job of another tick
    bool popcorn_pending() const { return pk_.on; }

    // Particles: CB3ParticleRenderer after the popcorn and before the coronas, the game's own program's quads (see
    // build_particles); rebuilt once per tick.
    void draw_particles(b3gfx::Device& dev, const FrameEffects& fx, std::vector<b3gfx::DrawItem>& out, EffectStats* stats = nullptr);
    // B3NATIVE_SIXTY_PARTICLES60, default on in a native build, off in the exact one: the particles move at 60 in the
    // 60 mode.
    bool particles60 = [] {
        const char* e = std::getenv("B3NATIVE_SIXTY_PARTICLES60");   // default off (costs ~2.6 FPS of render time with the
        return e && *e && *e != '0';                                     // AOT build; waiting stalls to ~22)
    }();
    bool particle_between = false;
    // B3NATIVE_SIXTY_PARTICLES60_SHOWN, default 1: particles60 builds only for frames that will be shown. (1)
    bool p60_shown_only = [] { const char* e = std::getenv("B3NATIVE_SIXTY_PARTICLES60_SHOWN"); return !(e && *e == '0'); }();
    int p60_plan = 0;
    // particles drawn seconds behind the game; B3NATIVE_PARTICLES_AHEAD, default 0: with particles60 off the live
    // window builds one tick's particles at a time on the fx worker
    bool particles_ahead = [] { const char* e = std::getenv("B3NATIVE_PARTICLES_AHEAD"); return e && *e && *e != '0'; }();
    // So every frame draws its own tick's particles (0 states behind), the same program on the same arrays as the
    // tick's own build (the offscreen path's picture)
    bool particles_due = [] { const char* e = std::getenv("B3NATIVE_PARTICLES_DUE"); return e && *e && *e != '0'; }();
    // The crash explosion's full-screen flash (a11y.h explosion_flash): RenderPostFogEffects 0x261E00 draws it after
    // the sparks while the player's crash flag is set
    int draw_explosion_flash(b3gfx::Device& dev, const FrameEffects& fx, const PostIn& post, bool crashed, const Camera& cam, float aspect,
                             bool reduce, std::vector<b3gfx::DrawItem>& out);
    // Night mode (remaster-features; drawn only, off by default): a headlight pool on the ground ahead of each race car
    // and traffic car (not wrecks)
    void draw_headlights(b3gfx::Device& dev, const std::vector<Vehicle>& vehicles, const float shape[4], const float colour[3],
                         std::vector<b3gfx::DrawItem>& out, const std::vector<float>* fades = nullptr);
    // The same functions on the same inputs under the render thread's float control word (SideWorker copies it), the
    // device calls in the same order: the same bytes.
    void prefog_kick(b3gfx::Device& dev, const std::vector<Vehicle>& vehicles, const FrameEffects& fx, const std::vector<float>* fades,
                     bool draw_on, bool lights, const float* shape, const float* colour, const std::vector<float>* light_fades,
                     const float* off_vp = nullptr, const float* off_vp2 = nullptr);
    void prefog_settle();
    // DT-CUT2 #5 (B3NATIVE_TRAIL_OFFSCREEN=1|2): a skid-mark emitter whose world box (TrailEnt::bx_*) lies beyond one
    // clip plane of every matrix its vertices are drawn with
    void trail_off_log(bool at_exit);

private:
    void push_shadows(b3gfx::Device& dev, std::vector<b3gfx::DrawItem>& out);   // verts_ / idx_ as one draw
    unsigned epoch_ = 0;   // Device::resource_epoch at the load / last clear
    void sync(b3gfx::Device& dev);
    struct Trail { b3gfx::BufferId vb = b3gfx::kNone, ib = b3gfx::kNone; std::vector<b3gfx::Vertex> verts; std::vector<std::uint32_t> idx; };
    Trail trail_[5];
    // dlworld fix 5 (B3_TRAIL_PREP, default 1): per type, per emitter in list order, its clock-independent part
    // (b3asset::trail_prepare)
    struct TrailPrep { std::shared_ptr<const TrailEmitter> e; std::uint32_t params[12] = {}; b3asset::TrailPrepared prep; };
    std::vector<TrailPrep> trail_prep_[5];
    std::vector<b3asset::TrailVertex> trail_scratch_;
    std::uint64_t trail_checked_ = 0, trail_bad_ = 0;
    // r9C (B3_TRAIL_CACHE, default 1 with B3_TRAIL_PREP): per type, per emitter (by guest address) its prepared part
    // and its 2 x n vertices
    struct TrailEnt {
        std::shared_ptr<const TrailEmitter> e;
        std::uint32_t params[12] = {};
        b3asset::TrailPrepared prep;
        std::uint32_t a[16] = {};     // the age each point's vertices were made at
        std::uint32_t ok = 0;         // bit k: v[2k], v[2k + 1] are point k at age a[k] of this prep
        std::uint64_t seen = 0;       // the type list (TrailCache::frame) it was last in
        std::size_t at = 0;           // where v[] sits in the type's list (valid when seen = the list before)
        b3gfx::Vertex v[32];
        // DT-CUT2 #5 (B3NATIVE_TRAIL_OFFSCREEN, effects.cpp trail_off_box): made at trail_prepare -- a world box
        // holding every vertex of this prep at any age in [bx_amin, 1] (base +- |sd| x max |hw|, padded)
        bool bx_ok = false;
        float bx_lo[3] = {}, bx_hi[3] = {};
        float bx_now = 0;
        double bx_amin = 0;
        struct Off2 { std::uint32_t a[16] = {}; std::uint32_t ok = 0; b3gfx::Vertex v[32] = {}; };
        std::unique_ptr<Off2> off2;
    };
    // DT-CUT2 #5: the matrices the skid marks will be drawn with (View: cull_view_proj, WP-R1's cull_vp2), as plane
    // rows (made at the kick on the render thread)
    struct TrailOffCams {
        int n = 0;
        double row[2][9][4] = {}, mag[2][9][4] = {};
    };
    TrailOffCams off_cams_;
    // DT-CUT2 #5's counts per type (each type's part runs on one thread at a time: summed on the render thread after
    // the join)
    struct TrailOffCounts { std::uint64_t emitters = 0, nocam = 0, skipped = 0, points = 0, checked = 0, bad = 0, outside_bad = 0; };
    TrailOffCounts trail_off_n_[5];
    std::uint64_t trail_off_frames_ = 0;
    bool trail_off_skip(const TrailEnt& t, std::uint32_t ok, const std::uint32_t* ages, float now, const TrailOffCams& cams, int plane[2]) const;
    void trail_off_box(TrailEnt& t, float now) const;
    struct TrailCache {
        std::unordered_map<std::uint32_t, std::unique_ptr<TrailEnt>> ents;
        std::vector<TrailEnt*> list;          // this list's emitters, in order
        std::vector<std::uint16_t> sig;       // the vertex counts the index list was built for
        std::uint64_t frame = 1;
        bool vb_sent = false, ib_sent = false;   // the buffers hold verts / idx as they are now
        std::vector<b3gfx::Vertex> sent;      // check mode: the vertices last uploaded
        struct Counts { std::uint64_t checked = 0, bad = 0, v_skips = 0, i_skips = 0, pts_eval = 0, pts_kept = 0, copies = 0, in_place = 0; } n;   // (kept by clear())
    };
    TrailCache trail_cache_[5];
    // the type's list from the cache; returns whether the vertices / indices changed since the last upload (`scratch`
    // the caller's: the fxpre helper and the render thread may build two types at once)
    void trails_cached(int ty, const FrameEffects& fx, EffectStats* stats, bool& vdirty, bool& idirty, std::vector<b3asset::TrailVertex>& scratch,
                       const TrailOffCams* off = nullptr);   // (null: none)
    void trails_reference(int ty, const FrameEffects& fx, std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, int* emitters, int* points);
    std::vector<std::uint8_t> txd_;
    std::vector<std::string> preload_names_;   // the warm list being made
    std::size_t preload_at_ = 0;
    bool preload_on_ = false;
    std::map<std::string, b3gfx::TextureId> textures_;
    // the last name a draw looked up and its id (texture() is fixed per name until clear(), which resets these): the
    // per-frame lookups without a std::string and a map walk
    struct TexMemo { char name[32] = {}; std::size_t len = 0; bool valid = false; b3gfx::TextureId id = b3gfx::kNone; };
    b3gfx::TextureId texture_memo(b3gfx::Device& dev, TexMemo& m, const char* name, std::size_t len);
    TexMemo trail_tex_[5], scrape_tex_, spark_tex_, popcorn_tex_[4];
    b3gfx::TextureId shadow_tex_ = b3gfx::kNone;
    b3gfx::BufferId shadow_vb_ = b3gfx::kNone, shadow_ib_ = b3gfx::kNone;
    std::vector<b3gfx::Vertex> verts_;
    std::vector<std::uint32_t> idx_;
    Trail scrape_;                // every scrape strip of the frame (one draw: one texture and state)
    Trail spark_;                 // every spark quad of the frame
    // the spark quads depend only on the tick (its contact effects and camera record), not on the displayed time, so
    // they are built and uploaded once per tick. The key keeps the tick's objects alive (no address reuse).
    struct SparkKey {
        std::shared_ptr<const SparkHistory> history;
        std::shared_ptr<const SparkArrayState> arrays[6];
        std::uint8_t statics[0x10] = {}, d1e31a20[0x10] = {};
        std::uint32_t cam914[4] = {};
        bool valid = false, history_valid = false;
        int level = 3;   // the level the quads were built at
        std::uint32_t half = 0;   // the half step's bits the build was made at (0: the tick's build)
        bool same(const ContactFx& c, const std::uint32_t cam[4], int level, std::uint32_t half = 0) const;
    } spark_key_;
    bool spark_cached_ = false;
    int spark_quads_ = 0;
    struct SparkBuild { std::vector<b3gfx::Vertex> verts; std::vector<std::uint32_t> idx; int quads = 0; bool ok = false;
                        long long us = 0; SparkStats st; };   // the build's time and stats (the line)
    std::future<SparkBuild> spark_job_;   // the worker's build (async_sparks)
    SparkKey spark_job_key_;
    void set_spark_key(SparkKey& k, const ContactFx& c, const std::uint32_t cam[4], int level, std::uint32_t half = 0);
    // the in-between frames' build (its own buffers, key and quads) and this frame's choice
    Trail spark_half_;
    SparkKey spark_half_key_;
    bool spark_half_cached_ = false;
    int spark_half_quads_ = 0;
    bool spark_draw_half_ = false;   // set per frame by sparks_due2_build
    Trail popcorn_;               // every popcorn sprite of the frame (one draw per array)
    // build_popcorn_fast's buffers (B3_POPCORN_FAST), the draws' vector and B3_POPCORN_CHECK's tallies
    PopcornScratch popcorn_scratch_;
    std::vector<PopcornDraw> popcorn_draws_;
    std::uint64_t popcorn_builds_ = 0, popcorn_checked_ = 0, popcorn_bad_ = 0, popcorn_sprites_checked_ = 0;
    void popcorn_totals() const;
    // the started build (popcorn_kick) and its tallies
    int popcorn_build(const FrameEffects& fx, const Camera& game, const Camera& view, bool fast, bool hw);
    static void popcorn_job(void* self);
    struct PopcornKick {
        const FrameEffects* fx = nullptr;
        const Camera* game = nullptr;
        const Camera* view = nullptr;
        bool fast = false, hw = false, on = false;
        int n = 0;
        std::uint64_t ns = 0;
    } pk_;
    struct PopcornKickStats {
        std::uint64_t kicks = 0, helper = 0, taken = 0, dropped = 0, missed = 0, wait_ns = 0, helper_ns = 0, taken_ns = 0, checked = 0, bad = 0;
        // B3NATIVE_POPCORN_SPLIT: arrays built on the helper / here; the sprites by array; the join's time
        std::uint64_t split_builds = 0, arrays_helper = 0, arrays_here = 0, sprites[4] = {}, join_ns = 0, here_ns = 0;
    } pks_;
    // B3NATIVE_POPCORN_SPLIT, default 1 with the helper and B3_POPCORN_FAST: the kicked build split by array
    struct PopcornPart {
        std::vector<b3gfx::Vertex> verts;
        std::vector<std::uint32_t> idx;
        std::vector<PopcornDraw> draws;
        int n = 0;
    };
    PopcornPart pparts_[4];
    PopcornScratch popcorn_scratch_h_;   // the helper's
    struct MovableAtomic {   // (Effects is swapped: View::swap_view2; only while no build is started)
        std::atomic<int> v{0};
        MovableAtomic() = default;
        MovableAtomic(MovableAtomic&& o) noexcept : v(o.v.load(std::memory_order_relaxed)) {}
        MovableAtomic& operator=(MovableAtomic&& o) noexcept { v.store(o.v.load(std::memory_order_relaxed), std::memory_order_relaxed); return *this; }
    };
    MovableAtomic psplit_next_;
    int psplit_order_[4] = {0, 1, 2, 3};
    bool psplit_on_ = false;
    int psplit_last_[4] = {};
    MovableAtomic psplit_helper_arrays_;
    void popcorn_split_claim(bool helper);
    static void popcorn_split_job(void* self);
    void popcorn_kick_log(bool at_exit) const;
    // B3NATIVE_POPCORN_DIRECT=1, default 0; effects.cpp draw_popcorn: a split build's four arrays queued straight from
    // pparts_
    struct PopcornDirectStats {
        std::uint64_t splits = 0, builds = 0, direct = 0, fallback = 0, wait_ns = 0, here_ns = 0, write_ns = 0, checked = 0, bad = 0, waited_only = 0;
    } pds_;
    void popcorn_join_parts();
    void popcorn_direct_log(bool at_exit) const;
    // CRASH60 WP-A POPCORN-GPU (B3NATIVE_POPCORN_GPU, Vita only, default 0; NOT exact, user option).
    struct PopcornGpuState {
        std::shared_ptr<const PopcornArrayState> key[4];   // the packed arrays (held: the identity cannot be reused)
        int level = -1;
        bool packed = false;
        float now_lo = 0, now_hi = 0;   // the frames' `now` the pack serves
        std::uint32_t first[4] = {}, count[4] = {};   // sprites per array in the packed buffer
        std::uint32_t slots_cap = 0;   // the packed slots' capacity (the arrays' capacities, for the line)
        std::vector<b3gfx::Vertex> verts;
        b3gfx::BufferId vb = b3gfx::kNone, ib = b3gfx::kNone;
        std::size_t ib_sprites = 0;   // the quad index buffer's sprites (grown only)
        std::uint64_t packs = 0, pack_ns = 0, pack_bytes = 0, pack_sprites = 0, frames = 0, draws = 0, dev_off = 0;
        std::uint64_t pack_cpu_ns = 0;   // the packs' thread CPU (the Vita's runClocks; 0 elsewhere)
        // the check (=2)
        PopcornScratch chk_scratch;
        std::uint64_t checks = 0, chk_sprites = 0, set_diff = 0, set_edge = 0, col_diff = 0, st_diff = 0;
        int col_max = 0;
        double err_max = 0;
    } pg_;
    bool pg_dev_ok_ = false;   // the device draws kPopcornGpu (set by draw_popcorn; popcorn_kick stays off then)
    // B3NATIVE_POPCORN_GPU_KICK=1|2, default 0; with POPCORN_GPU 1 and the device's popcorn_v: draw_list's main
    // popcorn_kick
    struct PopcornGpuKick {
        bool on = false;
        const FrameEffects* fx = nullptr;
        std::shared_ptr<const PopcornArrayState> key[4];
        float now = 0, w = 0;
        int level = -1;
        std::vector<b3gfx::Vertex> verts, chk;
        std::uint32_t first[4] = {}, count[4] = {}, slots_cap = 0, total = 0;
        std::uint64_t ns = 0;   // the job's pack
        std::uint64_t kicks = 0, used = 0, taken = 0, dropped = 0, missed = 0, wait_ns = 0, job_ns = 0, checked = 0, bad = 0;
    } pgk_;
    bool pg_same(const FrameEffects& fx) const;   // pg_ already serves this frame (no pack)
    void popcorn_gpu_kick(const FrameEffects& fx);
    static void popcorn_gpu_kick_job(void* self);
    bool popcorn_gpu_kick_join(const FrameEffects& fx, float w, std::uint32_t& total);   // true: the helper's pack is pg_'s now
    void popcorn_gpu_kick_settle();
    void popcorn_emit(b3gfx::Device& dev, std::vector<b3gfx::DrawItem>& out);   // popcorn_.vb / ib + popcorn_draws_ as items
    void draw_popcorn_gpu(b3gfx::Device& dev, const FrameEffects& fx, const Camera& game, const Camera& view, std::vector<b3gfx::DrawItem>& out,
                          EffectStats* stats);
    void popcorn_gpu_check(const FrameEffects& fx, const Camera& game, const Camera& view);
    void popcorn_gpu_log(bool at_exit) const;
    // B3NATIVE_FX_DUE_STALE=1, default 0; NOT exact: while the player's crash flag is set (b3live/audio_scene.h)
    struct FxStale {
        std::uint64_t part_old = 0, part_last = 0, part_here = 0, spark_old = 0, spark_last = 0, spark_here = 0, pop_last = 0, pop_here = 0;
        int part_run = 0, spark_run = 0, pop_run = 0;
        std::uint64_t frames = 0;
    } fxs_;
    bool fx_stale_allowed(int run) const;
    void fx_stale_log(bool at_exit) const;
    // B3NATIVE_FX_PRIO_CRASH=<step>, default 0 off: while the player's crash flag is set, the popcorn / sparks /
    // particles helpers run at the render thread's priority + step (fxworker.h SideWorker::crash_prio)
    void fx_prio_crash();
    // the particle quads depend on the tick only (its captured arrays and camera record), so they are built and
    // uploaded once per tick; the key keeps the tick's objects alive
    Trail particle_;                      // staging (verts / idx) of the tick's build
    b3gfx::BufferId particle_ident_ = b3gfx::kNone;   // 0, 1, 2 ...: the index buffer the flat
    std::size_t particle_ident_n_ = 0;
    std::vector<b3gfx::Vertex> particle_flat_;
    std::uint64_t flat_checked_ = 0, flat_bad_ = 0;   // r9C: B3_PARTICLE_FLAT_CHECK
    std::vector<b3gfx::Vertex> particle_spare_;   // r9C: the last staging vector, handed to the next build to fill
    b3asset::ParticleVu particle_vu_;
    std::shared_ptr<const std::vector<std::uint8_t>> particle_prog_;
    struct ParticleKey {
        std::shared_ptr<const ParticleArrayState> arrays[24];
        std::shared_ptr<const std::array<std::uint8_t, 0x230>> cam;
        bool valid = false, crash = false, skip = false;
        int smoke = 3, debris = 3;
        std::uint32_t dt = 0;   // the time added to the arrays' update time (float bits; 0: the tick's own build)
    } particle_key_;
    ParticleKey particle_job_key_;        // the key the running worker build is for (async_sparks)
    struct ParticleBuild {
        std::vector<b3gfx::Vertex> verts;
        std::vector<std::uint32_t> idx;
        std::vector<ParticleDraw> draws;
        ParticleBuildStats stats;
        long long us = 0;
        bool ok = false;
        // r9C (B3_PARTICLE_FLAT_JOB, default 1): the triangles expanded in index order (one Vertex per index) by the
        // build itself, i.e. on the worker; apply swaps it in
        std::vector<b3gfx::Vertex> flat;
        bool flat_done = false;
        bool cancelled = false;   // stale before it started (not run)
        // RACE-60 crash windows (c) (sparks.h B3VITA_FX_TRIM_VERIFY): `flat` holds each draw's trimmed triangles
        // followed by the same triangles untrimmed (draws[i].first: the trimmed run; + count: the untrimmed one)
        bool verify = false;
    };
    std::future<ParticleBuild> particle_job_;
    // the builds started ahead on the fx worker, by key (ParticleKey::dt: the in-between build's)
    struct P60Job { ParticleKey key; std::future<ParticleBuild> fut; bool stale = false; std::shared_ptr<std::atomic<bool>> cancel; };
    std::vector<P60Job> p60_jobs_;
    std::uint64_t p60_frame_ = 0, p60_between_at_ = 0;   // frames drawn; the last in-between frame
    struct P60Stats {
        std::uint64_t frames = 0, tick = 0, between = 0, stale = 0, builds = 0, builds_half = 0, prefetched = 0, dropped = 0,
                      late = 0, waited = 0, applied = 0;
        std::uint64_t cancelled = 0, skipped_half = 0;   // stale builds not run; half-step builds not started
        long long build_us = 0, build_us_max = 0, wait_us = 0, wait_us_max = 0, apply_us = 0;
    } p60_, p60_last_;
    // the drawn particles' freshness (async_sparks): `seq` counts the frames' particle states (a new key), a build
    // carries the seq of the state it was made from and its inputs' time
    struct PlayFresh {
        bool have_last = false;
        ParticleKey last_want;
        std::uint64_t seq = 0, job_seq = 0, job_ns = 0, drawn_seq = 0, drawn_ns = 0;
        bool drawn = false;
        std::uint64_t frames = 0, taken = 0, ahead_builds = 0, old3 = 0;
        long long build_us = 0, build_us_max = 0;
        std::vector<float> behind, age_ms, wait_ms;
        std::uint64_t due_kicked = 0, due_helper = 0, due_back = 0, due_late = 0, due_stale = 0, due_wait_ns = 0, due_wait_max = 0, due_here_ns = 0;
    } fresh_;
    // the helper's one job (heap: its address is the kicked argument)
    struct DueJob {
        Effects* self = nullptr;
        bool on = false;          // kicked, not joined yet
        ParticleKey key;
        ContactFx cc;
        bool crash = false;
        int smoke = 3, debris = 3;
        std::uint64_t ns = 0;     // when kicked (its inputs' time)
        std::vector<b3gfx::Vertex> spare;
        ParticleBuild out;
    };
    std::unique_ptr<DueJob> due_;
    // its calls and kicks ("[b3live] RACE-60 WP-2 fx early kick" every 1800 calls, at exit)
    struct FxEarlyStats {
        std::uint64_t calls = 0, part_kicks = 0, part_busy = 0, part_drawn = 0, spark_kicks = 0, spark_busy = 0, spark_drawn = 0, spark_held = 0;
        // B3NATIVE_FX_EARLY_RETAKE: another tick's job taken back unstarted / dropped finished / left running (started)
        std::uint64_t part_back = 0, part_done = 0, part_running = 0, spark_back = 0, spark_done = 0, spark_running = 0;
    } fek_;
    void fx_early_log(bool at_exit) const;
    // their tallies and state
    struct SixtyOptStats {
        std::uint64_t calls = 0, spark_kicks = 0, spark_busy = 0, spark_have = 0, spark_none = 0;
        std::uint64_t part_kicks = 0, part_busy = 0, part_have = 0, part_none = 0;
    } sfk_;
    void feed_kick_log(bool at_exit) const;
    // B3NATIVE_FX_CRASH_SKID=1|2, default 0; user option, NOT exact: the picture only: while lowered the skid marks
    // (trails) are off too (2: the scrapes as well), restored with the sparks / debris after the hold
    struct CrashLevels {
        bool lowered = false;
        bool base_t = true, base_sc = true, skid_low = false;
        int base_s = 3, base_p = 3, set_s = 3, set_p = 3;   // the setting before lowering, the levels set
        int hold = 0;                                       // ticks without the flag while lowered
        std::uint64_t last_vb = ~0ull;                      // the last tick counted
        std::uint64_t frames = 0, frames_low = 0, lowers = 0, restores = 0;
    } fcl_;
    static void due_run(void* p);
    bool particles_due_draw(const FrameEffects& fx, const ParticleKey& want, const ContactFx& c, bool crash, int smoke_lv, int debris_lv,
                            const std::function<void(ParticleBuild&)>& apply);
    void play_fresh_frame(const ParticleKey& want);
    void play_fresh_line();
    void particles60_draw(b3gfx::Device& dev, const FrameEffects& fx, const ParticleKey& want, const ParticleTickIn& cur, int smoke_lv,
                          int debris_lv, const std::function<void(ParticleBuild&)>& apply);
    bool particles60_ensure(const ParticleTickIn& in, float dt, int smoke_lv, int debris_lv, bool prefetch);
    void particles60_log(bool at_exit);
    static ParticleKey particle_key_of(const ParticleTickIn& in, int smoke_lv, int debris_lv, float dt);
    static bool particle_key_same(const ParticleKey& a, const ParticleKey& b, bool with_dt = true);
    static ParticleBuild particle_build(const ContactFx& cc, bool crash, int smoke_lv, int debris_lv, b3asset::ParticleVu* vu,
                                        std::vector<b3gfx::Vertex>&& spare, float time_add);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> particle_ranges_;
    struct PDraw { std::string texture; std::uint64_t alpha = 0, test = 0; std::uint32_t first = 0, count = 0;
                   b3gfx::TextureId tex = b3gfx::kNone; bool tex_set = false;   // texture(texture), once
                   bool alt = false; };   // a verify build's draw (DrawItem::fx_alt on its next frame)
    std::vector<PDraw> particle_draws_;
    int particle_prims_ = 0;
    // RACE-60 crash windows (c) (B3VITA_FX_FILL / B3VITA_FX_TRIM): the drawn build's fill, its arrays' textures
    ParticleFill particle_fill_;
    std::string particle_fill_tex_[b3asset::kParticleArrays];
    void fx_fill_frame(bool crash);
    // B3VITA_FX_SMOKE_CAP: the drawn build's cap counts, a line every 300 particle frames
    FxCapStats particle_cap_;
    void fx_cap_frame(bool crash);
    Trail flash_;                // the explosion flash's quad
    Trail headlight_;             // night mode's headlight pools
    // dlworld fix 2 (fxworker.h): the persistent worker the async builds run on (made on first use). Last member:
    // destroyed (joined, its queue run) before the state it uses.
    std::unique_ptr<FxWorker> fx_worker_;
    FxWorker* fx_worker();
    // the popcorn helper (made on first use; destroyed first: nothing is pending outside draw_list)
    std::unique_ptr<SideWorker> popcorn_helper_;
    std::unique_ptr<SideWorker> due_helper_;   // destroyed before due_ (declared after it)
    // the helper's one job (heap: its address is the kicked argument), its tallies and the delay line's state; the
    // helper declared after the job (destroyed first)
    struct SparkDueReq {
        SparkKey key;
        ContactFx cc;
        std::uint32_t cam[4] = {};
        int level = 3;
        long long us = 0;          // the build's time (where it ran)
        SparkBuild out;
        bool built = false;
    };
    struct SparkDueJob {
        bool on = false;           // kicked, not joined yet
        int n = 1;                 // the requests the job runs (1 or 2)
        SparkDueReq req[2];
        // the job runs req[first .. n) (first 0 but on the A3 path); done_n counts the requests of the run finished
        // (the helper's release after each one's out is written; set to 0 before a kick)
        int first = 0;
        std::atomic<int> done_n{0};
    };
    std::unique_ptr<SparkDueJob> spark_due_;
    std::unique_ptr<SideWorker> spark_helper_;
    static void spark_due_one(SparkDueReq& r);
    static void spark_due_run(void* p);
    void sparks_apply(b3gfx::Device& dev, SparkBuild& b, const SparkKey& key);
    void sparks_due_build(b3gfx::Device& dev, const FrameEffects& fx, const ContactFx& c);
    // the reworked due path (sparks_due with the cut on), its sized upload and its tallies (the "[b3live] SPARKS-2 due
    // " line, with the SPARKS-1 line; the window's counts restart with it)
    void sparks_due2_build(b3gfx::Device& dev, const FrameEffects& fx, const ContactFx& c);
    // (`t` spark_ or spark_half_, with its sized counts; `what` names it in the grow line)
    void sparks_upload_sized(b3gfx::Device& dev, Trail& t, std::size_t& vcap, std::size_t& icap, const char* what);
    // the in-between frame's half build, the job's kick with it, the apply, the check and the line
    void sparks60_between(b3gfx::Device& dev, const FrameEffects& fx, const ContactFx& c, std::uint32_t hb);
    void sparks60_kick(const FrameEffects& fx, const ContactFx& c, std::uint32_t hb, bool tick_frame);
    void sparks_half_apply(b3gfx::Device& dev, SparkDueReq& r, const ContactFx& c, const std::uint32_t cam[4]);
    void sparks60_check(const ContactFx& c, const std::uint32_t cam[4], std::uint32_t hb, const Trail& t, bool ok);
    void sparks60_line(bool at_exit);
    struct Sparks60 {
        std::uint64_t between = 0;      // in-between frames (particle_between) on the A3 path
        std::uint64_t drawn = 0;        // ... drawing the half build (the rest held the tick's)
        std::uint64_t current = 0;      // ... whose half build was applied by an earlier frame of the tick
        std::uint64_t ready = 0;        // ... taking it built already (a joined job's)
        std::uint64_t early = 0;        // ... taking it from a job still running its other request (done_n)
        std::uint64_t joined = 0, join_ns = 0, join_max = 0;   // ... waiting for the running job (bounded by the WAIT_US)
        std::uint64_t back = 0, back_ns = 0;   // ... taking it back unstarted and building it here
        std::uint64_t rekick = 0;
        std::uint64_t here = 0, here_ns = 0;   // ... built here with no helper
        std::uint64_t held_wait = 0;    // held: the job not done within the WAIT_US
        std::uint64_t held_none = 0;    // held: no job held it (kicked now for the tick's later frames)
        std::uint64_t held_zero = 0;    // held: h = 0 (a held clock) or no whole history
        std::uint64_t kicked = 0, skipped = 0;   // half requests kicked; tick frames not kicking one
        std::uint64_t dropped = 0;      // built half requests never drawn (dropped at a kick)
        std::uint64_t builds = 0, build_us = 0, build_us_max = 0, quads_sum = 0, quads_max = 0, vis_max = 0;   // half builds applied
        std::uint64_t checked_tick = 0, bad_tick = 0, checked_half = 0, bad_half = 0;   // B3_SPARK_HALF_CHECK (kept across windows)
        // kept across windows
        std::uint64_t frame = 0, last_between = 0;
        bool any_between = false;
        std::size_t vcap = 0, icap = 0;   // the half buffers' sized counts (as s2a_'s)
    } s60_;
    void sparks_due2_line(bool at_exit);
    struct SparkDue2 {
        std::uint64_t ready = 0;       // a frame's tick found among the built requests (no join)
        std::uint64_t stale_max = 0;   // ns: the longest stale job's take-back / wait (the sum: sdl_.stale_ns)
        std::uint64_t dropped = 0;     // built requests never drawn (dropped at a kick)
        std::uint64_t two = 0;         // jobs kicked with two requests
        std::uint64_t gap = 0;         // tick frames with no next tick to start (spark_next invalid: caught up)
        std::uint64_t gap_late = 0;    // ... whose next tick a later frame of the tick started after all
        std::uint64_t gap_here = 0;    // ... whose next tick was then built here (none started for it)
        std::uint64_t uploads = 0, upload_bytes = 0;   // the spark buffer writes
        // kept across windows
        std::uint64_t grows = 0, grow_bytes = 0;   // padded (grow) uploads since the start, their bytes
        bool gap_open = false;         // the drawn tick's frames have not started a next tick yet
        std::size_t vcap = 0, icap = 0;   // the vertex / index counts the spark buffers were sized to
    } s2a_;
    void sparks_delay_frame(const FrameEffects& fx, const ContactFx& c);
    void sparks_delay_line(bool at_exit);
    // the "[b3live] SPARKS-2" line (B3NATIVE_SPARKS2_LINE=1, or on with B3NATIVE_SPARKS_CUT=1), every path, every 600
    // frames and at exit (in the live window with the SPARKS-1 line): spawn -> first drawn VBlanks (live window)
    struct Sparks2 {
        std::uint64_t frames = 0, builds = 0, here = 0, here_ns = 0, quads_sum = 0, quads_max = 0, vis_sum = 0, vis_max = 0,
                      work = 0, kept = 0, upload = 0, upload_max = 0, peaks = 0, behind = 0, behind_seen = 0, ends = 0, relit = 0;
        double behind_ms_sum = 0, behind_ms_max = 0;
        std::vector<float> build_ms, lag_vb, lag_ms, lag_game;   // at most 4096 each a window
        // kept across windows
        bool live_prev = false, end_pending = false;
        float end_t = 0;
        bool end_t_ok = false;
        std::uint32_t end_vb = 0;
        std::uint64_t end_ns = 0;
        std::size_t peak_verts = 0;
    } s2_;
    static bool sparks2_on();
    void sparks2_build(const SparkStats& st, long long us, bool ok, bool here);
    void sparks2_frame(const FrameEffects& fx, const ContactFx& c);
    void sparks2_line(bool at_exit);
    struct SparkDelay {
        std::uint64_t frames = 0, kicked = 0, helper = 0, back = 0, here = 0, stale = 0, wait_ns = 0, wait_max = 0, here_ns = 0,
                      builds = 0, build_us = 0, build_us_max = 0, events = 0;   // builds: drawn (every path); build_us: due builds
        std::uint64_t stale_ns = 0;        // the stale job's take-back / wait (sparks_due)
        bool have_seen = false;            // the newest last-spawn time seen in a frame's tick
        float seen = 0;
        bool pending = false;              // a spawn seen and not drawn yet
        float pend_t = 0;                  // its time
        std::uint32_t pend_vb = 0;         // the VBlank of the tick that first held it
        std::uint64_t pend_ns = 0;
        std::vector<float> vb, ms;         // spawn VBlank -> first drawn VBlank; ms from its tick's first frame
    } sdl_;
    // ---- the pre-fog builds' inputs, results and tallies ----
    struct PreFogIn {
        const std::vector<Vehicle>* vehicles = nullptr;
        const FrameEffects* fx = nullptr;
        const std::vector<float>* fades = nullptr;        // draw()'s (the shadows')
        const std::vector<float>* light_fades = nullptr;  // draw_headlights()'s
        bool draw_on = false, lights = false;
        bool shadows = true, trails = true, scrapes = true, particles = true;   // the settings at the kick
        float shape[4] = {}, colour[3] = {};
        unsigned epoch = 0;
        const TrailOffCams* off = nullptr;   // DT-CUT2 #5: the skid marks' cameras (null: none known, nothing skipped)
    };
    struct PreFogOut {
        bool valid = false, effects = false, scrape = false;   // draw()'s three early returns, as they decide (prefog_gates)
        bool trail_built[5] = {}, vdirty[5] = {}, idirty[5] = {};
        // the counts by part (each part writes its own: the helper and the render thread may build two parts at once)
        EffectStats shadow_st, trail_st[5], scrape_st;
    };
    struct PreFog {
        PreFogIn in;
        PreFogOut out;
        bool on = false;          // kicked, not joined
        bool joined = false;      // joined: out / headlight_ hold the build for `in`
        bool lights_done = false; // the job built headlight_ for in.lights
        bool helper = false;      // the helper built a part of it (not taken back)
        std::uint64_t ns = 0;     // the helper's time
        MovableAtomic next;       // the next part to claim (prefog_claim)
        MovableAtomic helper_parts;
    } pf_;
    struct PreFogStats {
        std::uint64_t kicks = 0, helper = 0, taken = 0, missed = 0, refused = 0, wait_ns = 0, helper_ns = 0, taken_ns = 0;
        std::uint64_t checked = 0, bad = 0, lights_used = 0, draws_used = 0, parts_helper = 0, parts_here = 0;
    } pfs_;
    // the vertex half of draw() (no device call) in parts: 0 the shadows into verts_ / idx_, 1 + ty skid-mark type ty
    // into trail_[ty] (and its upload flags; without the trail cache part 1 builds every type)
    static constexpr int kPreFogParts = 8;
    static void prefog_gates(const PreFogIn& in, PreFogOut& o);
    void prefog_part(int k, const PreFogIn& in, PreFogOut& o, bool* lights_done, std::vector<b3asset::TrailVertex>& scratch);
    void prefog_claim(bool helper);
    std::vector<b3asset::TrailVertex> trail_scratch_h_;   // the helper's
    static void prefog_job(void* self);
    void prefog_join();
    void prefog_check(const PreFogIn& in, const PreFogOut& o);
    void prefog_log(bool at_exit) const;
    static void shadow_strips(const PreFogIn& in, std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx);
    static void scrape_strips(const ContactFx& c, std::vector<b3gfx::Vertex>& verts, std::vector<std::uint32_t>& idx, EffectStats* st);
    static void headlight_quads(const std::vector<Vehicle>& vehicles, const float shape[4], const float colour[3], const std::vector<float>* fades,
                                Trail& h);
    // the pre-fog helper (made on first use; destroyed first: nothing is pending outside draw_list)
    std::unique_ptr<SideWorker> fxpre_helper_;
};

}  // namespace b3replay

#endif
