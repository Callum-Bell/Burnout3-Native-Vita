#include "live.h"
#include "b3gfx/batch.h"  // B3_CARPAL_CHECK

#if defined(__GLIBC__) || defined(__vita__)
#include <malloc.h>
#endif
#include "b3gfx/perf.h"
#include "b3gfx/rmark.h"
#include "b3gfx/frames_auto.h"
#include "perfbisect.h"           // B3_PERF_BISECT
#include "b3port/trigger_rumble.h"   // issue #16
#include "b3live/fe_cores.h"
#include "b3live/wake.h"
#include "b3live/longframe.h"   // the loop's share of each long frame (B3VITA_LONGFRAME)
#include "b3live/audio_scene.h"   // the player's crash flag for B3VITA_LOOP_BINS
#include "b3live/sync_tag.h"   // the synced device calls by caller (B3NATIVE_RENDER_PIPE_SYNC_TAG)
#include "b3live/loop_stall.h"   // the loop stall finder (B3NATIVE_LOOP_STALL_MS)
#include "b3live/longflip.h"   // the long-flip line's render passes (B3VITA_LONGFLIP)
#include "b3live/memlog_quiet.h"   // DT-CUT2 #2: the race-on-screen flag (B3NATIVE_MEMLOG_QUIET)
#include "b3port/app_icon.h"   // the built-in window icon
#include "b3port/user_dir.h"   // portable mode: the user data folder
#include "clock.h"
#include "motion_stats.h"   // the window run's motion summary
#include "pace1.h"          // the frames' display VBlanks, the 60 / 30 lock, the pacing line
#include "fastforward.h"   // FAST LOADING's display rule
#include "game_behind.h"   // the frame limit while the game is behind real time
#include "b3live/hud_prewarm.h"
#include <unordered_set>
#include "nativeaudio.h"
#include "nativepad.h"
#include "pcpage.h"     // PC SETTINGS
#include "photomode.h"  // photo mode
#include "garagecam.h"  // the car pages' view round the car
#include "orbitcam.h"   // the race chase camera round the car
#include "finishcam.h"  // the set pieces after the finish
#include "replaycams.h" // the replay viewer's angles
#include "ghost.h"      // Time Attack ghosts
#include "records.h"    // where ghosts and best times go
#include "speedrun.h"   // the speedrun timer
#include "speedrunpanel.h"
#include "menumouse.h"  // the mouse in the game's menus
#include "carlook.h"
#include "carlookpanel.h"
#include "tuneconsole.h"   // the tuning console's F9 overlay
#include "warmcache.h"     // the warm-up list
#include "racetime.h"      // the track page's DAY / NIGHT label
#include "paintsel.h"      // the PAINT prompt on SELECT CAR
#include "crashhold.h"     // CRASH CAMERA Off (drawn only)
#include "renderpipe.h"    // the two-stage render pipeline (B3NATIVE_RENDER_PIPE)
#include "hybrid.h"        // whole in-between frames or the reprojection (B3NATIVE_SIXTY_HYBRID)
#include "framerate.h"     // the race's FRAME RATE 60 (Auto) / 30 (B3NATIVE_FRAMERATE, the Vita's row)
#include "b3live/route_hint.h"   // B3NATIVE_ROUTE_EARLY
#include "loadarena.h"         // B3NATIVE_LOAD_ARENA: the route load's buffers out of the heap
#include "present_cars.h"      // B3NATIVE_PRESENT_CARS (the drawn race cars' second difference; log only)
#if defined(__vita__)
// vita_main.cpp, B3VITA_MEM_CENSUS: a memory census at the meter's next heartbeat (nothing without the census)
extern "C" void b3vita_mem_census_mark(const char* where) __attribute__((weak));
// vita_main.cpp: newlib's heap walked under its lock (out[0..7]: arena, in use, free inside, free chunks, top, the
// largest free chunk, headroom = never reached + the largest, 1 when the walk stopped early); 0: no walk
extern "C" int b3vita_heap_frag(unsigned long long* out) __attribute__((weak));
// OWN-C2.1 (vita_render_live.cpp, B3NATIVE_PAGE_LATCH): the controls read on this thread for PC SETTINGS while it is up
extern "C" void b3vita_page_pad_peek() __attribute__((weak));
#include <psp2/kernel/threadmgr.h>   // the car scan worker's priority
#include <psp2/kernel/sysmem.h>      // sceKernelGetFreeMemorySize (B3NATIVE_HUD_WARM_FREE_MB)
#endif
#include "b3live/boot_screen.h"   // the boot's LOADING band (the boot hold and the boot frame)
#include "b3asset/discfs.h"     // the hint's route folder

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "b3asset/hdpack.h"   // hd_report after a route load
#include "b3asset/png.h"
#include "fpspanel.h"
#include "skiphint.h"
#include "modoverlay.h"   // the code mods' 2D
#include "notice.h"
#include "b3report/bug_report.h"   // test builds: F10's bug report
#include "b3report/sysinfo.h"
#include "b3report/version.h"
#include "pcsettings.h"

namespace b3replay {

namespace {
// FRAME RATE LIMIT with Auto resolved for this PC's logical processors; the first time Auto holds to 60, the log says
// why
int frame_cap_in_effect(int frame_cap) {
#if defined(__vita__)
    // the Vita: Auto is no limit (as the frame cap before 1.4.0's Auto; its present modes and vsync pace it)
    if (frame_cap == b3settings::kFrameCapAuto) return 0;
#endif
    static const int cpus = int(std::thread::hardware_concurrency());
    const int cap = b3settings::effective_frame_cap(frame_cap, cpus);
    static bool told = false;
    if (frame_cap == b3settings::kFrameCapAuto && cap > 0 && !told) {
        told = true;
        std::printf("[b3settings] FRAME RATE LIMIT Auto: %d (a processor of %d threads: the game's own work keeps the rest of it)\n", cap, cpus);
    }
    return cap;
}
}  // namespace
namespace {
// diagnostics, B3_PAYLOAD_SHOT=<metres>: a camera `dist` from the vehicle with payload objects nearest the game's
// camera, beside and above it
bool payload_camera(const Frame& f, float dist, Camera& out, int* variant = nullptr, int* pieces = nullptr,
                    const std::function<bool(const Vehicle&)>& pick = nullptr, float* piece0 = nullptr) {
    if (!(dist > 0)) dist = 14.0f;
    const Vehicle* best = nullptr;
    float bd = 1e30f;
    for (const Vehicle& v : f.vehicles) {
        if (pick ? !pick(v) : v.npay <= 0) continue;
        float d = 0;
        for (int k = 0; k < 3; ++k) d += (v.main.r[3][k] - f.cam.m.r[3][k]) * (v.main.r[3][k] - f.cam.m.r[3][k]);
        if (d < bd) { bd = d; best = &v; }
    }
    if (!best) return false;
    if (variant) *variant = best->pay_variant;
    if (pieces) *pieces = best->npay;
    if (piece0)   // the first 4 pieces' world positions (as View::vehicle_draws places them)
        for (int i = 0; i < 4 && i < best->npay; ++i) {
            const Mat34 w = best->pay_released ? best->pay[i] : mul(best->pay[i], best->main);
            for (int k = 0; k < 3; ++k) piece0[3 * i + k] = w.r[3][k];
        }
    const Mat34& m = best->main;
    float tgt[3], eye[3], at[3], right[3], up[3];
    for (int k = 0; k < 3; ++k) {
        tgt[k] = m.r[3][k] + m.r[1][k] * 1.5f;
        eye[k] = tgt[k] + m.r[0][k] * 0.75f * dist + m.r[2][k] * 0.35f * dist + (k == 1 ? 0.45f * dist : 0.0f);
        at[k] = tgt[k] - eye[k];
    }
    auto norm = [](float* v) { const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); if (l > 0) for (int k = 0; k < 3; ++k) v[k] /= l; };
    norm(at);
    right[0] = at[2], right[1] = 0, right[2] = -at[0];   // (0, 1, 0) x at
    norm(right);
    up[0] = at[1] * right[2] - at[2] * right[1], up[1] = at[2] * right[0] - at[0] * right[2], up[2] = at[0] * right[1] - at[1] * right[0];
    out = f.cam;
    for (int k = 0; k < 3; ++k) out.m.r[0][k] = right[k], out.m.r[1][k] = up[k], out.m.r[2][k] = at[k], out.m.r[3][k] = eye[k];
    return true;
}
}  // namespace

namespace {

// (LiveFeed itself, with its tick window and segment gap: livefeed.cpp)
constexpr std::size_t kRouteTicks = 30;        // race ticks before the route is matched (camera samples)
constexpr std::size_t kRescoreTicks = 600;     // matched once more with 10 s of samples (V1 / V2 share size and units)

// The current segment's kept ticks as a timeline (frames never blend across segments).
struct SegTicks : Timeline {
    const LiveFeed& f;
    std::size_t lo, hi;
    SegTicks(const LiveFeed& feed, std::size_t a, std::size_t b) : f(feed), lo(a), hi(b) {}
    std::size_t first() const override { return lo; }
    std::size_t last() const override { return hi; }
    const Tick& at(std::size_t i) const override { return f.at(i); }
};

struct FeedIndex {   // route_samples' accessor
    const LiveFeed& f;
    const Tick& operator[](std::size_t i) const { return f.at(i); }
};

// DT-CUT2 #4 / #1 (LiveScene::race_frame): B3NATIVE_FRAME_INTO / B3NATIVE_FRAME_INPLACE (1 or 2, else 0), read once; a
// banner line when on
int dtcut2_switch(const char* name, int which) {
    const char* e = std::getenv(name);
    const int v = e && *e ? std::atoi(e) : 0;
    const int r = v == 1 || v == 2 ? v : 0;
    if (r && which == 0)
        std::printf("[b3live] DT-CUT2 frame into (B3NATIVE_FRAME_INTO %d): the race slots' Frame built in place (its vectors' storage kept, "
                    "each Vehicle assigned over the slot's last one)%s\n", r, r == 2 ? "; =2: also built by frame_at and compared field by "
                    "field (frame_at's used)" : "");
    if (r && which == 1)
        std::printf("[b3live] DT-CUT2 frame inplace (B3NATIVE_FRAME_INPLACE %d): a race slot's Frame of the same tick made again in place "
                    "(alpha, cameras, lerps, lights, vanishing cars), on a miss built as FRAME_INTO says%s\n", r,
                    r == 2 ? "; =2: every reused pass also built by frame_at and compared field by field (frame_at's used)" : "");
    if (r) std::fflush(stdout);
    return r;
}
int frame_into_mode() {
    static const int m = dtcut2_switch("B3NATIVE_FRAME_INTO", 0);
    return m;
}
int frame_inplace_mode() {
    static const int m = dtcut2_switch("B3NATIVE_FRAME_INPLACE", 1);
    return m;
}

// The view of the live session: loads the route of each race as it appears (and again if 10 s of samples choose
// another), cars on first sight (View::car_scene).
struct LiveScene {
    const LiveOptions& o;
    LiveFeed feed;
    View view;
    std::uint64_t matched_seg = 0;
    bool rescored = false;
    double load_ms_total = 0;
    int loads = 0;

    ~LiveScene() { view.cars_join(); mret_report("the end"); OrbitCam::instance().set_rays_source(nullptr); ReplayCams::instance().set_rays_source(nullptr); ReplayCams::instance().set_on_playing(nullptr); }
    explicit LiveScene(const LiveOptions& opt) : o(opt), feed(opt.name) {
        feed.inproc = o.inproc;
        lead_max = o.latency == "low" ? 1.25 * std::clamp(o.lead, 0.0, 1.0) : 0.0;   // clock.h step_sched's reach
        // the route's walls for the orbit camera (B3_ORBITCAM_NO_COLLIDE=1, checks: none)
        OrbitCam::instance().set_rays_source([this]() -> std::shared_ptr<const TrackRays> {
            static const bool no_walls = [] { const char* e = std::getenv("B3_ORBITCAM_NO_COLLIDE"); return e && *e == '1'; }();
            return no_walls ? nullptr : view.track_rays_shared();
        });
        ReplayCams::instance().set_rays_source([this]() -> std::shared_ptr<const TrackRays> { return view.track_rays_shared(); });   // replaycams
        ReplayCams::instance().set_on_playing([](bool on) { PhotoMode::instance().set_live_ok(on); });
        view.game = o.game;
        const std::uint64_t boot_t0 = b3live::now_ns();   // the stage's parts timed (log only)
        FinishCam::instance().load(o.game);   // the set pieces' offsets from the disc's VDB.XML
        boot_vdb_ms = double(b3live::now_ns() - boot_t0) * 1e-6;
        view.car_lod = o.car_lod;
        view.show_effects = o.effects;
        view.show_coronas = o.coronas;
        view.show_particles = o.particles;
        view.show_sun = o.sun;
        view.sun_occlusion = o.sun_test;
        view.show_blur = o.blur;
        view.radial_undecided = o.blur_radial;
        view.show_bloom = o.bloom;
        view.radial_scale = o.radial_scale;
        view.post_game = o.post_game;
        view.show_hud = o.hud;
        view.show_movies = o.movies;
        view.show_room = o.room;
        view.room_reflection = o.reflection;
        view.room_shadow = o.fe_shadow;
        view.show_globe = o.globe;
        view.room_env = o.room_env;
        view.hud_wide = o.hud_wide;
        view.fe_layout = o.fe_layout;
        view.movie_fill = o.movie_fill;
        view.whole_track = o.whole_track;
        if (const char* e = std::getenv("B3_TRACK_LOD60"); e && *e) view.lod60 = std::atoi(e);   // gpu9: forced (shots); the loops set their default
        view.hud_sharp = o.hud_sharp;
        view.hud_reproject = o.hud_reproject;
        const std::uint64_t boot_t1 = b3live::now_ns();
        // Lines: "[b3live] BOOT-3 car scan done on a worker ..." and "... joined ...".
        static const bool scan_async = [] { const char* e = std::getenv("B3VITA_CARSCAN_ASYNC"); return e && *e == '1'; }();
        if (scan_async) try {
            const std::string game = o.game;
            view.cars_job = std::make_shared<std::future<std::vector<CarFile>>>(std::async(std::launch::async, [game] {
#if defined(__vita__)
                sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 190);
#endif
                const std::uint64_t t0 = b3live::now_ns();
                std::vector<CarFile> got = scan_cars(game);
                std::printf("[b3live] BOOT-3 car scan done on a worker (B3VITA_CARSCAN_ASYNC 1): %zu car files in %.0f ms\n", got.size(),
                            double(b3live::now_ns() - t0) * 1e-6);
                std::fflush(stdout);
                return got;
            }));
        } catch (const std::exception& e) {
            view.cars_job.reset();
            std::printf("[b3live] BOOT-3 car scan: no worker (%s): scanned here\n", e.what());
            view.cars = scan_cars(o.game);
        } else {
            view.cars = scan_cars(o.game);
        }
        boot_cars_ms = double(b3live::now_ns() - boot_t1) * 1e-6;
        if (o.settings) apply_view(view, *o.settings);
    }
    double boot_vdb_ms = 0, boot_cars_ms = 0;   // FinishCam's VDB.XML and the car scan (the stage line)

    bool ready() const {
        if (shot_seg)   // an offscreen shot's earlier segment: drawn with the loaded route when it is that segment's
            return !view.route.empty() && view.route_size == shot_seg->route_size && view.route_units == shot_seg->route_units;
        const auto& s = feed.segment();
        return s.active && !view.route.empty() && view.route_size == s.route_size && view.route_units == s.route_units && matched_seg == s.id;
    }
    // An offscreen shot of a tick in an earlier segment than the feed's current one (the renderer reached its poll
    // after the next segment began: a Crash junction's retry)
    std::optional<LiveFeed::Seg> shot_seg;

    // the race's route from the STATIC.DAT header in guest memory, loaded as soon as the game has it (during its
    // loading screen, 160..290 ticks before the first race tick in race2 / roadrage1 / gsoff1mp2)
    std::string header_route;              // the unique route of the latest header ("" none / ambiguous / not loaded)
    std::uint32_t header_base = 0;
    std::array<std::uint8_t, 0x60> header_seen{};
    bool header_any = false;
    // with `async_routes` (the window; an offscreen bench without shots) the header's route is read and decoded on a
    // worker (View::prepare_track) while this thread goes on drawing
    bool async_routes = false;
    std::future<TrackPrep> prep_job;
    std::string want_route;                // the header's route that is to be loaded ("" none)
    std::uint32_t want_poll = 0;           // the poll whose header named it
    std::uint64_t prep_t0 = 0;
    // b3live/route_hint.h, B3NATIVE_ROUTE_EARLY=1: the race's route decoded from the game's first open of a file in its
    // track folder (its GAMEDATA.BGD, at the loading screen's start), not from the STATIC.DAT header ~5 s later.
    std::uint64_t hint_seen = 0;
    bool carset_pending = false;   // B3NATIVE_CARSET_SLICE: the car set loading in slices, the scene not ready yet
    bool fu_hud_warm = false;      // B3NATIVE_HUD_WARM_LOAD: a route's load ended, its race not drawn yet
    bool fu_keys_burst = false;    // B3NATIVE_HUD_KEYS_SAVE: a FIRST-USE burst line printed: the keys file merged next
    std::uint64_t h1_passes = 0, h1_models = 0, h1_t0 = 0;   // B3NATIVE_CARSET_HOLD: the held passes' line
    // after finish_route: the timeline, or the car set's slices to come (route_building stays set until they end)
    void finish_tail(const std::string& route) {
        if (fin_pending) return;   // the route's phases still to come (preload ends them, then calls this again)
        if (view.car_set_stepping) {
            carset_pending = true;
            std::printf("[b3live] PLAY-3 car set: %zu models queued, loaded in slices of %.0f ms a pass\n", view.car_queue.size(),
                        view.car_set_slice_ms);
            std::fflush(stdout);
            return;
        }
        lc.finish1 = b3live::now_ns();
        lc_line(route);
        route_building().store(false, std::memory_order_release);
        fu_hud_warm = true;   // the HUD's race textures made on the loading screen from here
    }
    bool early = false;                       // the decode running / held was started by the hint, no header yet
    std::unique_ptr<TrackPrep> early_prep;    // its decode, done before the header
    struct LoadClock {
        std::uint64_t hint = 0, start = 0, decoded = 0, header = 0, finish0 = 0, finish1 = 0;
        std::string file;
    } lc;
    static double rel_ms(std::uint64_t a, std::uint64_t b) { return a && b ? (double(b) - double(a)) * 1e-6 : -1.0; }
    // the render thread's passes while a race route loads (each pass draws one loading-screen frame and publishes the
    // picture the game's lag bound waits for)
    struct LwStage { double ms = 0, max = 0; int n = 0, n4 = 0; };
    LwStage lw_[6];
    std::uint64_t lw_last = 0;
    int pass_stage = 0;
    void load_watch() {
        const std::uint64_t t = b3live::now_ns();
        if (lw_last && pass_stage > 0) {
            const double g = double(t - lw_last) / 1e6;
            LwStage& S = lw_[pass_stage];
            S.ms += g;
            ++S.n;
            S.max = std::max(S.max, g);
            if (g >= 66.7) ++S.n4;
        }
        lw_last = t;
        pass_stage = prep_job.valid() ? 1 : early_prep ? 2 : fin_pending ? 3 : carset_pending ? 5 : 0;
    }
    void lw_line() {
        static const char* const name[6] = {"", "decode on the workers", "decode held for the header", "GPU half in phases", "GPU half in one pass", "car set slices"};
        char b[1024];
        int at = 0;
        double worst = 0;
        int ws = 0;
        for (int k = 1; k < 6; ++k) {
            const LwStage& S = lw_[k];
            if (S.max > worst) { worst = S.max; ws = k; }
            if (!S.n) continue;
            at += std::snprintf(b + at, sizeof b - std::size_t(at), "%s%s %d passes %.0f ms (longest %.0f, %d of 4+ VBlanks)", at ? "; " : "",
                                name[k], S.n, S.ms, S.max, S.n4);
            if (at >= int(sizeof b) - 160) break;
        }
        std::printf("[b3live] LOAD-1 the loading screen's passes in the load (render thread): %s; the longest %.0f ms (%s)\n", at ? b : "none",
                    worst, name[ws]);
        for (auto& S : lw_) S = LwStage{};
    }
    void lc_line(const std::string& route) {
        const std::uint64_t z = lc.hint ? lc.hint : lc.header;   // (times from the hint, else from the header)
        std::printf("[b3live] PLAY-3 race load timeline (%s; B3NATIVE_ROUTE_EARLY %d; ms from the %s): hint %.0f (%s), decode started %.0f, "
                    "decode done %.0f, header %.0f, GPU half %.0f -> %.0f (%.0f on this thread); the decode %.0f ms, held for the header %.0f ms"
                    "\n", route.c_str(), b3live::route_hint::on() ? 1 : 0, lc.hint ? "game's open" : "header", rel_ms(z, lc.hint),
                    lc.file.empty() ? "none" : lc.file.c_str(), rel_ms(z, lc.start), rel_ms(z, lc.decoded), rel_ms(z, lc.header),
                    rel_ms(z, lc.finish0), rel_ms(z, lc.finish1), rel_ms(lc.finish0, lc.finish1), rel_ms(lc.start, lc.decoded),
                    lc.decoded && lc.finish0 > lc.decoded ? rel_ms(lc.decoded, lc.finish0) : 0.0);
        lw_line();
        std::fflush(stdout);
        lc = LoadClock{};
    }
    // the hint's route folder as route_by_header names it (the same disc listing), "" none
    std::string route_of_hint(const std::string& area, const std::string& route) const {
        auto up = [](std::string s) { for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c))); return s; };
        for (const auto& a : b3asset::disc::list_dir(std::filesystem::path(o.game) / "TRACKS")) {
            if (!a.dir || up(a.path.filename().string()) != area) continue;
            for (const auto& r : b3asset::disc::list_dir(a.path))
                if (up(r.path.filename().string()) == route) return r.path.string();
        }
        return {};
    }
    void early_route(b3gfx::Device& dev) {
        std::string area, route, file;
        std::uint64_t ns = 0;
        if (!b3live::route_hint::take(hint_seen, area, route, file, ns)) return;
        const std::uint64_t t = b3live::now_ns();
        const double ago = double(b3live::route_hint::now_ns() - ns) * 1e-6;
        const std::string dir = route_of_hint(area, route);
        int units = 0;
        if (!dir.empty()) {
            b3asset::disc::File f;
            std::uint8_t h[0x60] = {};
            if (f.open(std::filesystem::path(dir) / "STATIC.DAT") && f.read_at(0, h, 0x60) == 0x60) {
                std::int16_t n = 0;
                std::memcpy(&n, h + 0x54, 2);
                units = n;
            }
        }
        const char* why = dir.empty() ? "no such folder" : units < 16 ? "not a race route (under 16 units)" : dir == view.route ? "loaded already"
                        : prep_job.valid() || early_prep ? "a decode already running / held" : nullptr;
        std::printf("[b3live] PLAY-3 route early: the game opened TRACKS/%s/%s/%s (%.1f ms ago): %s%s\n", area.c_str(), route.c_str(),
                    file.c_str(), ago, why ? "nothing started: " : "the decode started: ", why ? why : dir.c_str());
        std::fflush(stdout);
        if (!dir.empty() && units < 16 && !view.route.empty()) race_exit(dev, dir);
        if (why) return;
        lc = LoadClock{};
        lc.hint = t;
        lc.file = file;
        want_route = dir;
        want_poll = 0;
        early = true;
        start_route(dev);
    }
    // B3NATIVE_RACE_EXIT_CLEAR=1 (default 0): the race's GPU pool (and the route's CPU side) freed at the race's exit:
    // the game opened the front end's track (under 16 units) at a loading screen with a race route still loaded.
    static bool race_exit_clear_on() {
        static const bool on = [] { const char* e = std::getenv("B3NATIVE_RACE_EXIT_CLEAR"); return e && *e == '1'; }();
        return on;
    }
    bool fe_entry_due = false;   // a census at the first front-end frame after a race exit
    std::uint64_t race_exits = 0, race_exit_clears = 0, race_exit_kept_room = 0;
    // the fingerprint (Tick::route_size / route_units) of the race route the last F2 clear freed.
    std::uint32_t f2_cleared_size = 0;
    int f2_cleared_units = 0;
    std::uint64_t f2_room_skipped = 0;
    // each return to the menus after a race, summed up when the next route starts loading (or at the end): "[b3live]
    // MEM-RETURN n (<route>): race exit in use X MB / largest free L / headroom H; FE entry ...
    struct MemReturn {
        bool on = false;
        int n = 0;
        std::string route;
        double exit_use = -1, exit_large = -1, exit_head = -1, fe_use = -1, fe_large = -1, fe_head = -1;
        double peak_use = 0, low_large = 1e9, low_head = 1e9;
        unsigned samples = 0;
    } mret;
    // the heap's in use / largest free / headroom (MB); false: no walk (not the Vita)
    static bool heap_now(double& use, double& large, double& head) {
#if defined(__vita__)
        unsigned long long hf[8] = {};
        if (!b3vita_heap_frag || !b3vita_heap_frag(hf)) return false;
        use = double(hf[1]) / 1048576.0;
        large = double(hf[5]) / 1048576.0;
        head = double(hf[6]) / 1048576.0;
        return true;
#else
        (void)use; (void)large; (void)head;
        return false;
#endif
    }
    void mret_sample() {
        double u, l, h;
        if (!mret.on || !heap_now(u, l, h)) return;
        mret.peak_use = std::max(mret.peak_use, u);
        mret.low_large = std::min(mret.low_large, l);
        mret.low_head = std::min(mret.low_head, h);
        ++mret.samples;
        if (mret.samples % 30 == 0) mret_report("so far, still in the menus", false);   // (the run may end in the menus)
    }
    void mret_report(const char* why, bool done = true) {
        if (!mret.on) return;
        mret.on = !done;
        std::printf("[b3live] MEM-RETURN %d (%s; %s): race exit in use %.1f MB, largest free %.1f, headroom %.1f; FE entry in use %.1f, "
                    "largest free %.1f, headroom %.1f; the menus' peak in use %.1f, lowest largest free %.1f, lowest headroom %.1f (%u "
                    "samples); MEMFIX F2 %s\n",
                    mret.n, mret.route.c_str(), why, mret.exit_use, mret.exit_large, mret.exit_head, mret.fe_use, mret.fe_large, mret.fe_head,
                    mret.peak_use, mret.low_large < 1e9 ? mret.low_large : -1.0, mret.low_head < 1e9 ? mret.low_head : -1.0, mret.samples,
                    race_exit_clear_on() ? "on" : "off");
        std::fflush(stdout);
    }
    void mret_fe_entry() {
        if (mret.on) heap_now(mret.fe_use, mret.fe_large, mret.fe_head);
    }
    // REL-2 MEM-EVICT (B3NATIVE_RACE_EXIT_EVICT=<bits>, default 0; the menus' heap crept +1.1 MB a race in two caches
    // that never shrank: the feed's HUD textures 6.9 -> 11.0 MB, View's car files 4.1 -> 7.8 MB over 8 races).
    static int evict_bits() {
        static const int b = [] { const char* e = std::getenv("B3NATIVE_RACE_EXIT_EVICT"); return e && *e ? std::atoi(e) : 0; }();
        return b;
    }
    void mem_evict(const char* why, bool next_epoch, std::uint32_t keep) {
        const int bits = evict_bits();
        if (bits == 0) return;
        static const std::size_t hud_min = [] {
            const char* e = std::getenv("B3NATIVE_RACE_EXIT_EVICT_HUD_KB");
            return std::size_t(e && *e ? std::max(0, std::atoi(e)) : 16) << 10;
        }();
        const double M = 1.0 / 1048576.0, mb0 = heap_mb();
        const std::uint64_t t0 = b3live::now_ns();
        std::size_t cn = 0, cb = 0, cl = 0, clb = 0;
        const char* cars_note = "";
        std::string kept_names;
        if (bits & 1) {
            if (next_epoch) car_file_epoch().fetch_add(1, std::memory_order_relaxed);
            const std::uint32_t ep = car_file_epoch().load(std::memory_order_relaxed);
            if (route_pending() || fast_ || early_prep || view.cars_job) {
                cars_note = " (car files kept: a route load in flight)";
            } else {
                for (CarFile& cf : view.cars) {
                    if (cf.bytes.empty() || cf.partial) continue;   // (head only / an extra car's header: nothing to drop)
                    if (std::uint64_t(cf.used) + keep >= ep) {
                        ++cl;
                        clb += cf.bytes.capacity();
                        const std::size_t sl = cf.path.find_last_of("/\\");   // (the kept files named: who keeps them)
                        const std::size_t s2 = sl == std::string::npos || sl == 0 ? std::string::npos : cf.path.find_last_of("/\\", sl - 1);
                        kept_names += ' ';
                        kept_names += cf.path.substr(s2 == std::string::npos ? 0 : s2 + 1);
                        kept_names += '@';
                        kept_names += std::to_string(cf.used);
                        continue;
                    }
                    ++cn;
                    cb += cf.bytes.capacity();
                    std::vector<std::uint8_t>().swap(cf.bytes);
                    cf.dropped = true;
                }
            }
        }
        HudDecoder::Evict he;
        std::uint64_t rs = 0, rd = 0;
        if (bits & 2) {
            std::vector<std::uint32_t> fonts;   // the host fonts' rasters
            if (!feed.empty())
                if (const auto& hf = feed.at(feed.last()).host_fonts)
                    for (const HostFont& f : hf->fonts) fonts.push_back(f.raster);
            he = feed.hud_evict(keep, next_epoch, hud_min, fonts, rs, rd);
        }
        std::printf("[b3live] REL-2 MEM-EVICT %s (B3NATIVE_RACE_EXIT_EVICT %d, keep %u): car files %zu dropped (%.1f MB), %zu kept (%.1f MB)%s; "
                    "HUD textures %zu dropped (%.1f MB), kept %zu recent / %zu small / %zu fonts, %zu left (%.1f MB), %zu dropped without a hash; "
                    "dropped HUD keys decoded again so far: %llu same bytes, %llu other bytes; heap %.1f -> %.1f MB (%.0f ms)\n",
                    why, bits, unsigned(keep), cn, double(cb) * M, cl, double(clb) * M, cars_note, he.n, double(he.bytes) * M, he.kept_recent,
                    he.kept_small, he.kept_raster, he.left, double(he.left_bytes) * M, he.unverified, (unsigned long long)rs,
                    (unsigned long long)rd, mb0, heap_mb(), double(b3live::now_ns() - t0) / 1e6);
        if (!kept_names.empty())
            std::printf("[b3live] REL-2 MEM-EVICT car files kept (file@its last use epoch; epoch now %u):%s\n",
                        unsigned(car_file_epoch().load(std::memory_order_relaxed)), kept_names.c_str());
        std::fflush(stdout);
    }
    void race_exit(b3gfx::Device& dev, const std::string& fe_dir) {
        ++race_exits;
        census_mark("race exit ", view.route);
        {
            static const std::uint32_t keep = [] { const char* e = std::getenv("B3NATIVE_RACE_EXIT_EVICT_KEEP"); return std::uint32_t(e && *e ? std::max(0, std::atoi(e)) : 1); }();
            mem_evict("race exit", true, keep);
        }
        fe_entry_due = true;
        mret_report("another race exit first");
        mret = MemReturn{};
        mret.n = int(race_exits);
        {
            const std::size_t cut = view.route.find_last_of("/\\");
            mret.route = cut == std::string::npos ? view.route : view.route.substr(cut + 1);
        }
        mret.on = heap_now(mret.exit_use, mret.exit_large, mret.exit_head);
        if (!race_exit_clear_on()) return;
        const bool loading = b3live::route_hint::state().loading.load(std::memory_order_relaxed);
        const char* no = route_pending() ? "a route still pending (decode, header, car set or GPU phases)"
                       : early_prep ? "an early decode held"
                       : !loading ? "no loading screen up"
                       : nullptr;
        if (no) {
            std::printf("[b3live] MEM-PLAN F2 race exit clear (B3NATIVE_RACE_EXIT_CLEAR): not now (%s); %s kept\n", no, view.route.c_str());
            std::fflush(stdout);
            return;
        }
        // a soak test died at the 3rd / 5th route load after a clear: a cleared route is decoded again in full at the
        // next race
        {
            // the reload's large buffers go to the arenas (made at the start, outside the heap's free space), so the
            // heap needs room for its small allocations only
            static const double need_mb = [] {
                const char* e = std::getenv("B3NATIVE_RACE_EXIT_CLEAR_HEADROOM_MB");
                return e && *e ? std::atof(e) : loadarena::on() ? 24.0 : 40.0;
            }();
            double room_mb = -1;
#if defined(__vita__)
            unsigned long long hf[8] = {};
            if (need_mb > 0 && b3vita_heap_frag && b3vita_heap_frag(hf)) room_mb = double(hf[6]) / 1048576.0;
#endif
            if (room_mb >= 0 && room_mb < need_mb) {
                ++race_exit_kept_room;
                std::printf("[b3live] MEM-PLAN F2 race exit clear (B3NATIVE_RACE_EXIT_CLEAR): not now (heap headroom %.1f MB under %.0f: "
                            "a reload would not fit); %s kept; race exits %llu, cleared %llu, kept for headroom %llu\n", room_mb, need_mb,
                            view.route.c_str(), static_cast<unsigned long long>(race_exits), static_cast<unsigned long long>(race_exit_clears),
                            static_cast<unsigned long long>(race_exit_kept_room));
                std::fflush(stdout);
                return;
            }
        }
        const double mb0 = heap_mb();
        const std::string was = view.route;
        const std::uint64_t t0 = b3live::now_ns();
        f2_cleared_size = view.route_size;   // ROOM_AHEAD must not take the cleared race track for a showroom
        f2_cleared_units = view.route_units;
        view.clear(dev);
        // the race route is gone: nothing names it as wanted or loaded (a later header for the same track loads it
        // again)
        want_route.clear();
        header_route.clear();
        rescored = true;   // (the segment's rescore never loads the race route back: the segment matched stays as it was)
        ++race_exit_clears;
        std::printf("[b3live] MEM-PLAN F2 race exit clear (B3NATIVE_RACE_EXIT_CLEAR): %s freed at the front end's open (%s) in %.0f ms; "
                    "heap in use %.1f -> %.1f MB; race exits %llu, cleared %llu\n", was.c_str(), fe_dir.c_str(),
                    double(b3live::now_ns() - t0) / 1e6, mb0, heap_mb(), static_cast<unsigned long long>(race_exits),
                    static_cast<unsigned long long>(race_exit_clears));
        arena_line("after the race exit clear", was);   // what the cleared route left in the arenas
        std::fflush(stdout);
        mem_next_ns = 0;   // (the next [b3mem] line at once)
    }
    bool loading_route() const { return prep_job.valid(); }
    // the header's route not built yet: on the worker, or waiting for it (b3r_scene_wait's scene_busy)
    bool route_pending() const { return prep_job.valid() || (!want_route.empty() && want_route != view.route) || carset_pending || fin_pending; }
    // While the race's route is still being built, the window keeps the last tick before the race (the loading screen)
    // instead of the race's 2D on black: the index to show at most (-1: no limit).
    long hold_before_race() const {
        const auto& s = feed.segment();
        if (!async_routes || !route_pending() || !s.active || feed.empty() || s.first <= feed.first()) return -1;
        return long(s.first) - 1;
    }
    // fastforward.h picture_poll: the poll the picture has reached, for native_play's lag bound, once a pass of a
    // drawing loop (after its drain and update)
    void publish_picture() {
        if (feed.empty() || feed.state() != LiveFeed::State::kSynced) {
            picture_live().store(false, std::memory_order_relaxed);
            return;
        }
        std::size_t i = feed.last();
        if (const long hold = hold_before_race(); hold >= 0 && std::size_t(hold) < i) i = std::max<std::size_t>(std::size_t(hold), feed.first());
        picture_poll().store(feed.at(i).poll, std::memory_order_relaxed);
        picture_live().store(true, std::memory_order_release);
    }
    // the heap in use (malloc's statistics), for the route loads' memory lines (the Vita's heap is 256 MB) LOAD-ARENA
    // (B3NATIVE_LOAD_ARENA 1): the block carved from the heap at the start left out (mallinfo counts it in use)
    static double heap_mb() {   // + MEM-TOP's blocks
        const std::size_t mi = mallinfo2_or_1(), cut = loadarena::carved();
        return double((mi > cut ? mi - cut : 0) + loadarena::top_inuse()) / 1048576.0;
    }
    // one line on both arenas (nothing with the switch off): `what` the moment, `route` the route's name
    static void arena_line(const char* what, const std::string& route) {
        loadarena::Stats a, b;
        if (!loadarena::stats(loadarena::kLoad, a) || !loadarena::stats(loadarena::kRoute, b)) return;
        std::printf("[b3live] LOAD-ARENA %s (%s): load arena %.1f of %.0f MB held in %llu blocks (high-water %.1f since the load's start, "
                    "%.1f ever; %llu allocations since, %llu to the heap since: %.1f MB; largest hole %.1f MB in %llu); route arena %.1f of %.0f MB "
                    "in %llu blocks (high-water %.1f since its mark, %.1f ever; %llu allocations since, %llu to the heap since: %.1f MB; largest hole "
                    "%.1f MB in %llu); to the heap in all %llu + %llu (the largest %.0f KB), bad frees %llu + %llu\n",
                    what, route.c_str(), a.mb(1), a.mb(0), a.v[3], a.mb(10), a.mb(2), a.v[11], a.v[12], a.mb(13), a.mb(7), a.v[8],
                    b.mb(1), b.mb(0), b.v[3], b.mb(10), b.mb(2), b.v[11], b.v[12], b.mb(13), b.mb(7), b.v[8], a.v[5], b.v[5],
                    double(a.v[14] > b.v[14] ? a.v[14] : b.v[14]) / 1024.0, a.v[9], b.v[9]);
        std::fflush(stdout);
    }
    static std::size_t mallinfo2_or_1() {
#if defined(__GLIBC__)
        return ::mallinfo2().uordblks;
#elif defined(__vita__)
        return std::size_t(::mallinfo().uordblks);
#else
        return 0;
#endif
    }
    // fastroute.h: the route load's workers (with the job on its way; null: none, or B3NATIVE_FAST_ROUTE=0)
    std::shared_ptr<fastroute::Load> fast_;
    // B3NATIVE_LOAD_PHASES=1, async routes only: finish_route's GPU half (View::load_prepared) one phase a pass, the
    // loading screen drawn between (before: one 1.58 s pass, the loading screen frozen 97 VBlanks)
    static bool load_phases_on() { static const bool on = [] { const char* e = std::getenv("B3NATIVE_LOAD_PHASES"); return e && *e && *e != '0'; }(); return on; }
    // B3NATIVE_LOAD_CARQ=1: the sliced car set's CPU halves on the route load's workers (view.h car_set_fast)
    static bool load_carq_on() { static const bool on = [] { const char* e = std::getenv("B3NATIVE_LOAD_CARQ"); return e && *e && *e != '0'; }(); return on; }
    struct Fin {
        double mb_prep = 0, ph[5] = {}, ms_cache = 0, cache_mb = 0, d_files = 0, d_geom = 0, d_tex = 0, prep_ms = 0, mb_peak = 0, clear_ms = 0;
        int cache = 0;
        std::string cache_why, route;
        std::uint64_t t0 = 0, t1 = 0;
        std::uint32_t poll = 0;
        std::shared_ptr<fastroute::Load> fast;
        bool phased = false, has_tick = false;
        bool rest_next = false;   // the phases done; finish_rest on the next pass
        std::vector<ModelHead> heads;
        std::vector<Vehicle> vehicles;
    } fin_;
    bool fin_pending = false;
    // a route load on this thread that runs out of heap is a failed route (the race without its world, as F2-CRASH's
    // failed decode), not std::terminate.
    bool oom_hit_ = false;   // oom_soft caught a std::bad_alloc (MEM-RETRY's test)
    template <class F> bool oom_soft(b3gfx::Device& dev, const std::string& route, const char* where, F&& f) {
        try {
            return f();
        } catch (const std::bad_alloc&) {
            oom_hit_ = true;
            std::printf("[b3live] MEM-M2 out of heap on the render thread (std::bad_alloc in %s): %s not loaded; the race goes on "
                        "without its world\n", where, route.c_str());
            std::fflush(stdout);
            try {
                view.clear(dev);
            } catch (...) {
            }
            return false;
        }
    }
    bool finish_route(b3gfx::Device& dev, TrackPrep&& p, std::uint32_t poll, std::uint64_t t0) {
        const double mb_prep = heap_mb();
        const double ph[5] = {p.ms_read, p.ms_hi, p.ms_lo, p.ms_rest, p.ms_wait};   // the decode's phases
        const int cache = p.cache;   // fastroute1's route cache
        const std::string cache_why = p.cache_why;
        const double ms_cache = p.ms_cache, cache_mb = p.cache_mb;
        const double M = 1.0 / 1048576.0, d_files = double(View::decode_mem().files.load()) * M, d_geom = double(View::decode_mem().geom.load()) * M,
                     d_tex = double(View::decode_mem().tex.load()) * M;
        const std::uint64_t t1 = b3live::now_ns();
        const double prep_ms = p.ms;
        const std::string route = p.route;
        view.clear(dev);
        arena_line("the old route cleared, the GPU half next", route);   // the route arena should be ~empty here
        loadarena::mark(loadarena::kRoute);
        std::string why;
        const std::uint64_t tc = b3live::now_ns();
        view.load_race_time = feed.empty() ? 0 : feed.at(feed.last()).race_time.race;   // the race's own choice
        fin_ = Fin{};   // what the rest needs (also when it runs passes later)
        fin_.mb_prep = mb_prep;
        for (int i = 0; i < 5; ++i) fin_.ph[i] = ph[i];
        fin_.cache = cache; fin_.cache_why = cache_why; fin_.ms_cache = ms_cache; fin_.cache_mb = cache_mb;
        fin_.d_files = d_files; fin_.d_geom = d_geom; fin_.d_tex = d_tex;
        fin_.t0 = t0; fin_.t1 = t1; fin_.poll = poll; fin_.prep_ms = prep_ms; fin_.route = route;
        fin_.mb_peak = p.heap_peak_mb;
        fin_.clear_ms = double(tc - t1) / 1e6;
        const auto fail = [&] {
            View::decode_mem().files = 0; View::decode_mem().geom = 0; View::decode_mem().tex = 0;
            std::fprintf(stderr, "[b3live] %s: %s\n", route.c_str(), why.c_str());
            view.clear(dev);
            return false;
        };
        // B3NATIVE_LOAD_TEXQ=1|2, default 0: the phased path too, phase 1's textures made a slice a pass first (view.h
        // lp_sliced; mode 2 on the route load's workers, kept for it)
        if (async_routes && (load_phases_on() || View::load_texq_mode() > 0 || View::load_split_mode() > 0)) {   // the phases one a pass (preload), then finish_rest
            view.lp_sliced = true;
            view.lp_fast = View::load_texq_mode() >= 2 ? fast_ : nullptr;
            if (!view.load_prepared_begin(dev, std::move(p), &why)) { view.lp_sliced = false; view.lp_fast.reset(); return fail(); }
            p = TrackPrep{};
            fin_.phased = true;
            fin_.fast = fast_;
            fin_.has_tick = !feed.empty();
            fin_.heads = feed.models().heads;
            if (!feed.empty()) fin_.vehicles = feed.at(feed.last()).vehicles;
            fin_pending = true;
            return true;
        }
        if (!view.load_prepared(dev, std::move(p), &why)) return fail();
        p = TrackPrep{};   // the decoded files: what the device holds now
        return finish_rest(dev);
    }
    // finish_route after its GPU half (at once, or the pass after the last phase)
    bool finish_rest(b3gfx::Device& dev) {
        if (fin_.phased) fast_ = fin_.fast;   // (the workers kept through the phases)
        fin_.fast.reset();
        const double mb_prep = fin_.mb_prep;
        const double* ph = fin_.ph;
        const int cache = fin_.cache;
        const std::string cache_why = fin_.cache_why;
        const double ms_cache = fin_.ms_cache, cache_mb = fin_.cache_mb;
        const double d_files = fin_.d_files, d_geom = fin_.d_geom, d_tex = fin_.d_tex;
        const std::uint64_t t0 = fin_.t0, t1 = fin_.t1;
        const std::uint32_t poll = fin_.poll;
        const double prep_ms = fin_.prep_ms;
        const std::string route = fin_.route;
        const std::uint64_t t2 = b3live::now_ns();
        const double mb_loaded = heap_mb();
        const double mb_peak = fin_.mb_peak;
        View::decode_mem().files = 0; View::decode_mem().geom = 0; View::decode_mem().tex = 0;
        std::printf("[b3live] heap: %.1f MB with the route decoded (files %.1f, geometry %.1f, texture pixels %.1f; the decode's peak step %.1f), "
                    "%.1f MB uploaded, %.1f MB after\n", mb_prep, d_files, d_geom, d_tex, mb_peak, mb_loaded, heap_mb());
        census_mark("route ready ", route);
        // the route's traffic set (learned) and the newest tick's race cars, loaded now (view.h car_set)
        view.car_set_fast = fast_ && load_carq_on() && view.car_set_slice_ms > 0 ? fast_ : nullptr;
        if (fin_.phased) view.car_set_load(dev, fin_.heads, fin_.has_tick ? fin_.vehicles : std::vector<Vehicle>{}, fast_.get());   // (finish_route's tick)
        else if (feed.empty()) view.car_set_load(dev, feed.models().heads, {}, fast_.get());
        else view.car_set_load(dev, feed.models().heads, feed.at(feed.last()).vehicles, fast_.get());
        if (!view.car_set_stepping) view.car_set_fast.reset();
        const std::uint64_t t3 = b3live::now_ns();
        if (fast_) {
            const fastroute::Load& L = *fast_;
            char ctext[16];
            std::printf("[b3live] fastroute (B3NATIVE_FAST_ROUTE 1; %d workers, cores %s, priority %d): route cache %s%s%s (%.1f MB; key and file %.0f ms); decode %.0f ms = files %.0f + high model %.0f "
                        "+ LOD model %.0f + rest %.0f + waiting for the workers %.0f; route textures %d converted on the workers, %d over the budget, "
                        "%d not decoded; car models %d ready, %d not; %.1f MB converted (budget %zu MB); heap bound %zu MB (fastroute2: peak seen %.1f MB, "
                        "%d jobs refused or dropped by it, %d threw); the car set's jobs %.0f ms (wall); worker CPU %.0f ms in all; this thread: high scene %.0f, LOD scene %.0f, the rest %.0f (sky / blur / sun %.0f, car globals / crash objects %.0f, effects / boxes %.0f), the car queue's rest %.0f, car loads %.0f ms; "
                        "header to the car set's end %.0f ms\n",
                        L.pool->threads(), b3live::core_text(L.pool->mask(), ctext), L.pool->prio(), 
                        cache == 0 ? "off" : cache == 1 ? "missed (not written?)" : cache == 2 ? "read" : cache == 3 ? "missed, written" : "missed, not written",
                        cache_why.empty() ? "" : ": ", cache_why.c_str(), cache_mb, ms_cache, prep_ms, ph[0], ph[1], ph[2], ph[3], ph[4],
                        L.tex_ready.load(), L.tex_over.load(), L.tex_failed.load(), L.car_ready.load(), L.car_failed.load(),
                        double(L.held.load()) / 1048576.0, L.budget >> 20, L.ceiling >> 20, double(L.heap_peak.load()) / 1048576.0,
                        L.heap_over.load(), L.pool->failed(),
                        L.car_last.load() > L.car_first.load() ? double(L.car_last.load() - L.car_first.load()) / 1e6 : 0.0, L.pool->job_ms(),
                        view.lp_ms[0], view.lp_ms[1], view.lp_ms[2], view.lp_ms[5], view.lp_ms[6], view.lp_ms[7], view.lp_ms[3], view.lp_ms[4], double(t3 - t0) / 1e6);
        } else {
            std::printf("[b3live] route load phases (fastroute off): decode %.0f ms = files %.0f + high model %.0f + LOD model %.0f + rest %.0f; "
                        "this thread: high scene %.0f (its textures decoded and converted here), LOD scene %.0f, the rest %.0f (sky / blur / sun %.0f, car globals / crash objects %.0f, effects / boxes %.0f), car loads %.0f ms; "
                        "header to the car set's end %.0f ms\n",
                        prep_ms, ph[0], ph[1], ph[2], ph[3], view.lp_ms[0], view.lp_ms[1], view.lp_ms[2], view.lp_ms[5], view.lp_ms[6], view.lp_ms[7], view.lp_ms[4], double(t3 - t0) / 1e6);
        }
        const bool used_fast = fast_ != nullptr;
        fast_.reset();
        arena_line("route ready", route);   // the load's high-water marks; the load arena's rest = what outlived the decode
        {   // fastroute1's check (B3NATIVE_ROUTE_HASH=1): the device's resources the load made (textures, buffers)
            std::uint64_t dg = 0;
            std::size_t ntex = 0, nbuf = 0;
            const std::uint64_t h0 = b3live::now_ns();
            if (dev.resource_digest(dg, ntex, nbuf)) {
                std::printf("[b3live] route resources (B3NATIVE_ROUTE_HASH): %s: %zu textures, %zu buffers, digest %016llx (fastroute %s; %.0f ms)\n",
                            route.c_str(), ntex, nbuf, static_cast<unsigned long long>(dg), used_fast ? "on" : "off",
                            double(b3live::now_ns() - h0) / 1e6);
                // B3NATIVE_ROUTE_HASH=2 (the device's one-run check): the route built again at once the old way
                static const int hash_mode = [] { const char* e = std::getenv("B3NATIVE_ROUTE_HASH"); return e && *e ? std::atoi(e) : 0; }();
                if (hash_mode == 2 && used_fast) {
                    TrackPrep p2 = View::prepare_track(route, view.game);
                    view.clear(dev);
                    std::string w2;
                    const bool ok2 = view.load_prepared(dev, std::move(p2), &w2);
                    if (ok2) {
                        if (feed.empty()) view.car_set_load(dev, feed.models().heads, {});
                        else view.car_set_load(dev, feed.models().heads, feed.at(feed.last()).vehicles);
                    }
                    std::uint64_t dg2 = 0;
                    std::size_t nt2 = 0, nb2 = 0;
                    const bool got = ok2 && dev.resource_digest(dg2, nt2, nb2);
                    std::printf("[b3live] route resources check (B3NATIVE_ROUTE_HASH=2): fastroute on %016llx (%zu textures, %zu buffers), "
                                "off %016llx (%zu textures, %zu buffers): %s\n", static_cast<unsigned long long>(dg), ntex, nbuf,
                                static_cast<unsigned long long>(dg2), nt2, nb2,
                                !got ? (ok2 ? "no digest" : w2.c_str()) : dg == dg2 && ntex == nt2 && nbuf == nb2 ? "identical" : "DIFFER");
                }
            }
        }
        const double ms = double(t2 - t0) / 1e6;
        load_ms_total += ms;
        ++loads;
        if (async_routes)
            std::printf("[b3live] route %s from the game's STATIC.DAT header at poll %u, loaded in %.0f ms (decode %.0f ms on a worker, "
                        "%.0f ms on this thread)%s\n", route.c_str(), poll, ms, prep_ms, double(t2 - t1) / 1e6, feed.segment().active ? "" : " (before the race)");
        else
            std::printf("[b3live] route %s from the game's STATIC.DAT header at poll %u, loaded in %.0f ms (decode %.0f ms, GPU half %.0f ms)%s\n",
                        route.c_str(), poll, ms, prep_ms, double(t2 - t1) / 1e6, feed.segment().active ? "" : " (before the race)");
        std::printf("[b3live] LOAD-1 route GPU half (B3NATIVE_LOAD_PHASES %d): clear %.0f ms, %s %.0f ms (high scene %.0f, LOD scene %.0f, "
                    "sky / blur / sun %.0f, car globals / crash objects %.0f, effects / boxes %.0f; longest phase %d %.0f ms), the car set's start %.0f ms; "
                    "car set: B3NATIVE_LOAD_CARQ %d%s\n", fin_.phased ? 1 : 0, fin_.clear_ms, fin_.phased ? "phases, one a pass," : "one pass",
                    double(t2 - t1) / 1e6 - fin_.clear_ms, view.lp_ms[0], view.lp_ms[1],
                    view.lp_ms[5], view.lp_ms[6], view.lp_ms[7], view.lp_phase_max, view.lp_phase_max_ms, double(b3live::now_ns() - t2) / 1e6,
                    load_carq_on() ? 1 : 0, view.car_set_fast ? " (the queue's halves on the workers)" : "");
        if (fin_.phased && View::load_texq_mode() > 0) {   // phase 1's textures before its build_scene
            std::printf("[b3live] LOAD-PAUSE route textures before the high scene (B3NATIVE_LOAD_TEXQ %d): %d made (%d from the workers, "
                        "%d here), %d passes, %.0f ms here, %.0f ms wall, the longest pass %.0f ms; then the high scene's pass %.0f ms\n",
                        View::load_texq_mode(), view.lp_texq_made, view.lp_texq_workers, view.lp_texq_here, view.lp_texq_passes,
                        view.lp_texq_ms_here, view.lp_texq_wall, view.lp_texq_longest, view.lp_ms[0] - view.lp_texq_wall);
            std::printf("[b3live] PERF-LOAD texq held: the workers' results not taken yet at most %.1f MB, %d textures (B3NATIVE_LOAD_TEXQ_HOLD %s)\n",
                        view.lp_texq_peak_mb, view.lp_texq_peak_waiting, std::getenv("B3NATIVE_LOAD_TEXQ_HOLD") ? std::getenv("B3NATIVE_LOAD_TEXQ_HOLD") : "0");
        }
        if (fin_.phased && View::load_split_mode() > 0) {   // the phases' pieces (view.h lp_step_stats)
            std::string list;
            const View::LpStepStat* top = nullptr;
            for (const View::LpStepStat& x : view.lp_step_stats) {
                char b[192];
                std::snprintf(b, sizeof b, "%s%d %s %.0f / %.0f ms x%d", list.empty() ? "" : "; ", x.phase, x.name, x.max_ms, x.sum_ms, x.n);
                list += b;
                if (!top || x.max_ms > top->max_ms) top = &x;
            }
            std::printf("[b3live] LOAD-SPLIT the GPU half in pieces (B3NATIVE_LOAD_SPLIT 1, slices of %.0f ms): the longest piece %s (phase %d) "
                        "%.0f ms, then finish_rest a pass of its own (the car set's start above); the pieces (phase, name, longest / all ms "
                        "x passes): %s\n", View::load_split_ms(), top ? top->name : "none", top ? top->phase : 0, top ? top->max_ms : 0.0,
                        list.c_str());
        }
        fin_ = Fin{};
        if (b3live::hud_prewarm::warm_load() && b3live::hud_prewarm::warm_early()) {   // F1's window from here
            fu_hud_warm = true;
            std::printf("[b3live] DRIVE-DIPS R5 HUD warm early (B3NATIVE_HUD_WARM_EARLY 1): F1 from the route's GPU half end\n");
        }
        std::fflush(stdout);
        b3asset::hd_report();   // the HD pack's work so far (nothing without a pack)
        if (b3asset::hd_textures()) {   // the replacements on the GPU now (the pairs the HD TEXTURES key switches)
            const b3gfx::Device::HdOriginals o = dev.hd_originals();
            std::fprintf(stderr, "hd pack: on the GPU %zu replacements, %.1f MB (their originals %.1f MB)\n", o.textures,
                         double(o.hd_bytes) / 1048576.0, double(o.bytes) / 1048576.0);
        }
        return true;
    }
    void preload(b3gfx::Device& dev) {
        load_watch();   // the loading screen's passes during a load
        if (fin_pending) {   // this pass's phase of the route's GPU half (nothing else until they end)
            std::string why;
            int r = -1;
            const bool rest_now = fin_.rest_next;   // the phases ended on the pass before: finish_rest on this one
            fin_.rest_next = false;
            if (rest_now) {
                r = 1;
            } else if (View::load_texq_mode() > 0 || View::load_split_mode() > 0) {   // out of heap in a phase = a failed route
                if (!oom_soft(dev, fin_.route, "the route's GPU half (a phase)", [&] { r = view.load_prepared_step(dev, &why); return true; })) {
                    r = -1;
                    why = "out of heap";
                }
            } else {
                r = view.load_prepared_step(dev, &why);
            }
            pass_stage = 3;
            if (r == 0) return;
            if (r > 0 && !rest_now && View::load_split_mode() > 0) {   // the car set's start a pass of its own
                fin_.rest_next = true;
                return;
            }
            fin_pending = false;
            bool ok = r > 0;
            if (!ok) {
                View::decode_mem().files = 0; View::decode_mem().geom = 0; View::decode_mem().tex = 0;
                std::fprintf(stderr, "[b3live] %s: %s\n", fin_.route.c_str(), why.c_str());
                view.clear(dev);
                fin_ = Fin{};
            } else {
                ok = finish_rest(dev);
            }
            if (!ok) { want_route.clear(); header_route.clear(); }
            finish_tail(ok ? view.route : std::string("failed"));
            fast_.reset();
            return;
        }
        // B3NATIVE_CARSET_HOLD=<ms>
        bool hold_pass = false;
        if (carset_pending) {
            static const double hold_ms = [] { const char* e = std::getenv("B3NATIVE_CARSET_HOLD"); return e && *e ? std::clamp(std::atof(e), 0.0, 2000.0) : 0.0; }();
            hold_pass = hold_ms > 0 && vehicles_preload_open().load(std::memory_order_acquire);
            view.car_set_hold_wait_ms = hold_pass ? hold_ms : 0.0;
            if (hold_pass) { ++h1_passes; h1_t0 = h1_t0 ? h1_t0 : b3live::now_ns(); }
        }
        const std::uint64_t h1_m0 = view.car_loads_ahead;
        const double h1_budget = hold_pass ? std::max(view.car_set_slice_ms, view.car_set_hold_wait_ms) : view.car_set_slice_ms;
        const bool carset_done = carset_pending && view.car_set_step(dev, h1_budget);
        if (hold_pass) h1_models += view.car_loads_ahead - h1_m0;
        view.car_set_hold_wait_ms = 0;
        if (carset_done && h1_passes) {
            std::printf("[b3live] RACE-HITCH H1 car set while the game was held (B3NATIVE_CARSET_HOLD): %llu passes of up to %.0f ms, %llu models in "
                        "them, %.0f ms waited for the workers' halves inside them; held from the first to the end %.0f ms\n",
                        static_cast<unsigned long long>(h1_passes), [] { const char* e = std::getenv("B3NATIVE_CARSET_HOLD"); return e ? std::atof(e) : 0.0; }(),
                        static_cast<unsigned long long>(h1_models), view.car_set_hold_waited_ms, double(b3live::now_ns() - h1_t0) / 1e6);
            std::fflush(stdout);
            h1_passes = h1_models = h1_t0 = 0;
            view.car_set_hold_waited_ms = 0;
        }
        if (carset_done) {   // this pass's slice of the car set
            carset_pending = false;
            lc.finish1 = b3live::now_ns();
            lc_line(view.route);
            route_building().store(false, std::memory_order_release);
            fu_hud_warm = true;   // as finish_tail (the sliced car set's load end)
        }
        if (async_routes && b3live::route_hint::on()) early_route(dev);
        if (early_prep && lc.decoded && b3live::now_ns() - lc.decoded > 30000000000ull) {   // no header 30 s after: its memory back
            std::printf("[b3live] PLAY-3 route early: no header for %s 30 s after its decode: dropped\n", early_prep->route.c_str());
            std::fflush(stdout);
            early_prep.reset();
            fast_.reset();
            early = false;
            want_route.clear();
            route_building().store(false, std::memory_order_release);
        }
        if (prep_job.valid() && prep_job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            TrackPrep p = prep_job.get();
            lc.decoded = b3live::now_ns();
            if (p.route == want_route && p.route != view.route && early) {   // no header yet: held for it (its workers kept)
                early_prep = std::make_unique<TrackPrep>(std::move(p));
                route_building().store(true, std::memory_order_release);   // (the route is still being made)
                std::printf("[b3live] PLAY-3 route early: %s decoded before its header (held)\n", want_route.c_str());
                std::fflush(stdout);
            } else if (p.route == want_route && p.route != view.route) {
                route_building().store(true, std::memory_order_release);   // the GPU half on this thread
                pass_stage = 4;
                lc.finish0 = b3live::now_ns();
                const std::string r = want_route;
                const bool oom = p.why.rfind("out of memory", 0) == 0;   // F2-CRASH's failed decode
                oom_hit_ = false;
                if (oom_soft(dev, r, "the route's GPU half", [&] { return finish_route(dev, std::move(p), want_poll, prep_t0); })) {
                    header_route = want_route;
                    if (mem_retries_.count(r)) {   // the retried load made it
                        ++mem_retry_ok_;
                        std::printf("[b3live] REL-2 MEM-RETRY %s: loaded by the retry (retries %llu, loaded after one %llu, given up %llu)\n",
                                    r.c_str(), (unsigned long long)mem_retry_n_, (unsigned long long)mem_retry_ok_, (unsigned long long)mem_gave_up_);
                        std::fflush(stdout);
                    }
                } else {
                    want_route.clear();
                    if (oom || oom_hit_) retry_route = r;   // REL-2 MEM-RETRY (below)
                }
                finish_tail(want_route.empty() ? std::string("failed") : want_route);   // the timeline / the car set's slices
            }
            if (!early_prep) fast_.reset();
            if (!retry_route.empty()) {
                const std::string r = std::move(retry_route);
                retry_route.clear();
                if (!early_prep && !prep_job.valid()) mem_retry(dev, r);
            }
        }
        if (!prep_job.valid() && !early_prep && !want_route.empty() && want_route != view.route && want_route != header_route) start_route(dev);   // a newer header's
        if (feed.empty()) return;
        const Tick& t = feed.at(feed.last());
        if (!t.route_head_ok) return;
        if (header_any && t.route_base == header_base && t.route_head == header_seen) return;   // unchanged
        header_any = true;
        header_base = t.route_base;
        header_seen = t.route_head;
        header_route.clear();
        want_route.clear();
        if (t.route_units < 16) return;
        const std::string route = route_by_header(o.game, t);
        if (route.empty()) return;
        if (route != view.route) lc.header = b3live::now_ns();
        mem_retries_.erase(route);   // a new header for the route: a fresh try (and its one retry)
        mem_failed_.erase(route);
        if (early || early_prep) {   // the header after an early decode (held or still running)
            std::printf("[b3live] PLAY-3 route early: the header names %s; the early decode %s\n", route.c_str(),
                        early_prep ? (early_prep->route == route ? "is done: its GPU half now" : "was for another route: dropped")
                                   : "is still running: finished as it ends");
            std::fflush(stdout);
            early = false;
            if (early_prep && early_prep->route != route) {
                early_prep.reset();
                fast_.reset();
                route_building().store(false, std::memory_order_release);
            }
        }
        if (route != view.route) {
            // (an HD pack too, HdTextures takes the worker's decodes and this thread's own, one at a time)
            if (async_routes) {
                want_route = route;
                want_poll = t.poll;
                if (early_prep) {   // the held decode is this route's: its GPU half now (as the ready path above)
                    std::unique_ptr<TrackPrep> p = std::move(early_prep);
                    route_building().store(true, std::memory_order_release);
                    pass_stage = 4;
                    lc.finish0 = b3live::now_ns();
                    const bool oom = p->why.rfind("out of memory", 0) == 0;
                    oom_hit_ = false;
                    bool retry = false;
                    if (oom_soft(dev, route, "the early route's GPU half", [&] { return finish_route(dev, std::move(*p), want_poll, prep_t0); }))
                        header_route = route;
                    else {
                        want_route.clear();
                        retry = oom || oom_hit_;
                    }
                    p.reset();
                    finish_tail(route);
                    fast_.reset();
                    if (retry) mem_retry(dev, route);
                    return;
                }
                if (!prep_job.valid()) start_route(dev);
                return;   // header_route once it is loaded
            }
            const std::uint64_t t0 = b3live::now_ns();
            want_route = route;   // (the car set's file is the route's)
            loadarena::mark(loadarena::kLoad);   // this load's high-water from here
            make_fast(dev);       // the workers here too (this thread waits in prepare_track, helping)
            want_route.clear();
            if (!oom_soft(dev, route, "the route's decode here", [&] { return finish_route(dev, View::prepare_track(route, view.game, fast_.get()), t.poll, t0); })) {
                fast_.reset();
                return;
            }
        }
        header_route = route;
    }
    // REL-2 MEM-RETRY
    static bool mem_retry_on() {
        static const bool on = [] { const char* e = std::getenv("B3NATIVE_MEM_RETRY"); return e && *e && *e != '0'; }();
        return on;
    }
    std::map<std::string, int> mem_retries_;   // a route's MEM-RETRY decodes since its header
    std::set<std::string> mem_failed_;         // routes given up after the retry (no render-thread load of them)
    std::set<std::string> mem_seg_told_;
    std::string retry_route;                   // (preload: a failed load's route, retried once its workers are gone)
    std::uint64_t mem_retry_n_ = 0, mem_retry_ok_ = 0, mem_gave_up_ = 0;
    // the route's load failed for memory (`route` was want_route): retried once (true), else given up
    bool mem_retry(b3gfx::Device& dev, const std::string& route) {
        if (!mem_retry_on() || route.empty()) return false;
        if (++mem_retries_[route] > 1) {
            mem_failed_.insert(route);
            ++mem_gave_up_;
            std::printf("[b3live] REL-2 MEM-RETRY %s: its decode ran out of memory again: given up (retries %llu, loaded after one %llu, "
                        "given up %llu); the race runs without its world, nothing loads it on the render thread; heap %.1f MB\n",
                        route.c_str(), (unsigned long long)mem_retry_n_, (unsigned long long)mem_retry_ok_, (unsigned long long)mem_gave_up_, heap_mb());
            std::fflush(stdout);
            return false;
        }
        ++mem_retry_n_;
        fast_.reset();   // (the failed load's workers, their GS memories and their models: gone before anything else)
        const double mb0 = heap_mb();
        mem_evict("MEM-RETRY", false, 0);
        view.room_prefetch_drop();
        std::printf("[b3live] REL-2 MEM-RETRY %s: the route's load ran out of memory: its buffers freed, the caches dropped (heap %.1f -> %.1f MB); "
                    "decoded once more on the worker\n", route.c_str(), mb0, heap_mb());
        std::fflush(stdout);
        want_route = route;
        start_route(dev);
        return true;
    }
    // want_route's load's workers, started on the car set at once (the route's textures join once its table is read);
    // none with B3NATIVE_FAST_ROUTE=0 (or an HD pack, B3_MODEL_CPU=1)
    void make_fast(b3gfx::Device& dev) {
        fast_.reset();
        if (!View::fast_ok()) return;
        fast_ = fastroute::make_load(&dev, fastroute::current_prio());
        if (view.car_prefetch > 0) {
            view.cars_join();
            std::vector<std::string> paths;
            for (const auto& c : view.cars) paths.push_back(c.path);
            View::fast_car_set(*fast_, std::move(paths), View::car_set_file(want_route), view.car_paint_share);
        }
    }
    // a census asked for (the Vita's meter prints it; with it the next [b3mem] line at once)
    void census_mark(const char* what, const std::string& route) {
#if defined(__vita__)
        if (!b3vita_mem_census_mark) return;
        const std::size_t cut = route.find_last_of("/\\");
        b3vita_mem_census_mark((std::string(what) + (cut == std::string::npos ? route : route.substr(cut + 1))).c_str());
        mem_next_ns = 0;
#else
        (void)what;
        (void)route;
#endif
    }
    // B3NATIVE_ROUTE_MOVIE_DROP=1, default 0: the M1 races' user-memory floor (10-13 MB) is the GPU pool spilling into
    // user memory once CDRAM is full
    static bool movie_drop_on() {
        static const bool on = [] { const char* e = std::getenv("B3NATIVE_ROUTE_MOVIE_DROP"); return e && *e == '1'; }();
        return on;
    }
    void start_route(b3gfx::Device& dev) {
        census_mark("route load ", want_route);
        if (movie_drop_on()) {
            std::size_t pics = 0, mapped = 0, handed = 0;
            feed.movie_drop(pics, mapped, handed);
            std::printf("[b3live] MEM-MD route movie drop (B3NATIVE_ROUTE_MOVIE_DROP 1) at %s's load: %zu feed pictures dropped (%zu in GPU-mapped "
                        "blocks), %zu handed images\n", want_route.c_str(), pics, mapped, handed);
            std::fflush(stdout);
        }
        mret_report("the next route's load");
        loadarena::mark(loadarena::kLoad);        // this load's high-water from here
        prep_t0 = b3live::now_ns();
        lc.start = prep_t0;
        view.room_prefetch_drop();   // the showroom's CPU half kept for the car pages
        route_building().store(true, std::memory_order_release);   // fastforward.h: until the worker returns
        make_fast(dev);
        prep_job = std::async(std::launch::async, [route = want_route, game = view.game, fast = fast_] {
            auto low = [] { SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW); };   // below the game's thread (as the render thread on Windows)
            if (fast) fastroute::place_decode_thread(*fast, low);
            else low();
            struct Done { ~Done() { route_building().store(false, std::memory_order_release); } } done;
            // scenewait checks only: $B3_TEST_ROUTE_DELAY_MS a slow route, $B3_TEST_ROUTE_FAIL=1 one that fails (after
            // the delay)
            static const int delay = [] { const char* e = std::getenv("B3_TEST_ROUTE_DELAY_MS"); return e ? std::atoi(e) : 0; }();
            static const bool fail = [] { const char* e = std::getenv("B3_TEST_ROUTE_FAIL"); return e && e[0] == '1'; }();
            if (delay > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            if (fail) {
                TrackPrep p;
                p.route = route;
                p.why = "B3_TEST_ROUTE_FAIL";
                return p;
            }
            // with B3NATIVE_RACE_EXIT_CLEAR on, a decode out of heap is a failed route (the path above)
            try {
                return View::prepare_track(route, game, fast.get());
            } catch (const std::bad_alloc&) {
                if (!race_exit_clear_on() && !mem_retry_on()) throw;   // (MEM-RETRY needs the failed route too)
                std::printf("[b3live] F2-CRASH route decode out of heap (std::bad_alloc): %s failed\n", route.c_str());
                std::fflush(stdout);
                TrackPrep p;
                p.route = route;
                p.why = "out of memory (std::bad_alloc in the decode)";
                return p;
            }
        });
    }

    // B3NATIVE_MEM_LOG=<seconds> (Vita default 5; elsewhere 0, off): every so many wall seconds the heap in use
    // (malloc's statistics) and the parts the renderer can name
    std::uint64_t mem_next_ns = 0;
    b3live::memlog_quiet::Side memq{"[b3live]"};   // DT-CUT2 #2 (B3NATIVE_MEMLOG_QUIET; b3live/memlog_quiet.h)
    void mem_log() {
        static const double every = [] {
            const char* e = std::getenv("B3NATIVE_MEM_LOG");
#if defined(__vita__)
            return e && *e ? std::atof(e) : 5.0;
#else
            return e && *e ? std::atof(e) : 0.0;
#endif
        }();
        if (every <= 0) return;
        const int mqm = b3live::memlog_quiet::mode();
        const std::uint64_t now = b3live::now_ns();
        if (now < mem_next_ns) {
            // DT-CUT2 #2 (=1): the race's deferred line at once when it is off the screen (the timer and mret_sample
            // untouched)
            if (!(mqm == 1 && memq.deferred && !b3live::memlog_quiet::race_on())) return;
        } else {
            mem_next_ns = now + std::uint64_t(every * 1e9);
            mret_sample();
            if (mqm != 0) memq.banner();
            if (mqm == 1 && memq.skip()) return;   // DT-CUT2 #2: a race on screen
        }
        if (mqm == 1 && memq.take_deferred()) memq.deferred_line();
        if (mqm == 2) memq.begin();   // DT-CUT2 #2 =2: timed when a race is on screen
        const auto f = feed.mem();
        const auto v = view.mem();
        const double M = 1.0 / 1048576.0, heap = heap_mb(), img = double(image_heap_bytes()) * M;
        const auto& dm = View::decode_mem();   // a route decode's buffers (worker), until they are on the device
        const double dfiles = double(dm.files.load(std::memory_order_relaxed)) * M, dgeom = double(dm.geom.load(std::memory_order_relaxed)) * M,
                     dtex = double(dm.tex.load(std::memory_order_relaxed)) * M;
        const double named = double(f.tick_bytes + f.hud_bytes + f.picture_bytes + f.fx_bytes + f.hud_tex_bytes + f.queued_bytes) * M + img +
                             double(v.route_geom + v.route_tex + v.car_file_bytes + v.car_model_bytes) * M + dfiles + dgeom + dtex;
        std::printf("[b3mem] heap %.1f MB%s | feed: ticks %zu %.1f, hud %.1f, movie pictures %zu %.1f, fx %.1f, hud textures %zu %.1f, "
                    "records queued %.1f, decoded ahead %zu | image %.1f | route: geometry %.1f, texture pixels %.1f | cars: files %zu %.1f, "
                    "models %zu %.1f | decode: files %.1f, geometry %.1f, texture pixels %.1f | other %.1f\n",
                    heap, prep_job.valid() ? " (a route decoding)" : "", f.ticks, double(f.tick_bytes) * M, double(f.hud_bytes) * M, f.pictures,
                    double(f.picture_bytes) * M, double(f.fx_bytes) * M, f.hud_tex, double(f.hud_tex_bytes) * M, double(f.queued_bytes) * M,
                    f.ahead, img, double(v.route_geom) * M, double(v.route_tex) * M, v.car_files, double(v.car_file_bytes) * M, v.car_models,
                    double(v.car_model_bytes) * M, dfiles, dgeom, dtex, heap - named);
#if defined(__vita__)
        // the heap's arena and holes (newlib's bins walked under its lock on this thread; no malloc probe)
        if (b3vita_heap_frag) {
            unsigned long long hf[8] = {};
            if (b3vita_heap_frag(hf))
                std::printf("[b3mem] heap holes: arena %.1f MB, in use %.1f, free inside %.1f in %llu chunks, top %.1f, largest free %.1f, "
                            "never reached %.1f, headroom (never reached + largest) %.1f MB%s\n",
                            double(hf[0]) * M, double(hf[1]) * M, double(hf[2]) * M, hf[3], double(hf[4]) * M, double(hf[5]) * M,
                            double(hf[6] >= hf[5] ? hf[6] - hf[5] : 0) * M, double(hf[6]) * M,
                            hf[7] ? " (the walk stopped early)" : "");
        }
        {   // B3NATIVE_LOAD_ARENA: the arenas beside the heap (nothing with the switch off)
            loadarena::Stats a, b;
            if (loadarena::stats(loadarena::kLoad, a) && loadarena::stats(loadarena::kRoute, b))
                std::printf("[b3mem] load arena %.1f of %.0f MB in %llu blocks (peak %.1f, largest hole %.1f), route arena %.1f of %.0f MB in %llu "
                            "blocks (peak %.1f, largest hole %.1f); to the heap %llu + %llu allocations (%.1f + %.1f MB); heap carved %.1f MB\n",
                            a.mb(1), a.mb(0), a.v[3], a.mb(2), a.mb(7), b.mb(1), b.mb(0), b.v[3], b.mb(2), b.mb(7), a.v[5], b.v[5], a.mb(6), b.mb(6),
                            double(loadarena::carved()) / 1048576.0);
        }
#endif
        std::fflush(stdout);
        if (mqm == 2) memq.end();   // DT-CUT2 #2 =2
    }
    void update(b3gfx::Device& dev) {
        mem_log();
        if (o.route_header) preload(dev);
        // vehicles queued from the newest tick (ahead of the shown one), loaded by draw_list's prefetch_load
        if (!view.route.empty() && !feed.empty() && !fin_pending) view.prefetch_cars(feed.models().heads, feed.at(feed.last()).vehicles);
        scene_busy().store(async_routes && route_pending(), std::memory_order_relaxed);   // fastforward.h
        // fastforward.h: a scene wait asked for the race's vehicles: loaded here, before the race is shown (the game is
        // held until done or the wait's cap)
        if (const std::uint32_t asked = vehicles_preload_asked().load(std::memory_order_acquire);
            asked != vehicles_preload_done().load(std::memory_order_acquire) && !route_pending()) {
            static const bool off = [] { const char* e = std::getenv("B3_PRELOAD"); return e && e[0] == '0'; }();
            static const std::vector<Vehicle> none;
            const std::vector<Vehicle>& vs = feed.empty() ? none : feed.at(feed.last()).vehicles;
            if (!off && !vs.empty() && vehicles_preload_open().load(std::memory_order_acquire)) {
                const std::uint64_t t0 = b3live::now_ns();
                std::string stop;
                vehicles_preload_running().store(true, std::memory_order_release);   // scenewait (fastforward.h)
                const int n = view.preload_vehicles(dev, vs, feed.models().heads, 2000.0,
                                                    [] { return vehicles_preload_open().load(std::memory_order_acquire); }, stop);
                vehicles_preload_running().store(false, std::memory_order_release);
                const b3asset::HdDecodedStats hs = b3asset::hd_decoded_stats();
                const b3asset::HdCacheStats cs = b3asset::hd_cache_stats();   // hdcache
                std::printf("[b3live] vehicles preloaded: %d models, %.0f ms (%zu vehicles)%s%s; HD decodes held %.0f of %.0f MB, %llu dropped so far; "
                            "HD prepared for %d vehicle files in %.0f ms%s (process %.0f -> %.0f MB, private %.0f -> %.0f MB); HD cache %llu read, %llu converted so far\n",
                            n, double(b3live::now_ns() - t0) / 1e6, vs.size(), stop.empty() ? "" : "; stopped: ", stop.c_str(),
                            double(hs.bytes) / 1048576.0, double(hs.budget) / 1048576.0, static_cast<unsigned long long>(hs.evicted),
                            view.hd_prefetched, view.hd_prefetch_ms, view.hd_prefetch_cut ? " (stopped: the wait or its budget)" : "",
                            view.hd_prefetch_mem[0].resident_mb, view.hd_prefetch_mem[1].resident_mb, view.hd_prefetch_mem[0].private_mb,
                            view.hd_prefetch_mem[1].private_mb, static_cast<unsigned long long>(cs.hits), static_cast<unsigned long long>(cs.misses));
                std::fflush(stdout);
            }
            std::uint32_t done = vehicles_preload_done().load(std::memory_order_acquire);
            while (done < asked && !vehicles_preload_done().compare_exchange_weak(done, asked, std::memory_order_acq_rel)) {}
        }
        const auto& s = feed.segment();
        if (!s.active || feed.empty()) return;
        // the header's route is this segment's: drawn from its first tick, no sample matching or rescore
        if (matched_seg != s.id && !header_route.empty() && header_route == view.route && view.route_size == s.route_size &&
            view.route_units == s.route_units) {
            matched_seg = s.id;
            rescored = true;
            std::printf("[b3live] segment %llu (from poll %u): route %s from the header\n", static_cast<unsigned long long>(s.id),
                        feed.at(std::max(s.first, feed.first())).poll, view.route.c_str());
            std::fflush(stdout);
            return;
        }
        // (not while the header's route is on its way from the worker)
        const bool first_match = matched_seg != s.id && s.race_ticks >= kRouteTicks && !loading_route();
        const bool rescore = matched_seg == s.id && !rescored && s.race_ticks >= kRescoreTicks;
        if (!first_match && !rescore) return;
        const std::size_t lo = std::max(s.first, feed.first());
        std::vector<const Tick*> samples;
        for (const Tick* t : route_samples(FeedIndex{feed}, lo, feed.last())) if (race_tick(*t)) samples.push_back(t);
        const std::string route = find_route(o.game, s.route_size, s.route_units, samples);
        if (first_match) { matched_seg = s.id; rescored = false; } else rescored = true;
        if (route.empty()) {
            std::fprintf(stderr, "[b3live] no TRACKS/*/*/STATIC.DAT with size %u and %d units under %s\n", s.route_size, s.route_units, o.game.c_str());
            view.clear(dev);
            return;
        }
        if (route == view.route) return;
        if (mem_retry_on()) {   // never this thread's own load of a route the worker decodes or that ran out of memory
            const bool pending = route == want_route && (prep_job.valid() || fin_pending || early_prep);
            if (!pending && first_match && mem_failed_.count(route) && !prep_job.valid() && !early_prep && !fin_pending) {
                // a new segment of a given-up route (a restart: no new header): one fresh decode on the worker (and its
                // one retry), never this thread's own load
                mem_failed_.erase(route);
                mem_retries_.erase(route);
                std::printf("[b3live] REL-2 MEM-RETRY: a new segment of %s (given up before): decoded once more on the worker\n", route.c_str());
                std::fflush(stdout);
                want_route = route;
                start_route(dev);
                return;
            }
            if (pending || mem_failed_.count(route)) {
                if (mem_seg_told_.insert(route + (pending ? "|p" : "|f")).second) {
                    std::printf("[b3live] REL-2 MEM-RETRY: the segment's %s of %s skipped (%s)\n", first_match ? "match" : "rescore", route.c_str(),
                                pending ? "the worker's decode of it is running" : "its load ran out of memory twice: no load on the render thread");
                    std::fflush(stdout);
                }
                return;
            }
        }
        const std::uint64_t t0 = b3live::now_ns();
        view.clear(dev);
        std::string why;
        view.load_race_time = feed.empty() ? 0 : feed.at(feed.last()).race_time.race;   // the race's own choice
        if (!oom_soft(dev, route, "the segment's route load", [&] { return view.load_track(dev, route, &why); })) {
            std::fprintf(stderr, "[b3live] %s: %s\n", route.c_str(), why.c_str());
            view.clear(dev);
            return;
        }
        const double ms = double(b3live::now_ns() - t0) / 1e6;
        load_ms_total += ms;
        ++loads;
        std::printf("[b3live] segment %llu (from poll %u): route %s loaded in %.0f ms%s\n", static_cast<unsigned long long>(s.id),
                    feed.at(lo).poll, route.c_str(), ms, rescore ? " (rescored with 10 s of camera samples)" : "");
        std::fflush(stdout);
    }

    // The frame at absolute tick position x (index + fraction), within the current segment.
    double lead_max = 0;   // ticks the display may run past the newest tick (extrapolated from the last two)
    // `cap` (perf1's correction blend): the frame as it was computed with the ticks up to index `cap` only WP-M
    // `motion_only`: frame_at's (a frame that draws no list)
    bool frame(double x, bool interpolate, Frame& f, std::size_t cap = ~std::size_t(0), bool motion_only = false) const {
        if (!ready()) return false;
        const std::size_t lo = std::max(shot_seg ? shot_seg->first : feed.segment().first, feed.first());
        const std::size_t hi = std::min(shot_seg ? std::min(feed.last(), shot_seg->last_race) : feed.last(), cap);
        if (hi < lo) return false;
        x = std::clamp(x, double(lo), double(hi) + (interpolate && hi > lo ? lead_max : 0.0));
        const bool fab = b3live::frameat_bins() > 0;   // the parts below timed (off: no clock read)
        auto fa_t = [fab]() -> std::uint64_t { return fab ? b3live::now_ns() : 0; };
        auto fa_add = [fab](int k, std::uint64_t t0) { if (fab) b3live::loop_phase_add(k, b3live::now_ns() - t0); };
        if (x > double(hi)) {   // past the newest tick (frac in (1, 1 + lead] from ticks hi - 1 and hi)
            if (fab) b3live::loop_phase_add(b3live::kLpFaLeadN, 1);
            const SegTicks seg(feed, lo, hi);
            // the newest tick's own state (HUD, visibility, effects, which cars and props there are) ...
            f = frame_at(seg, hi, 0.0, true, kCameraKeyReach, true, motion_only);
            // ... with the motion extrapolated from the last two ticks: cameras, cars matched by id and model, dynamic
            // props by placement
            const Frame e = frame_at(seg, hi - 1, x - double(hi - 1), true, kCameraKeyReach, true, motion_only);
            std::uint64_t t0 = fa_t();
            view.frame_lights(seg, hi, 0.0, f);   // taillights (the newest tick's lights, as its state above)
            fa_add(b3live::kLpFaLights, t0);
            f.tick = e.tick;
            f.alpha = e.alpha;
            f.cam = e.cam;
            if (f.split && e.split) f.cam2 = e.cam2;
            f.fx.now = e.fx.now;
            f.anim_now = e.anim_now;
            for (auto& v : f.vehicles)
                for (const auto& w : e.vehicles)
                    if (w.id == v.id && w.data == v.data) {   // the motion only (lerp's fields)
                        v.main = w.main;
                        v.body = w.body;
                        for (int k = 0; k < v.nwheel && k < w.nwheel; ++k) v.wheel[k] = w.wheel[k];
                        for (int k = 0; k < v.nbit && k < w.nbit; ++k) v.bit[k] = w.bit[k];
                        v.spin = w.spin;
                        v.steer = w.steer;
                        v.speed = w.speed;
                        if (v.zones_valid && w.zones_valid) {
                            std::memcpy(v.zone, w.zone, sizeof v.zone);
                            std::memcpy(v.bit_zone, w.bit_zone, sizeof v.bit_zone);
                        }
                        v.shadow.ess = w.shadow.ess;
                        std::memcpy(v.shadow.normal, w.shadow.normal, sizeof v.shadow.normal);
                        v.shadow.dist = w.shadow.dist;
                        break;
                    }
            for (auto& q : f.props)
                for (const auto& w : e.props) if (w.placement == q.placement) { q.m = w.m; break; }
            f.time_attack = e.time_attack;   // the lap's time at the displayed instant
            f.lap_index = e.lap_index;
            f.lap_time = e.lap_time;
            t0 = fa_t();
            crash_hold(f, hi, lo);               // CRASH CAMERA Off (as a game camera)
            fa_add(b3live::kLpFaHold, t0);
            view.chase_clock = double(feed.at(hi).poll) + (x - double(hi));   // the offsets' easing clock
            t0 = fa_t();
            view.apply_fov(f.cam, f.vehicles);   // as interpolated frames (the drawn-only FOV and its dolly)
            fa_add(b3live::kLpFaFov, t0);
            t0 = fa_t();
            race_orbit(f, hi, 0.0, hi);          // the newest tick's look
            fa_add(b3live::kLpFaOrbit, t0);
            return true;
        }
        const std::size_t i = std::size_t(std::floor(x));
        const SegTicks seg(feed, lo, hi);
        f = frame_at(seg, i, x - double(i), interpolate, kCameraKeyReach, true, motion_only);
        std::uint64_t t0 = fa_t();
        view.frame_lights(seg, i, f.alpha, f);   // taillights
        fa_add(b3live::kLpFaLights, t0);
        t0 = fa_t();
        crash_hold(f, i, lo);                // CRASH CAMERA Off
        fa_add(b3live::kLpFaHold, t0);
        view.chase_clock = double(feed.at(i).poll) + (x - double(i));
        t0 = fa_t();
        view.apply_fov(f.cam, f.vehicles);
        fa_add(b3live::kLpFaFov, t0);
        t0 = fa_t();
        race_orbit(f, i, interpolate ? x - double(i) : 0.0, hi);
        fa_add(b3live::kLpFaOrbit, t0);
        return true;
    }

    // DT-CUT2 #4 / #1 (B3NATIVE_FRAME_INTO=1|2, B3NATIVE_FRAME_INPLACE=1|2; default 0: slot_reset is `f = Frame{}` and
    // race_frame is frame())
    //   #1 the parked frame of the same tick object
    //   #4 INTO: else built over the parked frame's storage (frame_at_into);
    struct FrameReuse {
        int into = frame_into_mode(), inplace = frame_inplace_mode();
        struct Key {
            std::uint64_t gen = 0;
            std::size_t i = 0;
            const Tick* a = nullptr;
            std::uint32_t poll = 0;
            bool interpolate = false, ok = false;
            bool reused = false;   // (the frame was made again in place: a reuse over it is a chain)
        } key[2];
        // [4]: the slots' parked frames (made at the first reset with a switch on); [2 + slot]: INPLACE=2's in-place
        // frame (not drawn: frame_at's is), parked by slot_reset in the drawn one's place
        std::unique_ptr<Frame[]> keep;
        bool parked[2] = {false, false}, alt[2] = {false, false};
        std::uint64_t next = 0;
        std::uint64_t passes = 0, between = 0, hits = 0, between_hits = 0, lead = 0, built_into = 0, built_at = 0, chains = 0;
        std::uint64_t miss[4] = {};   // the slot written another way, another tick, blend / photo / interpolate
        std::uint64_t into_checked = 0, into_bad = 0, inplace_checked = 0, inplace_bad = 0;
    } fr2;
    void slot_reset(Frame& f, int slot) {
        FrameReuse& r = fr2;
        if (!r.into && !r.inplace) {
            f = Frame{};
            return;
        }
        slot &= 1;
        if (!r.keep) r.keep = std::make_unique<Frame[]>(4);
        if (f.reuse_gen != 0) {   // built here: parked (its storage, or itself for a reuse)
            if (r.alt[slot] && r.keep[2 + slot].reuse_gen == f.reuse_gen) r.keep[slot] = std::move(r.keep[2 + slot]);   // (INPLACE=2)
            else r.keep[slot] = std::move(f);
            r.parked[slot] = true;
        } else if (r.parked[slot]) {   // (an older parked frame no build took: let go)
            r.keep[slot] = Frame{};
            r.parked[slot] = false;
        }
        if (r.alt[slot]) {
            r.keep[2 + slot] = Frame{};
            r.alt[slot] = false;
        }
        f = Frame{};
    }
    // `ok`: the motion blend off (MotionBlend::ms <= 0: apply leaves the frame) and no photo mode (photo_frame's
    // lod_pos)
    bool race_frame(double x, bool interpolate, Frame& f, int slot, bool motion_only, bool ok) {
        FrameReuse& r = fr2;
        if (!r.into && !r.inplace) return frame(x, interpolate, f, ~std::size_t(0), motion_only);
        slot &= 1;
        const bool parked = r.parked[slot] && r.keep;
        r.parked[slot] = false;
        if (r.alt[slot]) {   // (slot_reset lets it go; here only if no reset came between)
            r.keep[2 + slot] = Frame{};
            r.alt[slot] = false;
        }
        auto let_go = [&] { if (parked) r.keep[slot] = Frame{}; };
        if (motion_only || !ready()) {
            let_go();
            return frame(x, interpolate, f, ~std::size_t(0), motion_only);
        }
        const std::size_t lo = std::max(shot_seg ? shot_seg->first : feed.segment().first, feed.first());
        const std::size_t hi = shot_seg ? std::min(feed.last(), shot_seg->last_race) : feed.last();   // (frame()'s, no cap)
        if (hi < lo) {
            let_go();
            return false;
        }
        x = std::clamp(x, double(lo), double(hi) + (interpolate && hi > lo ? lead_max : 0.0));
        if (x > double(hi)) {   // lat1's lead path: frame() (x clamped as it clamps it)
            let_go();
            ++r.lead;
            return frame(x, interpolate, f, ~std::size_t(0), false);
        }
        const bool fab = b3live::frameat_bins() > 0;   // CRASH60-D E (frame()'s bins)
        auto fa_t = [fab]() -> std::uint64_t { return fab ? b3live::now_ns() : 0; };
        auto fa_add = [fab](int k, std::uint64_t t0) { if (fab) b3live::loop_phase_add(k, b3live::now_ns() - t0); };
        const std::size_t i = std::size_t(std::floor(x));
        const double frac = x - double(i);
        const SegTicks seg(feed, lo, hi);
        const Tick& a = seg.at(i);
        int why = -1;   // #1: -1 reused, else the miss's reason (FrameReuse::miss)
        if (r.inplace) {
            const FrameReuse::Key& k = r.key[slot];
            const Frame* p = parked ? &r.keep[slot] : nullptr;
            if (!p || k.gen == 0 || p->reuse_gen != k.gen) why = 0;
            else if (k.i != i || k.a != &a || k.poll != a.poll) why = 1;
            else if (!k.ok || !ok || k.interpolate != interpolate) why = 2;
            else if (p->split || p->tick != i || p->vehicles.size() < a.vehicles.size() || p->props.size() != a.props.size() ||
                     p->anim.size() != a.anim.size())
                why = 3;
        }
        const bool hit = r.inplace && why < 0;
        ++r.passes;
        if (hit) {   // #1: made again in place
            f = std::move(r.keep[slot]);
            frame_at_inplace(seg, i, frac, interpolate, kCameraKeyReach, true, f);
            std::uint64_t t0 = fa_t();
            view.frame_lights(seg, i, f.alpha, f);   // taillights
            fa_add(b3live::kLpFaLights, t0);
            if (r.inplace == 2) {   // =2: frame_at's (used)
                Frame g = frame_at(seg, i, frac, interpolate, kCameraKeyReach, true, false);
                view.frame_lights(seg, i, g.alpha, g);
                frame_reuse_check(true, f, g);
                r.keep[2 + slot] = std::move(f);   // the in-place frame: parked by slot_reset for the slot's next pass
                r.alt[slot] = true;
                f = std::move(g);
            }
        } else {
            if (r.inplace) ++r.miss[why];
            if (r.into) {   // #4: over the parked frame's storage
                if (parked) f = std::move(r.keep[slot]);
                frame_at_into(seg, i, frac, interpolate, kCameraKeyReach, true, false, f);
                ++r.built_into;
                if (r.into == 2) {   // =2: frame_at's (used)
                    Frame g = frame_at(seg, i, frac, interpolate, kCameraKeyReach, true, false);
                    frame_reuse_check(false, f, g);
                    f = std::move(g);
                }
            } else {
                let_go();
                f = frame_at(seg, i, frac, interpolate, kCameraKeyReach, true, false);
                ++r.built_at;
            }
            std::uint64_t t0 = fa_t();
            view.frame_lights(seg, i, f.alpha, f);   // taillights
            fa_add(b3live::kLpFaLights, t0);
        }
        const bool chain = hit && r.key[slot].reused;   // (a reuse over a frame itself made in place)
        f.reuse_gen = ++r.next;
        if (r.alt[slot]) r.keep[2 + slot].reuse_gen = f.reuse_gen;   // (INPLACE=2: the in-place frame parks in f's place)
        r.key[slot] = FrameReuse::Key{f.reuse_gen, i, &a, a.poll, interpolate, ok, hit};
        const bool between = f.alpha > 0.0f;   // (an in-between frame; a tick frame has alpha 0)
        r.between += between;
        if (hit) {
            ++r.hits;
            r.between_hits += between;
            r.chains += chain;
        }
        // frame()'s steps after frame_at
        std::uint64_t t0 = fa_t();
        crash_hold(f, i, lo);                // CRASH CAMERA Off
        fa_add(b3live::kLpFaHold, t0);
        view.chase_clock = double(feed.at(i).poll) + (x - double(i));
        t0 = fa_t();
        view.apply_fov(f.cam, f.vehicles);
        fa_add(b3live::kLpFaFov, t0);
        t0 = fa_t();
        race_orbit(f, i, interpolate ? x - double(i) : 0.0, hi);
        fa_add(b3live::kLpFaOrbit, t0);
        if (r.passes % 1200 == 0) frame_reuse_log(false);
        return true;
    }
    void frame_reuse_check(bool inplace, const Frame& f, const Frame& g) {   // (=2: g frame_at's)
        FrameReuse& r = fr2;
        std::string why;
        const bool same = frame_same(f, g, &why);
        ++(inplace ? r.inplace_checked : r.into_checked);
        if (same) return;
        const std::uint64_t bad = ++(inplace ? r.inplace_bad : r.into_bad);
        if (bad <= 8) {
            std::printf("[b3live] DT-CUT2 frame %s check (B3NATIVE_FRAME_%s %d): pass %llu (tick %zu, alpha %.4f) differs from frame_at's at %s\n",
                        inplace ? "inplace" : "into", inplace ? "INPLACE" : "INTO", inplace ? r.inplace : r.into, (unsigned long long)r.passes, g.tick,
                        double(g.alpha), why.c_str());
            std::fflush(stdout);
        }
    }
    void frame_reuse_log(bool at_exit) const {
        const FrameReuse& r = fr2;
        auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
        if (r.into)
            std::printf("[b3live] DT-CUT2 frame into (B3NATIVE_FRAME_INTO %d)%s: %llu passes, %llu built into the slot's storage (%llu made again "
                        "in place by FRAME_INPLACE; %llu lead-path frames as before); check %llu compared, %llu differ\n", r.into,
                        at_exit ? " at exit" : "", u(r.passes), u(r.built_into), u(r.hits), u(r.lead), u(r.into_checked), u(r.into_bad));
        if (r.inplace)
            std::printf("[b3live] DT-CUT2 frame inplace (B3NATIVE_FRAME_INPLACE %d)%s: %llu passes, %llu reused (%llu of the %llu in-between "
                        "passes, %.1f%%; in-between: alpha > 0; %llu over a frame itself made in place); misses: the slot written another way "
                        "%llu, another tick %llu, blend / photo / interpolate %llu, split / sizes %llu (%llu built by frame_at); %llu lead-path "
                        "frames as before; check %llu reused passes compared, %llu differ\n", r.inplace, at_exit ? " at exit" : "", u(r.passes),
                        u(r.hits), u(r.between_hits), u(r.between), r.between ? 100.0 * double(r.between_hits) / double(r.between) : 0.0,
                        u(r.chains), u(r.miss[0]), u(r.miss[1]), u(r.miss[2]),
                        u(r.miss[3]), u(r.built_at), u(r.lead), u(r.inplace_checked), u(r.inplace_bad));
        std::fflush(stdout);
    }

    // crashhold.h: CRASH CAMERA Off -- while the game's own crash camera has a share of the view, the chase view of the
    // last tick before it (at most kHoldReach ticks back, from `lo` on) held behind the player's car.
    static constexpr std::size_t kHoldReach = 1800;
    static bool crash_camera_on() {
        if (const char* e = std::getenv("B3_CRASH_CAMERA"); e && (e[0] == '0' || e[0] == '1') && !e[1]) return e[0] == '1';
        return PcPage::instance().settings().crash_camera;
    }
    void crash_hold(Frame& f, std::size_t i, std::size_t lo) const {
        if (f.split || !(f.cam.crash > 0.0f) || crash_camera_on()) return;
        const auto car_of = [](const std::vector<Vehicle>& vs) -> const Vehicle* {
            for (const Vehicle& v : vs) if (v.id == kPlayerRaceCar) return &v;
            return nullptr;
        };
        const Vehicle* now = car_of(f.vehicles);
        if (!now) return;
        for (std::size_t j = i + 1; j-- > lo && i - j <= kHoldReach;) {
            const Tick& t = feed.at(j);
            if (!t.cam.valid || t.cam.chase < 0.999f || t.cam.crash > 0.0f) continue;
            const Vehicle* then = car_of(t.vehicles);
            if (!then) return;
            f.cam = crash_hold_camera(f.cam, t.cam, then->main.r[3], now->main.r[3], f.cam.crash);
            return;
        }
    }

    // orbitcam.h: each player's look round their car, between tick i's offsets and the next's (drawn only; none without
    // the player's input)
    void race_orbit(Frame& f, std::size_t i, double frac, std::size_t hi) const {
        const Tick& a = feed.at(i);
        const Tick& b = feed.at(std::min(i + 1, hi));
        for (int p = 0; p < 2; ++p) {
            if (p == 1 && !f.split) break;
            Camera& cam = p == 0 ? f.cam : f.cam2;
            float o[2];
            orbit_lerp(a.race_orbit[p], b.race_orbit[p], float(frac), o);
            // (not under the finish camera's set pieces: they replace view 0, from the game's view window)
            if ((o[0] != 0.0f || o[1] != 0.0f) && !(p == 0 && (a.finish_cam.on || a.replay_cam.on))) {
                // the walls' eased distance between the ticks' (Tick::race_wall), LOOK's front zoom
                const float wa = a.race_wall[p], wb = b.race_wall[p];
                OrbitDraw draw;
                draw.wall = wa >= 0.0f && wb >= 0.0f ? wa + (wb - wa) * float(frac) : std::max(wa, wb);
                draw.front_zoom = OrbitCam::instance().style() == ChaseOrbit::kLook;
                if (apply_chase_orbit(cam, f.vehicles, p == 0 ? kPlayerRaceCar : kPlayer2RaceCar, o, draw)) f.orbit_away[p] = orbit_marker_away(o);
            }
            // the chase camera's lean, between this tick's and the next's (0 with CAMERA ROLL off) (after the orbit,
            // faded out as the view turns from the game's: orbit_roll_keep)
            const float roll = (a.race_roll[p] + (b.race_roll[p] - a.race_roll[p]) * float(frac)) * orbit_roll_keep(f.orbit_away[p]);
            roll_camera(cam, roll);
            // the markers the game projected with its own camera: shrunk away while the view is rolled (where the
            // renderer re-projects them, they follow the rolled view already)
            if (roll != 0.0f) f.orbit_away[p] = std::max(f.orbit_away[p], roll_marker_away(roll));
            // after the finish, the set pieces' camera (view 0; within a shot between this tick's and the next's, a cut
            // at a new shot); the markers the game projected with its own camera are not drawn then
            if (p == 0 && a.finish_cam.on) {
                const auto& fa = a.finish_cam;
                const auto& fb = b.finish_cam.on && b.finish_cam.shot == fa.shot ? b.finish_cam : fa;
                const float u = float(frac);
                float eye[3], look[3];
                for (int k = 0; k < 3; ++k) {
                    eye[k] = fa.eye[k] + (fb.eye[k] - fa.eye[k]) * u;
                    look[k] = fa.look[k] + (fb.look[k] - fa.look[k]) * u;
                }
                finish_camera(f.cam, eye, look, fa.zoom + (fb.zoom - fa.zoom) * u);
                f.orbit_away[0] = 1.0f;
            }
            // while the game's replay plays, the viewer's angle (view 0; between this tick's and the next's within one
            // cut); the markers the game projected with its own camera are not drawn then
            if (p == 0 && a.replay_cam.on) {
                const auto& ra = a.replay_cam;
                const auto& rb = b.replay_cam.on && b.replay_cam.cut == ra.cut ? b.replay_cam : ra;
                const float u = float(frac);
                float eye[3], look[3];
                for (int k = 0; k < 3; ++k) {
                    eye[k] = ra.eye[k] + (rb.eye[k] - ra.eye[k]) * u;
                    look[k] = ra.look[k] + (rb.look[k] - ra.look[k]) * u;
                }
                if (ra.half_w > 0) { f.cam.half_w = ra.half_w; f.cam.half_h = ra.half_h; }   // (the chase camera's view window)
                finish_camera(f.cam, eye, look, ra.zoom + (rb.zoom - ra.zoom) * u);
                f.orbit_away[0] = 1.0f;
            }
        }
    }

    // outside a race on screen (front end, loading screens, a race's first half second before its route is matched):
    // the 2D of the tick at position x of the whole feed (the HUD frame is per tick, not interpolated).
    bool frontend_frame(double x, Frame& f) const {
        if (feed.empty()) return false;
        x = std::clamp(x, double(feed.first()), double(feed.last()));
        const std::size_t i = std::size_t(std::floor(x));
        const Tick& t = feed.at(i);
        if (!t.hud) return false;
        if (t.fe_car) {   // the car pages: the car and its orbiting camera interpolated as in a race
            std::size_t lo = i, hi = i;
            while (lo > feed.first() && feed.at(lo - 1).fe_car) --lo;
            while (hi < feed.last() && feed.at(hi + 1).fe_car) ++hi;
            f = frame_at(SegTicks(feed, lo, hi), i, x - double(i), true);
            // garagecam.h: the player's turn of the view round the car, between this tick's and the next's
            float o[2];
            orbit_lerp(t.fe_orbit, (i < hi ? feed.at(i + 1) : t).fe_orbit, float(x - double(i)), o);
            if (o[0] != 0.0f || o[1] != 0.0f)
                for (const Vehicle& v : f.vehicles) {
                    float pivot[3];
                    if (v.id == f.fe_car && orbit_pivot(f.cam, v.main, pivot)) orbit_camera(f.cam, pivot, o[0], o[1]);
                    if (v.id == f.fe_car) break;
                }
            return true;
        }
        f = Frame{};
        f.tick = i;
        f.hud = t.hud;
        f.carousel = t.carousel;
        return true;
    }

    // display_aspect: the output's width / height as shown (4/3 for the PS2-shaped 640 x 448 image)
    void params(const Frame& f, float aspect, bool fog, bool spec, b3gfx::FrameParams& fp, float display_aspect = 0) const {
        b3view::frame_params(view.sky, f.cam.m.r[3], f.cam.m.r[2], fog, spec, fp);
        game_view_proj(f.cam, aspect, fp.view_proj);
        view.car_frame(fp);
        view.post_frame(f, display_aspect > 0 ? display_aspect : aspect, fp);
    }

    // ghost.h: Time Attack ghosts. Every tick once, in order, to the recorder (the player's car and the game's lap
    // state, read from the tick); a completed lap better than the file of its track + car replaces it
    records::Run records_run() const {
        records::Run r;
        r.playback = o.replay_playback;
        if (o.gameplay_set) r.gameplay_set = o.gameplay_set();
        r.race_options = race_options_word;   // the race's SELECT OPTIONS (the latest tick's)
        return r;
    }
    std::string ghost_folder() const { return records::folder(o.ghost_dir, records_run()); }
    std::string speedrun_folder() const { return records::folder(o.speedrun_dir, records_run()); }
    std::uint64_t race_options_word = 0;   // records.h: the race's options, from the ticks as they are read
    std::uint64_t ghost_options = 0;       // the options the loaded ghost's folder is for
    ghost::Recorder ghost_rec{[] { const char* e = std::getenv("B3_GHOST_TEST_LAP"); return e ? float(std::atof(e)) : 0.0f; }()};
    ghost::Lap ghost_best;
    std::string ghost_track;       // the route the loaded best lap is for ("" none)
    bool ghost_was_on = false;
    std::size_t ghost_next = 0;    // the next feed index to record
    std::uint64_t ghost_laps = 0, ghost_saved = 0;
    const bool ghost_debug = std::getenv("B3GHOST_DEBUG") != nullptr;
    std::string ghost_debug_last;
    void ghost_load(const std::string& track) {
        view.ghost = nullptr;
        view.ghost_file = -1;
        ghost_track = track;
        ghost_best = ghost::Lap{};
        std::string path;
        if (track.empty() || !ghost::best_for_track(ghost_folder(), track, ghost_best, &path)) return;
        view.cars_join();
        for (std::size_t k = 0; k < view.cars.size(); ++k)
            if (ghost::slug(ghost::last_two(view.cars[k].path), false) == ghost::slug(ghost_best.car, false)) { view.ghost_file = int(k); break; }
        if (view.ghost_file < 0) {
            std::printf("[b3ghost] %s: its car %s is not on this disc: no ghost\n", path.c_str(), ghost_best.car.c_str());
            return;
        }
        view.ghost = &ghost_best;
        std::printf("[b3ghost] ghost for %s: %s, lap %.3f s%s, %zu samples (%s)\n", track.c_str(), ghost_best.car.c_str(), double(ghost_best.time),
                    ghost_best.test ? " (a test lap)" : "", ghost_best.samples.size(), path.c_str());
        std::fflush(stdout);
    }
    void ghost_completed(ghost::Lap& lap) {
        ++ghost_laps;
        lap.track = ghost_track;
        const std::string path = (std::filesystem::path(ghost_folder()) / ghost::file_name(lap.track, lap.car)).string();
        if (!records::writes(o.ghost_dir, records_run())) {   // a replay's lap is not the player's
            std::printf("[b3ghost] lap %llu completed on %s with %s: %.3f s%s: a replay is playing: not saved\n",
                        static_cast<unsigned long long>(ghost_laps), lap.track.c_str(), lap.car.c_str(), double(lap.time), lap.test ? " (a test lap)" : "");
            std::fflush(stdout);
            return;
        }
        ghost::Lap old;
        const bool have_old = ghost::load(path, old);
        const bool better = !have_old || (old.test && !lap.test) || (old.test == lap.test && lap.time < old.time);
        std::printf("[b3ghost] lap %llu completed on %s with %s: %.3f s%s, %zu samples%s\n", static_cast<unsigned long long>(ghost_laps),
                    lap.track.c_str(), lap.car.c_str(), double(lap.time), lap.test ? " (a test lap)" : "", lap.samples.size(),
                    better ? "" : have_old ? " (not better than the saved one)" : "");
        if (better) {
            std::string why;
            if (ghost::save(path, lap, &why)) {
                ++ghost_saved;
                std::printf("[b3ghost] saved to %s\n", path.c_str());
                ghost_load(ghost_track);   // the new best (if it is the track's best) from the next lap on
            } else
                std::fprintf(stderr, "[b3ghost] %s\n", why.c_str());
        }
        std::fflush(stdout);
    }
    // traffic-popin: B3_TRAFFIC_PROBE=1 -- every new race tick through view.h traffic_probe (traffic coming within the
    // 275 m draw radius and leaving it, the fade-in's ticks)
    std::size_t traffic_probed = 0;
    void probe_traffic() {
        static const bool on = std::getenv("B3_TRAFFIC_PROBE") != nullptr;
        if (!on || feed.empty() || !feed.segment().active) return;
        const std::size_t lo = std::max(feed.segment().first, feed.first()), hi = std::min(feed.last(), feed.segment().last_race);
        const SegTicks seg(feed, lo, hi);
        for (std::size_t i = std::max(traffic_probed, lo + 1); i <= hi; ++i) traffic_probe(seg, i);
        traffic_probed = std::max(traffic_probed, hi + 1);
    }

    // after update(): the new ticks to the recorder, the route's best lap loaded when the route changes camfixes
    // (checks: B3_CHASE_TRACE=1)
    std::size_t chase_trace_next = 0;
    void chase_trace() {
        static const int on = [] { const char* e = std::getenv("B3_CHASE_TRACE"); return e && *e ? std::atoi(e) : 0; }();
        if (!on || feed.empty()) return;
        static float prev_d = -1.0f;   // (2: the game camera's distance to the player's car, its jumps logged)
        for (std::size_t i = std::max(chase_trace_next, feed.first()); i <= feed.last(); ++i) {
            const Tick& t = feed.at(i);
            chase_trace_next = i + 1;
            if (!t.cam.valid || !(t.cam.chase > 0.0f) || t.fe_car != 0) continue;
            float b0, r0, b1, r1;
            const std::uint32_t any = chase_target(t.cam, t.vehicles, 0u, b0, r0), own = chase_target(t.cam, t.vehicles, kPlayerRaceCar, b1, r1);
            if (on == 2) {
                const float d = own ? b1 : -1.0f;
                if (d >= 0.0f && prev_d >= 0.0f && std::fabs(d - prev_d) > 0.25f)
                    std::printf("[chase] poll %u: the game camera's distance to the car %.2f -> %.2f m (chase %.2f)\n", t.poll, double(prev_d), double(d),
                                double(t.cam.chase));
                prev_d = d;
            }
            if (any != 0 && any != kPlayerRaceCar)
                std::printf("[chase] poll %u: chase %.2f: the old choice took car %08X at %.1f m (the player's: %s %.1f m)\n", t.poll, double(t.cam.chase), any,
                            double(b0), own ? "ahead at" : "not ahead,", double(own ? b1 : 0.0f));
        }
    }
    void ghosts() {
        const bool on = view.ghost_mode != 0 && !o.ghost_dir.empty();
        if (!on) {
            if (ghost_was_on) { view.ghost = nullptr; view.ghost_file = -1; ghost_track.clear(); ghost_best = ghost::Lap{}; ghost_rec.reset(); }
            ghost_was_on = false;
            ghost_next = feed.empty() ? 0 : feed.last() + 1;
            return;
        }
        const std::string track = ready() ? ghost::last_two(view.route) : std::string();
        if (!feed.empty()) race_options_word = feed.at(feed.last()).race_time.options;   // raceopts
        if (!ghost_was_on || (!track.empty() && (track != ghost_track || race_options_word != ghost_options))) {
            ghost_options = race_options_word;   // (another race's options: their own folder's ghost)
            ghost_load(track);
        }
        ghost_was_on = true;
        if (feed.empty()) return;
        for (std::size_t i = std::max(ghost_next, feed.first()); i <= feed.last(); ++i) {
            const Tick& t = feed.at(i);
            race_options_word = t.race_time.options;   // raceopts
            if (ghost_debug) {   // B3GHOST_DEBUG=1: the lap state on change (the mode, the lap, the logic's vtable)
                char b[160];
                std::snprintf(b, sizeof b, "valid %d time attack %d lap %d of %d logic vtable %08X race %d route %s", int(t.lap.valid),
                              int(t.lap.time_attack), t.lap.index, t.lap.laps, t.logic_vtable, int(race_tick(t)), track.c_str());
                if (ghost_debug_last != b || t.poll % 300 == 0) {
                    std::printf("[b3ghost] poll %u: %s (lap time %.3f)\n", t.poll, b, double(t.lap.time));
                    ghost_debug_last = b;
                }
            }
            ghost::TickInput in;
            in.time_attack = !track.empty() && t.lap.valid && t.lap.time_attack && race_tick(t) && t.replay != 2;   // (not a replay)
            in.index = t.lap.index;
            in.time = t.lap.time;
            for (const Vehicle& v : t.vehicles) {
                if (v.id != kPlayerRaceCar || v.kind != VehicleKind::kRaceCar || v.model < 0 || std::size_t(v.model) >= feed.models().heads.size()) continue;
                const int file = view.car_file(feed.models().heads[std::size_t(v.model)]);
                if (file < 0) break;
                in.have_car = true;
                in.car = ghost::last_two(view.cars[std::size_t(file)].path);
                in.paint = v.paint;
                in.nwheel = v.parts ? std::min(v.nwheel, 6) : 0;
                in.pose.main = v.main;
                in.pose.body = v.body;
                for (int k = 0; k < in.nwheel; ++k) {
                    in.pose.wheel[k] = v.wheel[k];
                    in.pose.wheel_speed = std::max(in.pose.wheel_speed, std::fabs(v.wheel_speed[k]));
                }
                break;
            }
            ghost::Lap done;
            if (ghost_rec.step(in, &done)) ghost_completed(done);
        }
        ghost_next = feed.last() + 1;
    }

    static std::uint32_t b3_f32_bits(float x) { std::uint32_t b; std::memcpy(&b, &x, 4); return b; }   // shot logs

    // speedrun.h: the speedrun timer. Every tick once, in order, to the tracker (the game's CB3Score timing, read from
    // the tick; the player's car and the route)
    speedrun::Tracker sr_tracker;
    bool sr_was_on = false;
    std::map<std::string, speedrun::Best> sr_bests;   // by file name: the kept best (time kNone: none), loaded once
    const bool sr_debug = std::getenv("B3_SPEEDRUN_DEBUG") != nullptr;
    std::string sr_debug_last;
    std::string sr_car;   // the player's car as last known in this event (a tick without it keeps it)
    std::string player_car(const Tick& t) {   // the player's race car's file ("COMP/CAR1.BGV"), "" unknown
        for (const Vehicle& v : t.vehicles) {
            if (v.id != kPlayerRaceCar || v.kind != VehicleKind::kRaceCar || v.model < 0 || std::size_t(v.model) >= feed.models().heads.size()) continue;
            const int file = view.car_file(feed.models().heads[std::size_t(v.model)]);
            return file < 0 ? std::string() : ghost::last_two(view.cars[std::size_t(file)].path);
        }
        return {};
    }
    speedrun::Best& sr_best(speedrun::Mode m, const std::string& track, const std::string& car, int laps) {
        const std::string name = speedrun::file_name(m, track, car, laps);
        auto it = sr_bests.find(name);
        if (it != sr_bests.end()) return it->second;
        speedrun::Best b;
        b.key = speedrun::event_key(m, track, car, laps);
        if (!o.speedrun_dir.empty()) {
            const std::string path = (std::filesystem::path(speedrun_folder()) / name).string();
            std::string why;
            speedrun::Best f;
            if (speedrun::load(path, f, &why) && f.key == b.key) {
                b = f;
                std::printf("[speedrun] best of %s: %s, best lap %s (%s)\n", b.key.c_str(), speedrun::time_text(b.time).c_str(),
                            speedrun::time_text(b.best_lap).c_str(), path.c_str());
            } else if (std::filesystem::exists(path)) {
                std::fprintf(stderr, "[speedrun] %s: %s (ignored)\n", path.c_str(), why.empty() ? "another event's key" : why.c_str());
            }
        }
        return sr_bests.emplace(name, b).first->second;
    }
    void sr_result(const speedrun::Result& r) {
        speedrun::Best& b = sr_best(r.mode, r.track, r.car, r.laps);
        bool better = false;
        if (r.kind == speedrun::Mark::kFinish) {
            std::printf("[speedrun] finished %s in %s (%.6f s)\n", b.key.c_str(), speedrun::time_text(r.time).c_str(), double(r.time));
            for (std::size_t k = 0; k < r.splits.size(); ++k)
                std::printf("[speedrun]   lap %zu: %s (%.6f s)\n", k + 1, speedrun::time_text(r.splits[k]).c_str(), double(r.splits[k]));
            if (r.time < b.time) { b.time = r.time; b.splits = r.splits; better = true; }
            for (float s : r.splits) if (s > 0 && s < b.best_lap) { b.best_lap = s; better = true; }
        } else {
            std::printf("[speedrun] lap of %s: %s (%.6f s)\n", b.key.c_str(), speedrun::time_text(r.time).c_str(), double(r.time));
            if (r.time < b.best_lap) { b.best_lap = r.time; better = true; }
        }
        if (!better) return;
        std::printf("[speedrun] a new best for %s\n", b.key.c_str());
        if (o.speedrun_dir.empty()) return;
        if (!records::writes(o.speedrun_dir, records_run())) {   // a replay's time is not the player's
            std::printf("[speedrun] a replay is playing: not saved\n");
            return;
        }
        const std::string path = (std::filesystem::path(speedrun_folder()) / speedrun::file_name(r.mode, r.track, r.car, r.laps)).string();
        std::string why;
        if (speedrun::save(path, b, &why)) std::printf("[speedrun] saved to %s\n", path.c_str());
        else std::fprintf(stderr, "[speedrun] %s\n", why.c_str());
    }
    // the tracker sees every tick as the feed keeps it (LiveFeed::on_push: none missed however long a frame or a shot
    // takes); setting 0: no hook, nothing kept
    void speedrun_ticks(int setting) {
        if (setting <= 0) {
            if (sr_was_on) { sr_tracker = speedrun::Tracker{}; sr_bests.clear(); sr_car.clear(); feed.on_push = nullptr; }
            sr_was_on = false;
            return;
        }
        if (!sr_was_on) feed.on_push = [this](const Tick& t) { sr_tick(t); };
        sr_was_on = true;
    }
    void sr_tick(const Tick& t) {
        race_options_word = t.race_time.options;   // raceopts (records.h)
        const std::string track = !view.route.empty() ? ghost::last_two(view.route) : std::string();
        speedrun::TickIn in;
        in.poll = t.poll;
        in.race = !track.empty() && race_tick(t) && t.replay != 2;   // (the game's replay of a race is no race of the player's)
        in.s = t.score;
        in.track = track;
        in.car = player_car(t);
        if (!in.race) sr_car.clear();
        else if (in.car.empty()) in.car = sr_car;
        else sr_car = in.car;
        const speedrun::Mode m = t.score.valid ? speedrun::mode_of(t.score.logic) : speedrun::Mode::kNone;
        const speedrun::Best* best = in.race && m != speedrun::Mode::kNone && !in.car.empty() ? &sr_best(m, track, in.car, t.score.laps) : nullptr;
        if (sr_debug) {   // B3_SPEEDRUN_DEBUG=1: the game's timing on change (and every 300 polls)
            char b[200];
            std::snprintf(b, sizeof b, "logic %08X race %d state %d finish %d lap %d done %d laps %d", t.score.logic, in.race ? 1 : 0,
                          t.score.state, t.score.finish, t.score.lap, t.score.laps_done, t.score.laps);
            if (sr_debug_last != b || t.poll % 300 == 0) {
                std::printf("[speedrun] poll %u: %s, race time %.6f (%s), lap time %.6f, game timer %.6f\n", t.poll, b, double(t.score.time),
                            speedrun::time_text(t.score.time).c_str(), double(t.score.lap_time), double(t.now));
                sr_debug_last = b;
            }
        }
        speedrun::Result r;
        const std::size_t nm = sr_tracker.marks().size();
        if (sr_tracker.step(in, best, &r)) sr_result(r);
        for (std::size_t k = nm; k < sr_tracker.marks().size(); ++k) {
            const speedrun::Mark& mk = sr_tracker.marks()[k];
            static const char* const kind[] = {"reset", "start", "lap", "finish", "out"};
            std::string what = kind[mk.kind];
            if (mk.kind == speedrun::Mark::kLap) what += " " + std::to_string(mk.lap) + " " + speedrun::time_text(mk.time);
            if (mk.kind == speedrun::Mark::kFinish) what += " " + speedrun::time_text(mk.time);
            std::printf("[speedrun] poll %u: %s (race time %.6f, %s)\n", mk.poll, what.c_str(), double(t.score.time), in.car.c_str());
        }
    }
    // the panel's rows for the tick at feed index i (empty: no timer there)
    std::vector<speedrun::Row> speedrun_rows(int setting, std::size_t i) const {
        if (setting <= 0 || feed.empty() || i < feed.first() || i > feed.last() || !ready()) return {};
        const Tick& t = feed.at(i);
        if (!race_tick(t) || !t.score.valid) return {};
        return speedrun::rows(setting, speedrun::mode_of(t.score.logic), t.score, sr_tracker.marks_at(t.poll));
    }

    // Photo mode (photomode.h): the frame's scene from the free camera `pc` -- the 3D only (no HUD, no pause menu)
    void photo_frame(b3gfx::Device& dev, Frame& f, const Camera& pc, float aspect, bool fog, bool spec, b3gfx::FrameParams& fp,
                     std::vector<b3gfx::DrawItem>& items, float display_aspect = 0) {
        b3view::frame_params(view.sky, pc.m.r[3], pc.m.r[2], fog, spec, fp);
        game_view_proj(pc, aspect, fp.view_proj);
        view.car_frame(fp);
        for (int k = 0; k < 3; ++k) f.cam.lod_pos[k] = pc.m.r[3][k];   // the LOD choice (game_lod) from the free camera
        const bool blur = view.show_blur;
        view.show_blur = false;
        view.free_view = true;
        view.corona_view = &pc;
        view.post_frame(f, display_aspect > 0 ? display_aspect : aspect, fp);
        view.render_aspect = aspect;
        view.draw_list(dev, f, feed.models().heads, false, fp.eye, items);
        view.corona_view = nullptr;
        view.free_view = false;
        view.show_blur = blur;
    }
    // the player's car's position in `f` (its focus target; nullptr: not there)
    static const float* player_car(const Frame& f) {
        for (const Vehicle& v : f.vehicles)
            if (v.id == kPlayerRaceCar && v.kind == VehicleKind::kRaceCar) return v.body.r[3];
        return nullptr;
    }
};

// racetime.h DriverLabels: DRIVER LABELS over the rival cars of a race frame, under the HUD (View::host_ui_list slot 1)
int driver_labels_mode() {
    if (const char* e = std::getenv("B3_DRIVER_LABELS"); e && e[0] >= '0' && e[0] <= '3' && !e[1]) return e[0] - '0';
    return std::clamp(PcPage::instance().settings().driver_labels, 0, 3);
}
void driver_labels_list(LiveScene& ls, DriverLabels& dl, b3gfx::Device& dev, const Frame& f, const float view_proj[16], float aspect,
                        std::vector<b3gfx::DrawItem>& items, int h, int w) {
    const int mode = driver_labels_mode();
    if (mode == kDriverLabelsOff || f.split || ls.feed.empty() || !(f.cam.chase > 0.5f)) return;
    if (ls.feed.at(std::min<std::size_t>(f.tick, ls.feed.last())).score.state != 2) return;
    const std::vector<DriverLabel> labels = driver_labels_place(f.vehicles, view_proj, aspect);
    ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
    ls.view.host_ui_list(dev, dl.ui(ls.feed.at(ls.feed.last()).host_fonts, ls.feed.models().hud.textures, labels, mode,
                                    PcPage::instance().settings().speed_units),
                         aspect, items, h, w, 1);
}

// racetime.h: the track page's DAY / NIGHT label for the record `rt`: the device in use, the TIME OF DAY action's first
// key and gamepad input, the PC SETTINGS language; what Default gives is the view's TIME OF DAY ($B3_NIGHT too)
std::shared_ptr<const HostUi> race_time_ui(RaceTimeLabel& label, const LiveScene& ls, PcPage& page, const HostRaceTime& rt) {
    if (ls.feed.empty()) return nullptr;
    const b3native::input::Controls c = NativePad::instance().controls();
    constexpr std::size_t a = std::size_t(b3native::input::PortAction::RaceTime);
    const std::uint16_t key = c.port.keys[a].empty() ? 0 : c.port.keys[a].front();
    const b3native::input::PadInput pad = c.port.pad[a].empty() ? b3native::input::PadInput::None : c.port.pad[a].front();
    return label.ui(ls.feed.at(ls.feed.last()).host_fonts, ls.feed.models().hud.textures, rt.label_choice, rt.label_opacity,
                    ls.view.night.on, ls.view.prompt_device, key, pad, page.ui_language());
}

// paintsel.h: the PAINT prompt on SELECT CAR for the record `ps`: the device in use (a pad: its glyph positions, the
// menus' Circle where the player's layout puts it), the CAR PAINT PANEL key, the PC SETTINGS language
std::shared_ptr<const HostUi> paint_sel_ui(PaintSelPrompt& prompt, const LiveScene& ls, PcPage& page, const HostPaintSel& ps) {
    if (ls.feed.empty()) return nullptr;
    const b3native::input::Controls c = NativePad::instance().controls();
    constexpr std::size_t a = std::size_t(b3native::input::PortAction::PaintPanel);
    const std::uint16_t key = c.port.keys[a].empty() ? 0 : c.port.keys[a].front();
    return prompt.ui(ls.feed.at(ls.feed.last()).host_fonts, ls.feed.models().hud.textures, ps.opacity, ls.view.prompt_device,
                     ls.view.prompt_keys, key, page.ui_language());
}

// racetime.h: the REPLAY prompt: the device in use, the REPLAY key, the PC SETTINGS language
std::shared_ptr<const HostUi> replay_prompt_ui(ReplayPrompt& prompt, const LiveScene& ls, PcPage& page, bool shown) {
    if (ls.feed.empty()) return nullptr;
    const b3native::input::Controls c = NativePad::instance().controls();
    constexpr std::size_t a = std::size_t(b3native::input::PortAction::Replay);
    const std::uint16_t key = c.port.keys[a].empty() ? 0 : c.port.keys[a].front();
    return prompt.ui(ls.feed.at(ls.feed.last()).host_fonts, ls.feed.models().hud.textures, shown, ls.view.prompt_device, key,
                     page.ui_language());
}

using DisplayClock = DisplayClockT<LiveFeed>;
double pct(std::vector<double> v, double p);   // below

// docs/native-renderer.md: low mode's correction blend. Past the newest tick the camera and the cars are extrapolated
// from the last two ticks
struct MotionBlend {
    struct D34 { double r[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 0}}; };   // row vectors, as Mat34, in double
    static D34 d(const Mat34& m) { D34 o; for (int i = 0; i < 4; ++i) for (int j = 0; j < 3; ++j) o.r[i][j] = m.r[i][j]; return o; }
    static D34 mul(const D34& a, const D34& b) {   // apply a, then b
        D34 o;
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 3; ++j)
                o.r[i][j] = a.r[i][0] * b.r[0][j] + a.r[i][1] * b.r[1][j] + a.r[i][2] * b.r[2][j] + (i == 3 ? b.r[3][j] : 0.0);
        return o;
    }
    static D34 inv(const D34& m) {   // affine inverse (3x3 by cofactors, then the translation)
        const auto& r = m.r;
        const double det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
                           r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
        D34 o;
        if (std::fabs(det) < 1e-12) return o;
        o.r[0][0] = (r[1][1] * r[2][2] - r[1][2] * r[2][1]) / det;
        o.r[0][1] = (r[0][2] * r[2][1] - r[0][1] * r[2][2]) / det;
        o.r[0][2] = (r[0][1] * r[1][2] - r[0][2] * r[1][1]) / det;
        o.r[1][0] = (r[1][2] * r[2][0] - r[1][0] * r[2][2]) / det;
        o.r[1][1] = (r[0][0] * r[2][2] - r[0][2] * r[2][0]) / det;
        o.r[1][2] = (r[0][2] * r[1][0] - r[0][0] * r[1][2]) / det;
        o.r[2][0] = (r[1][0] * r[2][1] - r[1][1] * r[2][0]) / det;
        o.r[2][1] = (r[0][1] * r[2][0] - r[0][0] * r[2][1]) / det;
        o.r[2][2] = (r[0][0] * r[1][1] - r[0][1] * r[1][0]) / det;
        for (int j = 0; j < 3; ++j) o.r[3][j] = -(r[3][0] * o.r[0][j] + r[3][1] * o.r[1][j] + r[3][2] * o.r[2][j]);
        return o;
    }
    static void decay(D34& c, double k) {   // c -> I + (c - I) k
        static const double I[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 0}};
        for (int r = 0; r < 4; ++r) for (int j = 0; j < 3; ++j) c.r[r][j] = I[r][j] + (c.r[r][j] - I[r][j]) * k;
    }
    // how far the correction moves the object at `at` (its position): |at C - at| plus its rotation's largest entry
    static double moves(const D34& c, const float at[3]) {
        double m = 0;
        for (int j = 0; j < 3; ++j) {
            const double p = at[0] * c.r[0][j] + at[1] * c.r[1][j] + at[2] * c.r[2][j] + c.r[3][j];
            m = std::max(m, std::fabs(p - at[j]));
            for (int i = 0; i < 3; ++i) m = std::max(m, std::fabs(c.r[i][j] - (i == j ? 1.0 : 0.0)));
        }
        return m;
    }
    static Mat34 apply(const Mat34& m, const D34& c) {
        const D34 o = mul(d(m), c);
        Mat34 r;
        for (int i = 0; i < 4; ++i) for (int j = 0; j < 3; ++j) r.r[i][j] = float(o.r[i][j]);
        return r;
    }
    static float dist(const float a[3], const float b[3]) {
        return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
    }

    double ms = 0;
    std::size_t newest = ~std::size_t(0);
    std::uint64_t seg = ~0ull, last_ns = 0;
    D34 cam;
    bool cam_on = false;
    std::map<std::uint32_t, D34> cars;
    void reset() { cam_on = false; cars.clear(); }
    void apply(const LiveScene& ls, double x, bool interpolate, Frame& f, std::uint64_t now) {
        const std::size_t hi = ls.feed.last();
        const std::uint64_t sid = ls.feed.segment().id;
        if (ms <= 0 || !interpolate || sid != seg) { reset(); seg = sid; newest = hi; last_ns = now; return; }
        const double k = std::exp(-double(now - last_ns) * 1e-6 / ms);
        last_ns = now;
        if (cam_on) { decay(cam, k); cam_on = f.cam.valid && moves(cam, f.cam.m.r[3]) > 1e-5; }
        for (auto it = cars.begin(); it != cars.end();) { decay(it->second, k); it = std::next(it); }
        if (newest < hi && newest >= ls.feed.first()) {   // a new tick: the jump between the pose with the old ticks and with it
            Frame g;
            if (ls.frame(x, interpolate, g, newest)) {
                // shown = new x C must equal the shown old x C_prev now: C = new^-1 x old x C_prev
                if (g.cam.valid && f.cam.valid && dist(g.cam.m.r[3], f.cam.m.r[3]) < 2.0f) {
                    cam = mul(inv(d(f.cam.m)), mul(d(g.cam.m), cam_on ? cam : D34{}));
                    cam_on = true;
                } else {
                    cam_on = false;
                }
                std::map<std::uint32_t, D34> next;
                for (const auto& v : f.vehicles) {
                    if (v.id == 0) continue;
                    for (const auto& w : g.vehicles)
                        if (w.id == v.id && w.data == v.data) {
                            if (dist(w.main.r[3], v.main.r[3]) >= 2.0f) break;
                            const auto prev = cars.find(v.id);
                            next[v.id] = mul(inv(d(v.main)), mul(d(w.main), prev != cars.end() ? prev->second : D34{}));
                            break;
                        }
                }
                cars.swap(next);
            }
        }
        newest = hi;
        if (cam_on) f.cam.m = apply(f.cam.m, cam);
        for (auto& v : f.vehicles) {
            const auto it = cars.find(v.id);
            if (it == cars.end()) continue;
            if (moves(it->second, v.main.r[3]) < 1e-5) continue;
            const D34& c = it->second;
            v.main = apply(v.main, c);
            v.body = apply(v.body, c);
            for (int j = 0; j < v.nwheel; ++j) v.wheel[j] = apply(v.wheel[j], c);
            for (int j = 0; j < v.nbit; ++j) v.bit[j] = apply(v.bit[j], c);
        }
    }
};

// the display position of the latency mode.
//   low (default): the schedule clock (DisplayClockT::step_sched; the feed's latch stamps), else step() with `delay`
//   smooth: the arrival clock with `delay` (1.5 ticks: the behaviour before lat1)
//   newest: the newest tick as it arrives, no blend (60 Hz steps)
enum class Latency { kLow, kSmooth, kNewest };
Latency latency_mode(const LiveOptions& o) {
    return o.latency == "smooth" ? Latency::kSmooth : o.latency == "newest" ? Latency::kNewest : Latency::kLow;
}
double display_x(DisplayClock& c, const LiveFeed& f, const LiveOptions& o, double delay, std::uint64_t now) {
    // fastforward.h, clock.h ff_newest: an unpaced load shows its newest tick, and the clock resumes after it without a
    // step back
    if (c.ff_newest(f, fast_forward().load(std::memory_order_relaxed), latency_mode(o) == Latency::kLow)) {
        c.age_ms = (double(now) - double(f.arrival_ns(f.last()))) * 1e-6;
        return c.x;
    }
    switch (latency_mode(o)) {
    case Latency::kSmooth: return c.ff_after(f, c.step(f, delay, now));
    case Latency::kNewest: {
        c.x = double(f.last());
        c.ff_floor = -1;
        c.init = false;
        c.starved = true;
        c.age_ms = c.latch_age_ms(f, c.x, now);
        if (c.age_ms < 0) c.age_ms = (double(now) - double(f.arrival_ns(f.last()))) * 1e-6;
        return c.x;
    }
    case Latency::kLow: break;
    }
    return c.ff_after(f, c.step_sched(f, o.margin_ms, delay, now, o.lead));
}

// --latency-log <csv>: per drawn frame (race and front end) and per scripted input event, host steady-clock times for
// latency analysis. Kept in memory, written when the loop ends.
//   F,<t_loop>,<t_clock>,<newest poll>,<its arrival>,<shown poll>,<shown frac x1e6>,<next poll>,<t_done>,<latch age us>
//   I,<event>,<feed poll>,<t_sent>,<scancode>,<down>
//   T,<poll>,<pushed>,<stamp>,<drained>          every tick received: the hook's handoff, its latch stamp
struct LatencyLog {
    // + player 2's drawn camera (split frames; else 0) and the two local players' drawn car positions (absent: 0)
    struct Row { std::uint64_t loop, clock, newest_ns, done; std::uint32_t newest, shown, next; std::int32_t frac, age_us; float cam[3], cam2[3], car[2][3]; std::int32_t margin_us = 0; };
    std::vector<Row> rows;
    // + the tick's ticks per frame (CB3Game +0x2DA84), its cameras (view 2's: split ticks) and the two players' cars
    struct TickRow { std::uint32_t poll; std::uint64_t pushed, stamp, drained; int tpf; float cam[3], cam2[3], car[2][3]; };
    std::vector<TickRow> ticks;
    std::uint64_t seen_total = 0;
    void drained(const LiveFeed& f, std::uint64_t now) {   // after each drain: the ticks it added
        if (!on() || f.empty()) return;
        const std::uint64_t got = f.ticks_total - seen_total;
        seen_total = f.ticks_total;
        const std::size_t n = std::size_t(std::min<std::uint64_t>(got, f.last() - f.first() + 1));
        for (std::size_t i = f.last() + 1 - n; i <= f.last(); ++i) {
            {
                const Tick& t = f.at(i);
                TickRow tr{t.poll, f.arrival_ns(i), f.sched_ns(i), now, t.ticks_per_frame, {}, {}, {}};
                if (t.cam.valid) std::memcpy(tr.cam, t.cam.m.r[3], sizeof tr.cam);
                if (t.split && t.view2.valid) std::memcpy(tr.cam2, t.view2.cam.m.r[3], sizeof tr.cam2);
                for (const Vehicle& v : t.vehicles)
                    if (v.kind == VehicleKind::kRaceCar && (v.player == 0 || v.player == 1)) std::memcpy(tr.car[v.player], v.main.r[3], sizeof tr.car[0]);
                ticks.push_back(tr);
            }
            // one tick of extrapolation against the tick that then came (the lead's prediction error): the camera
            // position and the first race car's, in a race with the camera moving that tick (no cut, no 2-tick hold)
            if (i < f.first() + 2) continue;
            const Tick &a = f.at(i - 2), &b = f.at(i - 1), &c = f.at(i);
            const auto miss = [](const float* pa, const float* pb, const float* pc, float& moved) {
                float e = 0, m = 0;
                for (int j = 0; j < 3; ++j) { const float p = 2 * pb[j] - pa[j]; e += (p - pc[j]) * (p - pc[j]); m += (pc[j] - pb[j]) * (pc[j] - pb[j]); }
                moved = std::sqrt(m);
                return std::sqrt(e);
            };
            float moved = 0;
            if (a.cam.valid && b.cam.valid && c.cam.valid) {
                const float e = miss(a.cam.m.r[3], b.cam.m.r[3], c.cam.m.r[3], moved);
                if (moved > 0.01f && moved < 5.0f && e < 5.0f) cam_err.push_back(e);
            }
            const auto car = [](const Tick& t) -> const Vehicle* { for (const auto& v : t.vehicles) if (v.kind == VehicleKind::kRaceCar) return &v; return nullptr; };
            const Vehicle *va = car(a), *vb = car(b), *vc = car(c);
            if (va && vb && vc && va->id == vb->id && vb->id == vc->id) {
                const float e = miss(va->main.r[3], vb->main.r[3], vc->main.r[3], moved);
                if (moved > 0.01f && moved < 5.0f) car_err.push_back(e);
            }
        }
    }
    std::vector<double> cam_err, car_err;   // m
    std::string path;
    bool on() const { return !path.empty(); }
    void frame(const LiveFeed& f, const Frame& fr, const DisplayClock& c, std::uint64_t loop, std::uint64_t clock, std::uint64_t done) {
        if (!on() || f.empty()) return;
        const std::size_t i = std::min(fr.tick, f.last());
        // an extrapolated frame (alpha > 1) shows tick i + 1 fully plus the extrapolated part
        const bool ex = fr.alpha > 1.0f && i < f.last();
        const std::uint32_t shown = ex ? f.at(i + 1).poll : f.at(i).poll, next = ex ? shown : i < f.last() ? f.at(i + 1).poll : f.at(i).poll;
        Row r{loop, clock, f.arrival_ns(f.last()), done, f.at(f.last()).poll, shown, next,
              std::int32_t(double(ex ? fr.alpha - 1.0f : fr.alpha) * 1e6), std::int32_t(std::clamp(c.latch_age_ms(f, double(i) + double(fr.alpha), done) * 1e3, -1e9, 1e9)),
              {fr.cam.m.r[3][0], fr.cam.m.r[3][1], fr.cam.m.r[3][2]}, {}, {}};   // the drawn camera (motion per frame)
        r.margin_us = std::int32_t(c.margin_ms * 1e3);   // the schedule margin in use (last column)
        if (fr.split) std::memcpy(r.cam2, fr.cam2.m.r[3], sizeof r.cam2);
        for (const Vehicle& v : fr.vehicles)
            if (v.kind == VehicleKind::kRaceCar && (v.player == 0 || v.player == 1)) std::memcpy(r.car[v.player], v.main.r[3], sizeof r.car[0]);
        rows.push_back(r);
    }
    void write(const LiveOptions& o, const char* present, int fif) const {
        if (!on()) return;
        std::FILE* out = std::fopen(path.c_str(), "w");
        if (!out) { std::fprintf(stderr, "[b3live] cannot write %s\n", path.c_str()); return; }
        std::fprintf(out, "# b3lat-render 1 mode=%s margin_ms=%.2f delay=%.2f present=%s frames_in_flight=%d bench=%dx%d\n", o.latency.c_str(),
                     o.margin_ms, o.delay, present, fif, o.bench_w, o.bench_h);
        for (const Row& r : rows)
            std::fprintf(out, "F,%llu,%llu,%u,%llu,%u,%d,%u,%llu,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%d\n", static_cast<unsigned long long>(r.loop),
                         static_cast<unsigned long long>(r.clock), r.newest, static_cast<unsigned long long>(r.newest_ns), r.shown, r.frac, r.next,
                         static_cast<unsigned long long>(r.done), r.age_us, double(r.cam[0]), double(r.cam[1]), double(r.cam[2]), double(r.cam2[0]),
                         double(r.cam2[1]), double(r.cam2[2]), double(r.car[0][0]), double(r.car[0][1]), double(r.car[0][2]), double(r.car[1][0]),
                         double(r.car[1][1]), double(r.car[1][2]), r.margin_us);
        for (const TickRow& t : ticks)
            std::fprintf(out, "T,%u,%llu,%llu,%llu,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n", t.poll,
                         static_cast<unsigned long long>(t.pushed), static_cast<unsigned long long>(t.stamp), static_cast<unsigned long long>(t.drained),
                         t.tpf, double(t.cam[0]), double(t.cam[1]), double(t.cam[2]), double(t.cam2[0]), double(t.cam2[1]), double(t.cam2[2]),
                         double(t.car[0][0]), double(t.car[0][1]), double(t.car[0][2]), double(t.car[1][0]), double(t.car[1][1]), double(t.car[1][2]));
        std::fclose(out);
        std::printf("[b3live] latency log: %zu frames -> %s\n", rows.size(), path.c_str());
        if (!cam_err.empty() && !car_err.empty())
            std::printf("[b3live] one tick extrapolated vs the next tick (m): camera p50/p99/max %.4f/%.4f/%.3f (%zu ticks), player car %.4f/%.4f/%.3f (%zu)\n",
                        pct(cam_err, 50), pct(cam_err, 99), pct(cam_err, 100), cam_err.size(), pct(car_err, 50), pct(car_err, 99), pct(car_err, 100), car_err.size());
        std::fflush(stdout);
    }
};

// per race segment, when the first displayed frame showed the race, and how many displayed frames since the segment's
// first tick arrived showed something else (the 2D alone or nothing).
struct RaceStartLog {
    std::uint64_t seg = ~0ull, t0 = 0, handed = 0;
    std::uint32_t first_poll = 0;
    bool done = true;
    int other = 0;
    void frame(const LiveScene& ls, bool race, std::uint32_t shown_poll) {
        const auto& s = ls.feed.segment();
        if (s.active && s.id != seg) {
            seg = s.id;
            done = false;
            t0 = b3live::now_ns();
            const std::size_t i = std::max(s.first, ls.feed.first());
            first_poll = ls.feed.at(i).poll;
            handed = ls.feed.arrival_ns(i);   // when the game handed the tick over
            other = 0;
        }
        if (done) return;
        if (!race) { ++other; return; }
        const std::uint64_t now = b3live::now_ns();
        std::printf("[b3live] segment %llu: first race frame shows poll %u (segment from poll %u), %d displayed frames before it without the race, %.0f ms after the segment's first tick"
                    " (%.0f ms after the game handed it over)\n",
                    static_cast<unsigned long long>(seg), shown_poll, first_poll, other, double(now - t0) / 1e6,
                    handed && now > handed ? double(now - handed) / 1e6 : 0.0);
        std::fflush(stdout);
        done = true;
    }
};

const char* state_name(LiveFeed::State s) {
    switch (s) {
    case LiveFeed::State::kNoWriter: return "waiting for the game";
    case LiveFeed::State::kWaitKey: return "waiting for a keyframe";
    case LiveFeed::State::kSynced: return "live";
    case LiveFeed::State::kEnded: return "session ended";
    }
    return "?";
}

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, std::size_t(p / 100.0 * double(v.size())))];
}

// a notice line in the stroke font's letters (A-Z, 0-9, a few marks: glyphdraw.h): a translation's accented capitals as
// their base letters (UTF-8 Latin-1: É -> E, Ä -> A, ß -> SS), apostrophes left out
std::string notice_letters(const std::string& s, bool keep_apostrophes = false) {
    static const char* const kBase[64] = {   // U+00C0 .. U+00FF
        "A", "A", "A", "A", "A", "A", "AE", "C", "E", "E", "E", "E", "I", "I", "I", "I", "D", "N", "O", "O", "O", "O", "O", "x",
        "O", "U", "U", "U", "U", "Y", "TH", "SS", "A", "A", "A", "A", "A", "A", "AE", "C", "E", "E", "E", "E", "I", "I", "I", "I",
        "D", "N", "O", "O", "O", "O", "O", "/", "O", "U", "U", "U", "U", "Y", "TH", "Y"};
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0xC3 && i + 1 < s.size()) {
            const unsigned char d = static_cast<unsigned char>(s[i + 1]);
            if (d >= 0x80 && d <= 0xBF) { out += kBase[d - 0x80]; ++i; continue; }
        }
        if ((c != '\'' || keep_apostrophes) && c < 0x80) out += char(std::toupper(c));   // (other UTF-8: left out)
    }
    return out;
}

// a save's status (pcpage.cpp save_alert: save_store.h ProfileCard's texts) as the small bubble in the window's top
// right corner
void show_save_bubble(Notice& bubble, const std::string& alert, const std::string& language) {
    std::vector<std::string> lines;
    const Notice::Tone tone = Notice::save_bubble_lines(alert, lines);
    if (!language.empty())
        for (std::string& l : lines) l = notice_letters(b3settings::translate_text(l, language), true);
    bubble.show_bubble(std::move(lines), tone, tone == Notice::Tone::kOk ? 2.0f : 6.0f);
}

// 1.2 HD TEXTURES key (hdkey, issue #7): the HD pack's replacements or the original textures, at once -- the renderer
// keeps both on the GPU (Device::set_texture_original) and every draw samples the one shown.
void hd_memory_mode(const b3gfx::Device& dev, const b3settings::Settings* s) {
    const int mode = s ? std::clamp(s->hd_texture_memory, 0, 2) : 0;
    const double mb = dev.device_local_mb();
    const int kind = dev.gpu_kind();
    const bool plenty = kind == 2 && mb >= 6144.0;
    const bool rgba_env = std::getenv("B3_HD_RGBA") != nullptr;
    const bool encode = dev.supports_bc() && !rgba_env && (mode == 2 || (mode == 0 && !plenty));
    b3asset::set_hd_encode(encode);
    static const char* const kKind[] = {"not known", "integrated", "discrete", "virtual", "CPU"};
    std::printf("[b3hd] HD TEXTURE MEMORY %s: PNG / BC7 replacements %s (GPU %s, %s of its own memory%s)\n",
                mode == 0 ? "Auto" : mode == 1 ? "Full quality" : "Compressed",
                encode ? "encoded to BC1 / BC3 at load" : "kept as RGBA8 (full quality)", kKind[kind >= 0 && kind <= 4 ? kind : 0],
                mb > 0 ? (std::to_string(int(mb)) + " MB").c_str() : "memory not known",
                !dev.supports_bc() ? "; the device takes no BC" : rgba_env ? "; $B3_HD_RGBA" : "");
    std::fflush(stdout);
}

std::vector<std::string> hd_key(b3gfx::Device& dev, const b3settings::Settings& s, const std::string& language, const std::string& by) {
    const auto tr = [&](const char* t) { return notice_letters(b3settings::translate_text(t, language)); };
    if (!b3asset::hd_switchable()) {
        const bool off = (!s.hd_pack_dir.empty() || !b3asset::hd_xbox_folder().empty()) && !s.hd_textures;   // (or an import)
        std::printf("[b3hd] HD TEXTURES key (%s): no HD texture pack in this run%s\n", by.c_str(),
                    off ? " (a folder is chosen; HD TEXTURES is off in the settings)" : "");
        std::fflush(stdout);
        std::vector<std::string> lines{tr("NO HD TEXTURE PACK")};
        if (off) lines.push_back(tr("TURN ON HD TEXTURES IN SETTINGS AND START AGAIN"));
        return lines;
    }
    dev.set_hd_shown(!dev.hd_shown());
    const b3gfx::Device::HdOriginals o = dev.hd_originals();
    std::printf("[b3hd] HD TEXTURES key (%s): %s; %zu original textures kept beside their replacements, %.2f MB (the replacements: %.2f MB)\n",
                by.c_str(), dev.hd_shown() ? "the HD pack shown" : "the original textures shown", o.textures, double(o.bytes) / (1024.0 * 1024.0),
                double(o.hd_bytes) / (1024.0 * 1024.0));
    std::fflush(stdout);
    return {tr(dev.hd_shown() ? "HD TEXTURES ON" : "HD TEXTURES OFF")};
}

}  // namespace

// B3_VIEW_SPLIT=1 -- View::draw_list's own stage split (static track + sky + props, cars, shadows / skids, game data,
// popcorn + particles, coronas, sparks + flash) and the HUD build, ms a drawn race frame
struct ViewSplit {
    bool on = [] { const char* e = std::getenv("B3_VIEW_SPLIT"); return e && *e == '1'; }();
    std::uint64_t frames = 0, hud_ns = 0, items = 0, world = 0, merge = 0, cars = 0, fx = 0;
    // the 60 mode's two kinds apart (0 tick frames, 1 in-between frames drawn whole): the stages a frame, HUD, items
    std::uint64_t k_n[2] = {}, k_ns[2][8] = {}, k_items[2] = {};
    std::array<std::uint64_t, 7> k_last{};   // prof_ns at the last frame (its stages are what this frame added)
    void arm(View& v) { if (on) v.prof_on = true; }
    // `nworld`: the draw list's items before the HUD's; `kind`: the 60 mode's frame kind (0 tick, 1 in-between; -1
    // neither) head_n
    void frame(View& v, std::uint64_t hud, const std::vector<b3gfx::DrawItem>& list, std::size_t nworld, int kind = -1, std::size_t head_n = 0) {
        if (!on) return;
        hud_ns += hud;
        if (kind == 0 || kind == 1) {
            ++k_n[kind];
            for (std::size_t i = 0; i < 7; ++i) k_ns[kind][i] += v.prof_ns[i] - k_last[i];
            k_ns[kind][7] += hud;
            k_items[kind] += list.size() + head_n;
        }
        k_last = v.prof_ns;
        items += list.size() + head_n;
        world += nworld + head_n;
        for (std::size_t i = 0; i < nworld && i < list.size(); ++i) {
            cars += list[i].shading == b3gfx::Shading::kCar;
            fx += list[i].effect;
            merge += i > 0 && View::hud_mergeable(list[i - 1], list[i]);
        }
        if (++frames < 300) return;
        const auto& p = v.prof_ns;
        const double k = 1e-6 / double(frames), fr = double(frames);
        std::printf("[b3live] view split (ms a frame, %llu frames): static %.2f cars %.2f shadows %.2f gamedata %.2f particles %.2f coronas %.2f sparks %.2f hud %.2f; "
                    "items %.0f (world %.0f: cars %.0f, effects %.0f, mergeable with the previous %.0f)\n",
                    static_cast<unsigned long long>(frames), double(p[0]) * k, double(p[1]) * k, double(p[2]) * k, double(p[3]) * k, double(p[4]) * k,
                    double(p[5]) * k, double(p[6]) * k, double(hud_ns) * k, double(items) / fr, double(world) / fr, double(cars) / fr, double(fx) / fr,
                    double(merge) / fr);
        if (k_n[0] + k_n[1]) {
            std::printf("[b3live] WP-R3 view split by kind (ms a frame: static cars shadows gamedata particles coronas sparks hud; items):");
            static const char* const kKind[2] = {"tick", "in-between"};
            for (int k = 0; k < 2; ++k) {
                if (!k_n[k]) continue;
                const double kk = 1e-6 / double(k_n[k]);
                std::printf(" %s %llu: %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f; %.0f;", kKind[k], (unsigned long long)k_n[k], double(k_ns[k][0]) * kk,
                            double(k_ns[k][1]) * kk, double(k_ns[k][2]) * kk, double(k_ns[k][3]) * kk, double(k_ns[k][4]) * kk, double(k_ns[k][5]) * kk,
                            double(k_ns[k][6]) * kk, double(k_ns[k][7]) * kk, double(k_items[k]) / double(k_n[k]));
                k_n[k] = k_items[k] = 0;
                for (auto& x : k_ns[k]) x = 0;
            }
            std::printf("\n");
        }
        std::fflush(stdout);
        v.prof_ns.fill(0);
        k_last.fill(0);
        frames = hud_ns = items = world = merge = cars = fx = 0;
    }
};

// the exact track cull's switches (view.h cull_view_proj): B3_TRACK_CULL=0 off; B3_TRACK_CULL_CHECK=<n> the bench draws
// every n-th race frame's world both ways and compares the pixels
int env_int(const char* name, int def) { const char* e = std::getenv(name); return e && *e ? std::atoi(e) : def; }
const bool kTrackCull = env_int("B3_TRACK_CULL", 1) != 0;
// gpu9: B3_TRACK_LOD60 (default 2 in the 60 FPS present mode, 0 otherwise; 1 / 2 force, 0 off): far units the game does
// not hold high from its LOD units, small far instances left out (2: and the instances of units it does not hold)
constexpr float kCarLod60 = 0.67f;   // PC shots: no difference to the eye (the chase-cam car ~7 m stays LOD 3)
static void set_lod60(View& v, bool sixty) {
    const char* cl = std::getenv("B3_CAR_LOD60");   // view.h car_lod60: the car LOD distances' scale
    v.car_lod60 = cl && *cl ? float(std::atof(cl)) : sixty ? kCarLod60 : 1.0f;
    if (!(v.car_lod60 > 0.0f)) v.car_lod60 = 1.0f;
    if (v.car_lod60 != 1.0f) std::printf("[b3live] car LOD distances x %.2f (gpu11, B3_CAR_LOD60)\n", double(v.car_lod60));
    v.lod60 = env_int("B3_TRACK_LOD60", sixty ? 2 : 0);
    const char* n = std::getenv("B3_TRACK_LOD_NEAR");
    v.lod60_near = n && *n ? float(std::atof(n)) : 0.0f;
    const char* m = std::getenv("B3_TRACK_SMALL60");
    v.lod60_small = m && *m ? float(std::atof(m)) : 4.0f;
    const char* ma = std::getenv("B3_TRACK_SMALL60_AT");   // GPU-1 L4 (view.h lod60_small_at; default 0: as lod60_small)
    v.lod60_small_at = ma && *ma ? float(std::atof(ma)) : 0.0f;
    if (v.lod60_small_at > 0.0f) std::printf("[b3live] GPU-1 B3_TRACK_SMALL60_AT: alpha-tested props under %.1f px cut\n", double(v.lod60_small_at));
    {   // view.h lod_far / small_hi / perf_traffic_far / perf_car_lod; default off: the performance picture
        auto envf = [](const char* k, float d) { const char* e = std::getenv(k); return e && *e ? float(std::atof(e)) : d; };
        v.lod_far = std::max(0.0f, envf("B3_TRACK_LOD_FAR", 0.0f));
        v.small_hi = std::max(0.0f, envf("B3_TRACK_SMALL_HI", 0.0f));
        v.perf_traffic_far = std::max(0.0f, envf("B3_PERF_TRAFFIC_FAR", 0.0f));
        v.perf_car_lod = envf("B3_PERF_CARLOD", 1.0f);
        if (!(v.perf_car_lod > 0.0f) || v.perf_car_lod > 1.0f) v.perf_car_lod = 1.0f;
        // view.h perf_cone_cos: the cone's half-angle and the "ahead" values
        const float cone = envf("B3_PERF_CONE_DEG", 0.0f);
        v.perf_cone_cos = cone > 0.0f && cone < 90.0f ? std::cos(cone * 3.14159265f / 180.0f) : 2.0f;
        v.lod_far_ahead = std::max(0.0f, envf("B3_TRACK_LOD_FAR_AHEAD", 0.0f));
        v.traffic_far_ahead = std::max(0.0f, envf("B3_PERF_TRAFFIC_FAR_AHEAD", 0.0f));
        v.perf_small_ahead = envf("B3_PERF_SMALL_AHEAD", -1.0f);
        v.perf_car_lod_ahead = std::clamp(envf("B3_PERF_CARLOD_AHEAD", 0.0f), 0.0f, 1.0f);
        // view.h perf_core_cos: the narrow cone directly ahead and its values (< 0: as ahead)
        const float core = envf("B3_PERF_CORE_DEG", 0.0f);
        v.perf_core_cos = v.perf_cone_cos <= 1.0f && core > 0.0f && core < 90.0f ? std::cos(core * 3.14159265f / 180.0f) : 2.0f;
        v.lod_far_core = envf("B3_TRACK_LOD_FAR_CORE", -1.0f);
        v.traffic_far_core = envf("B3_PERF_TRAFFIC_FAR_CORE", -1.0f);
        // view.h perf_coronas_ahead: with B3_PERF_CORONAS 2 and the cone, every corona within the cone kept
        v.perf_coronas_ahead = envf("B3_PERF_CORONAS_AHEAD", 0.0f) != 0.0f && v.perf_cone_cos <= 1.0f;
        if (v.perf_coronas_ahead) std::printf("[b3live] PERF-FWD on: B3_PERF_CORONAS_AHEAD 1 (with B3_PERF_CORONAS 2: every corona within the cone kept)\n");
        // view.h perf_traffic_oncoming: oncoming traffic past the side cut, the traffic's lights everywhere, the lights
        // without the 275 m fade band
        v.perf_traffic_oncoming = envf("B3_PERF_TRAFFIC_ONCOMING", 0.0f) != 0.0f;
        v.perf_coronas_traffic = envf("B3_PERF_CORONAS_TRAFFIC", 0.0f) != 0.0f;
        v.corona_nofade = envf("B3_CORONA_NOFADE", 0.0f) != 0.0f;
        if (v.perf_traffic_oncoming || v.perf_coronas_traffic || v.corona_nofade || std::getenv("B3_TRAFFIC_FADE_BAND") || std::getenv("B3_TRAFFIC_APPEAR_S"))
            std::printf("[b3live] CAR-FAR on: B3_PERF_TRAFFIC_ONCOMING %d, B3_PERF_CORONAS_TRAFFIC %d, B3_CORONA_NOFADE %d, B3_TRAFFIC_FADE_BAND %s, "
                        "B3_TRAFFIC_APPEAR_S %s\n", int(v.perf_traffic_oncoming), int(v.perf_coronas_traffic), int(v.corona_nofade),
                        std::getenv("B3_TRAFFIC_FADE_BAND") ? std::getenv("B3_TRAFFIC_FADE_BAND") : "75 (default)",
                        std::getenv("B3_TRAFFIC_APPEAR_S") ? std::getenv("B3_TRAFFIC_APPEAR_S") : "0.6 (default)");
        // PERF-NEXT items 2 / 3 (view.h perf_oncoming_far, lod60_small_at_side; each default 0: off)
        v.perf_oncoming_far = std::max(0.0f, envf("B3_PERF_TRAFFIC_ONCOMING_FAR", 0.0f));
        v.perf_side_far = std::max(0.0f, envf("B3_PERF_TRAFFIC_SIDE_FAR", 0.0f));
        v.perf_payload_far = std::max(0.0f, envf("B3_PERF_PAYLOAD_FAR", 0.0f));
        v.perf_car_lod_traffic = envf("B3_PERF_CARLOD_TRAFFIC", 0.0f);
        if (!(v.perf_car_lod_traffic > 0.0f && v.perf_car_lod_traffic < 1.0f)) v.perf_car_lod_traffic = 0.0f;
        v.perf_car_lod_traffic_ahead = envf("B3_PERF_CARLOD_TRAFFIC_AHEAD", 0.0f);   // RACE-FPS 2 fix 4 (view.h)
        if (!(v.perf_car_lod_traffic_ahead > 0.0f && v.perf_car_lod_traffic_ahead < 1.0f)) v.perf_car_lod_traffic_ahead = 0.0f;
        v.lod60_small_at_side = std::max(0.0f, envf("B3_TRACK_SMALL60_AT_SIDE", 0.0f));
        if (v.perf_next_traffic_on() || v.lod60_small_at_side > 0.0f)
            std::printf("[b3live] PERF-NEXT on (drawn only, the sides): B3_PERF_TRAFFIC_ONCOMING_FAR %.0f m (with ONCOMING %d), "
                        "B3_PERF_TRAFFIC_SIDE_FAR %.0f m (with TRAFFIC_FAR %.0f), B3_PERF_PAYLOAD_FAR %.0f m, B3_PERF_CARLOD_TRAFFIC x %.2f (ahead x %.2f), "
                        "B3_TRACK_SMALL60_AT_SIDE %.1f px (cone %s)\n", double(v.perf_oncoming_far), int(v.perf_traffic_oncoming),
                        double(v.perf_side_far), double(v.perf_traffic_far), double(v.perf_payload_far), double(v.perf_car_lod_traffic),
                        double(v.perf_car_lod_traffic_ahead), double(v.lod60_small_at_side), v.perf_cone_cos <= 1.0f ? "on" : "OFF: no side");
        // view.h crash_side_far; default 0: off: the sides' traffic / track LOD distance while the view car is crashed
        v.crash_side_far = std::max(0.0f, envf("B3NATIVE_CRASH_SIDE_FAR", 0.0f));
        if (v.crash_side_far > 0.0f)
            std::printf("[b3live] PERF-NEXT crash on (drawn only, the sides, view car crashed): B3NATIVE_CRASH_SIDE_FAR %.0f m: side traffic beyond "
                        "it not drawn, side track units beyond it from LOD (cone %s)\n", double(v.crash_side_far),
                        v.perf_cone_cos <= 1.0f ? "on" : "OFF: the switch does nothing without B3_PERF_CONE_DEG");
        // view.h lod_hold: the track's LOD -> high swaps logged / gaps held at LOD
        v.lod_hold = std::clamp(int(envf("B3_LOD_HOLD", 0.0f)), 0, 2);
        v.lod_hold_ticks = std::clamp(int(envf("B3_LOD_HOLD_TICKS", 8.0f)), 1, 120);
        v.lod_swaplog = envf("B3_LOD_SWAPLOG", 0.0f) != 0.0f;
        v.lod_swapshot = std::clamp(int(envf("B3_LOD_SWAPSHOT", 0.0f)), 0, 16);
        v.lod_swapshot_events = std::clamp(int(envf("B3_LOD_SWAPSHOT_EVENTS", 12.0f)), 0, 64);
        if (v.lod_swapshot > 0) v.lod_swaplog = true;   // (the shots go with the log's state)
        if (v.lod_hold > 0 || v.lod_swaplog)
            std::printf("[b3live] LOD-HOLD on: B3_LOD_HOLD %d (%d ticks; 1 env slot, 2 any), B3_LOD_SWAPLOG %d\n", v.lod_hold, v.lod_hold_ticks,
                        int(v.lod_swaplog));
        if (v.perf_core_cos <= 1.0f)
            std::printf("[b3live] PERF-CORE on: cone %.0f deg; LOD_FAR %.0f m (0 never, -1 as ahead), TRAFFIC_FAR %.0f m (0 the game's, -1 as ahead)\n",
                        double(core), double(v.lod_far_core), double(v.traffic_far_core));
        // view.h perf_cone_screen; each default 0: off: the cone to the screen, the ahead hold, the edge counter
        v.perf_cone_screen = v.perf_cone_cos <= 1.0f ? std::clamp(envf("B3_PERF_CONE_SCREEN", 0.0f), 0.0f, 30.0f) : 0.0f;
        const float hold_ms = std::clamp(envf("B3_PERF_AHEAD_HOLD_MS", 0.0f), 0.0f, 10000.0f);
        v.perf_hold_vb = v.perf_cone_cos <= 1.0f && hold_ms > 0.0f ? std::max(1, int(hold_ms * 60.0f / 1000.0f + 0.5f)) : 0;
        v.perf_pop_edge = envf("B3_PERF_POP_EDGE", 0.0f) != 0.0f;
        // view.h perf_corona_at: the coronas' cone along the camera's at (+r[2])
        v.perf_corona_at = envf("B3_PERF_CORONA_AT", 0.0f) != 0.0f;
        if (v.perf_corona_at) std::printf("[b3live] PERF-CORAT on (drawn only): B3_PERF_CORONA_AT 1 (the coronas' cone faces the view)\n");
        if (v.perf_cone_screen > 0.0f || v.perf_hold_vb > 0 || v.perf_pop_edge)
            std::printf("[b3live] PERF-EDGE on (drawn only): B3_PERF_CONE_SCREEN %.1f deg (0 off; the cone to the screen's diagonal + it), "
                        "B3_PERF_AHEAD_HOLD_MS %.0f (%d VBlanks), B3_PERF_POP_EDGE %d (log); cone %s\n", double(v.perf_cone_screen), double(hold_ms),
                        v.perf_hold_vb, int(v.perf_pop_edge), v.perf_cone_cos <= 1.0f ? "on" : "OFF: screen / hold do nothing without B3_PERF_CONE_DEG");
        if (v.perf_cone_cos <= 1.0f)
            std::printf("[b3live] PERF-AHEAD on: cone %.0f deg; ahead: LOD_FAR %.0f m (0 never), TRAFFIC_FAR %.0f m (0 the game's), SMALL %.1f px "
                        "(-1 as the sides), CARLOD x %.2f (0 as the sides)\n", double(cone), double(v.lod_far_ahead), double(v.traffic_far_ahead),
                        double(v.perf_small_ahead), double(v.perf_car_lod_ahead));
        if (v.lod_far > 0.0f || v.small_hi > 0.0f || v.perf_traffic_far > 0.0f || v.perf_car_lod != 1.0f)
            std::printf("[b3live] PERF-DETAIL on (drawn only): B3_TRACK_LOD_FAR %.0f m, B3_TRACK_SMALL_HI %.1f px, B3_PERF_TRAFFIC_FAR %.0f m, "
                        "B3_PERF_CARLOD x %.2f\n", double(v.lod_far), double(v.small_hi), double(v.perf_traffic_far), double(v.perf_car_lod));
    }
    v.res_cull_on = env_int("B3_TRACK_RESCULL", 1) != 0;   // the resident set's exact cull in both modes
    std::printf("[b3live] resident-set exact cull (gpu11, B3_TRACK_RESCULL): %s\n", v.res_cull_on || v.lod60 > 0 ? "on" : "off");
    if (v.lod60 > 0) std::printf("[b3live] lod60 (gpu9): far units from the game's LOD units, near %.0f, instances under %.1f px cut\n", double(v.lod60_near), double(v.lod60_small));
}

// view.h fe_prep: a front-end frame's 2D as the race's: a new tick's 2D adopted from the build made ahead (armed only
// when the 2D is stale: an in-between frame would only wait for the next build)
static void fe_prep_arm(LiveScene& ls, const Frame& f, float aspect, int out_h, int out_w) {
    View& v = ls.view;
    if (!v.fe_prep || !f.hud) return;
    const bool fe = v.fe_layout != 0;   // (View::frontend_frame's hud_list)
    if (v.hud_stale(f.hud, aspect, out_h, out_w, fe)) v.hud_prep_arm(f.hud, ls.feed.models().hud.textures, aspect, out_h, out_w, fe);
}
static void fe_prep_next(LiveScene& ls, b3gfx::Device& dev, const Frame& f, float aspect, int out_h, int out_w,
                         std::size_t want = ~std::size_t{0}) {
    View& v = ls.view;
    if (!v.fe_prep || !f.hud || ls.feed.empty()) return;
    const LagReliefScope relief;   // fastforward.h; B3NATIVE_LAG_TEXRELIEF: the next tick's textures made here
    v.hud_tex_prep_scan(dev, ls.feed.models().hud.textures);   // FE-60 WP-5 (B3NATIVE_HUD_TEX_PREP; off: returns at once)
    std::size_t nt = v.hud_ahead_target(f.tick);
    if (want != ~std::size_t{0}) nt = want;
    if (nt >= ls.feed.first() && nt <= ls.feed.last())
        v.hud_prefetch(dev, ls.feed.at(nt).hud, ls.feed.models().hud.textures, aspect, out_h, out_w, v.fe_layout != 0);
}

// main menu at 15-30 fps with poor pacing With FE_ADOPT the front end shows the newest tick up to the clock's whose 2D
// the worker has built or is building (newer than the tick shown before)
struct FeAdopt {
    bool on = [] { const char* e = std::getenv("B3NATIVE_FE_ADOPT"); return e && *e && *e != '0'; }();
    static constexpr std::size_t kNone = ~std::size_t{0};
    std::size_t last = kNone;   // the front-end tick shown last
    std::uint64_t frames = 0, picked = 0, behind = 0, own = 0, far = 0, repeat = 0;
    // the x to show: the clock's (`x`, tick `clock`) or an older tick whose build the worker holds
    double pick(LiveScene& ls, double x, std::size_t clock) {
        if (ls.feed.empty()) return x;
        if (last != kNone && (last > clock || last < ls.feed.first())) last = kNone;   // the feed went back / restarted
        if (last == kNone) return x;
        if (clock <= last) { ++repeat; return x; }   // no new tick: the frame shown again (nothing to build)
        for (std::size_t t = clock; t > last && clock - t < 8; --t) {
            if (!ls.view.hud_ahead_of(ls.feed.at(t).hud)) continue;
            if (t == clock) { ++own; return x; }
            ++picked;
            behind += clock - t;
            return double(t) + (x - std::floor(x));   // (the car pages' camera keeps its fraction)
        }
        return x;
    }
    // after a front-end frame of tick `shown`: the tick the worker builds next
    std::size_t target(std::size_t shown, std::size_t clock) {
        last = shown;
        if (++frames % 1200 == 0) {
            std::printf("[b3live] PLAY-3 FE_ADOPT (B3NATIVE_FE_ADOPT 1): %llu front-end frames: %llu showed an older tick the worker had built "
                        "(%.2f ticks behind the clock on average), %llu the clock's own built ahead, %llu the same tick again, %llu builds asked "
                        "for the clock's tick (the picture > 2 ticks behind)\n", (unsigned long long)frames, (unsigned long long)picked,
                        picked ? double(behind) / double(picked) : 0.0, (unsigned long long)own, (unsigned long long)repeat,
                        (unsigned long long)far);
            std::fflush(stdout);
        }
        if (clock > shown + 2) { ++far; return clock; }
        return shown + 1;
    }
};

// where a window frame's time goes, per kind of frame (race / front end), printed when the window closes
struct WindowStats {
    struct Kind { std::vector<float> wait, cpu, draw, loop, acq, gpu; double secs = 0; };
    Kind k[2];   // 0 race, 1 front end
    static constexpr std::size_t kMax = 4u << 20;
    // the race in windows of 600 race frames (a front-end frame ends a window; a race's first window is its start),
    // each window's FPS (frames / their loop time), loop ms p50 / p95 and the 60 mode's kinds' means
    struct Win { double fps = 0, p50 = 0, p95 = 0, kind_ms[2] = {}; std::uint64_t kind_n[2] = {}; bool start = false; };
    std::vector<Win> wins;
    std::vector<float> wcur;
    double wsecs = 0, wkind_ms[2] = {};
    std::uint64_t wkind_n[2] = {};
    bool wstart = true;
    void win_end(bool full) {
        if (full && !wcur.empty()) {
            Win wn;
            wn.fps = wsecs > 0 ? double(wcur.size()) / wsecs : 0.0;
            wn.p50 = p(wcur, 50);
            wn.p95 = p(wcur, 95);
            for (int i = 0; i < 2; ++i) { wn.kind_n[i] = wkind_n[i]; wn.kind_ms[i] = wkind_n[i] ? wkind_ms[i] / double(wkind_n[i]) : 0.0; }
            wn.start = wstart;
            wins.push_back(wn);
            std::printf("[b3live] WP-C race window %zu%s: %zu frames, %.1f fps; loop ms p50 %.2f, p95 %.2f; tick frames %llu (%.2f ms), in-between %llu (%.2f ms)\n",
                        wins.size(), wn.start ? " (race start)" : "", wcur.size(), wn.fps, wn.p50, wn.p95, (unsigned long long)wn.kind_n[0], wn.kind_ms[0],
                        (unsigned long long)wn.kind_n[1], wn.kind_ms[1]);
            std::fflush(stdout);
            wstart = false;
        }
        if (!full) wstart = true;
        wcur.clear();
        wsecs = 0;
        wkind_ms[0] = wkind_ms[1] = 0;
        wkind_n[0] = wkind_n[1] = 0;
    }
    void add(int kind, std::uint64_t t0, std::uint64_t t1, std::uint64_t t2, std::uint64_t t3, int sixty_kind = -1) {
        if (kind == 0) {   // the race windows
            const float ms = float(double(t3 - t0) * 1e-6);
            wcur.push_back(ms);
            wsecs += double(t3 - t0) * 1e-9;
            if (sixty_kind == 0 || sixty_kind == 1) { wkind_ms[sixty_kind] += ms; ++wkind_n[sixty_kind]; }
            if (wcur.size() >= 600) win_end(true);
        } else if (!wcur.empty() || !wstart) {
            win_end(false);
        }
        Kind& c = k[kind];
        c.secs += double(t3 - t0) * 1e-9;
        if (c.loop.size() >= kMax) return;
        c.wait.push_back(float(double(t1 - t0) * 1e-6));
        c.cpu.push_back(float(double(t2 - t1) * 1e-6));
        c.draw.push_back(float(double(t3 - t2) * 1e-6));
        c.loop.push_back(float(double(t3 - t0) * 1e-6));
    }
    // the frame's swapchain acquire wait (the presentation side) and its GPU work when sampled (< 0: not)
    void add_waits(int kind, double acquire_ms, double gpu_ms) {
        Kind& c = k[kind];
        if (c.acq.size() >= kMax) return;
        c.acq.push_back(float(acquire_ms));
        if (gpu_ms >= 0) c.gpu.push_back(float(gpu_ms));
    }
    static double p(const std::vector<float>& v, double q) {
        std::vector<double> d(v.begin(), v.end());
        return pct(std::move(d), q);
    }
    static void print_decode(const LiveFeed& feed) {   // the records' decode on this thread (drain)
        std::vector<float> by[2];   // other ticks, race ticks
        for (float x : feed.decode_ms) by[x < 0 ? 1 : 0].push_back(std::fabs(x));
        for (int k = 0; k < 2; ++k) {
            const auto& v = by[k];
            if (v.empty()) continue;
            double total = 0;
            for (float x : v) total += x;
            std::printf("[b3live] feed decode (%s ticks): %zu records, %.0f ms in all; ms per record mean %.3f, p50/p95/p99/max %.3f/%.3f/%.3f/%.3f\n",
                        k ? "race" : "other", v.size(), total, total / double(v.size()), p(v, 50), p(v, 95), p(v, 99), p(v, 100));
        }
        std::fflush(stdout);
    }
    void print() const {
        for (int i = 0; i < 2; ++i) {
            const Kind& c = k[i];
            if (c.loop.empty()) continue;
            std::printf("[b3live] window %s frames: %zu, %.1f fps; ms p50/p95/p99: loop %.2f/%.2f/%.2f, swapchain wait %.2f/%.2f/%.2f,"
                        " CPU (events, drain, frame, lists) %.2f/%.2f/%.2f, draw (acquire, record, submit) %.2f/%.2f/%.2f\n",
                        i ? "front-end" : "race", c.loop.size(), c.secs > 0 ? double(c.loop.size()) / c.secs : 0.0, p(c.loop, 50), p(c.loop, 95),
                        p(c.loop, 99), p(c.wait, 50), p(c.wait, 95), p(c.wait, 99), p(c.cpu, 50), p(c.cpu, 95), p(c.cpu, 99), p(c.draw, 50),
                        p(c.draw, 95), p(c.draw, 99));
            if (!c.acq.empty())   // the acquire is the presentation side's wait (a free image / drawable), not GPU work
                std::printf("[b3live] window %s frames: of the draw, the swapchain acquire (a free image / drawable) %.2f/%.2f/%.2f ms;"
                            " GPU work (sampled: submit to fence) %s\n", i ? "front-end" : "race", p(c.acq, 50), p(c.acq, 95), p(c.acq, 99),
                            c.gpu.empty() ? "not sampled (B3_GPU_TIME=<n>: every n-th frame)"
                                          : (std::to_string(c.gpu.size()) + " frames, " + std::to_string(p(c.gpu, 50)).substr(0, 5) + "/" +
                                             std::to_string(p(c.gpu, 95)).substr(0, 5) + "/" + std::to_string(p(c.gpu, 99)).substr(0, 5) + " ms").c_str());
        }
        if (!wins.empty()) {   // the median window, the p10 window, the race starts
            std::vector<double> f;
            for (const Win& wn : wins) f.push_back(wn.fps);
            std::vector<Win> by = wins;
            std::sort(by.begin(), by.end(), [](const Win& a, const Win& b) { return a.fps < b.fps; });
            const Win& med = by[by.size() / 2];
            std::printf("[b3live] WP-C race windows (600 frames): %zu; median window %.1f fps (loop ms p50 %.2f, p95 %.2f; tick %.2f, in-between %.2f), "
                        "p10 window %.1f fps, worst %.1f, best %.1f; race frames' loop ms p50 %.2f, p95 %.2f; race starts:", wins.size(), med.fps, med.p50,
                        med.p95, med.kind_ms[0], med.kind_ms[1], pct(std::vector<double>(f), 10), by.front().fps, by.back().fps, p(k[0].loop, 50),
                        p(k[0].loop, 95));
            for (std::size_t i = 0; i < wins.size(); ++i)
                if (wins[i].start) std::printf(" window %zu %.1f fps (p95 %.2f ms)", i + 1, wins[i].fps, wins[i].p95);
            std::printf("\n");
        }
        std::fflush(stdout);
    }
};

// warmcache.h: the warm-up list's file: $B3_WARM_CACHE, else (the window) warm_cache.txt beside the settings file
static std::string warm_path(const LiveOptions& o, bool window) {
    if (const auto e = b3io::getenv("B3_WARM_CACHE")) return *e;
    if (!window || o.settings_path.empty()) return {};
    return b3io::u8string(b3io::u8path(o.settings_path).parent_path() / "warm_cache.txt");
}
static void warm_start(b3gfx::Device& dev, const std::string& path) {
    warm::Cache c;
    if (!warm::load(path, c)) return;
    dev.warm_overlay_keys(std::vector<int>(c.overlay.begin(), c.overlay.end()));
    Effects::add_warm_names(c.textures);
    std::printf("[b3live] warm-up list: %zu 2D pipelines, %zu effect textures\n", c.overlay.size(), c.textures.size());
}
// written when it differs from the file
static void warm_end(const b3gfx::Device& dev, const std::string& path) {
    if (path.empty()) return;
    warm::Cache was, c;
    warm::load(path, was);
    for (int k : dev.overlay_keys()) c.overlay.insert(k);
    c.textures = Effects::warm_names();
    c = warm::from_text(warm::to_text(c));   // (the caps)
    if (c.overlay != was.overlay || c.textures != was.textures) warm::save(path, c);
}

int run_live_offscreen(const LiveOptions& o) {
    b3gfx::Options opt;
    opt.msaa = o.msaa;
    opt.dither = o.dither;
    if (o.settings) { filter_options(o.settings->filter, opt); scale_options(*o.settings, opt); }
    if (o.settings && o.settings->dither) opt.dither = 1.0f;   // DITHER
    opt.driver = o.driver;
    if (opt.driver.empty() && o.settings) opt.driver = graphics_api_driver(*o.settings);   // d3d12 (GRAPHICS API; --driver wins)
    std::string err;
    SDL_Window* hidden = nullptr;   // Metal: b3gfx::create_headless
    auto dev = b3gfx::create_headless(opt, &err, &hidden);
    if (!dev) { std::fprintf(stderr, "b3gfx: %s\n", err.c_str()); return 1; }
    b3asset::set_hd_compressed(dev->supports_bc());   // HD replacements stay BC on the GPU
    hd_memory_mode(*dev, o.settings ? &*o.settings : nullptr);   // HD TEXTURE MEMORY
    std::printf("[b3live] offscreen: feed %s, driver %s, %zu shots, bench %dx%d\n", o.name.c_str(), dev->driver_name(), o.shots.size(),
                o.bench_w, o.bench_h);
    const std::string warm_file = warm_path(o, false);   // offscreen: only with $B3_WARM_CACHE
    warm_start(*dev, warm_file);
    std::fflush(stdout);
    // B3_BENCH_ASYNC=1: the car thumbnails' pictures as the window draws them (not waited for);
    // B3_BENCH_DUMP=<dir>:<from poll>:<to poll>: the front end's bench frames in those polls written as PNGs
    std::string bench_dump;
    unsigned bench_dump_from = 0, bench_dump_to = 0, bench_dump_n = 0;
    if (const char* e = std::getenv("B3_BENCH_DUMP"); e && o.bench_w > 0) {
        const std::string v = e;
        const std::size_t a = v.rfind(':'), b = a == std::string::npos || a == 0 ? std::string::npos : v.rfind(':', a - 1);
        if (b != std::string::npos) {
            bench_dump = v.substr(0, b);
            bench_dump_from = unsigned(std::atoi(v.c_str() + b + 1));
            bench_dump_to = unsigned(std::atoi(v.c_str() + a + 1));
        }
    }
    // (a frame in the polls: its regions' mean colours logged (the top background, the big car, the floor), the picture
    // written at a quarter of its size)
    auto bench_frame_dump = [&](unsigned poll, std::uint64_t build_ns, std::uint64_t draw_ns, const std::vector<std::uint8_t>& rgba) {
        const int w = o.bench_w, h = o.bench_h;
        if (poll < bench_dump_from || poll > bench_dump_to || rgba.size() < std::size_t(w) * std::size_t(h) * 4) return;
        const auto mean = [&](float x0, float y0, float x1, float y1, double m[3]) {
            m[0] = m[1] = m[2] = 0;
            std::size_t n = 0;
            for (int y = int(y0 * float(h)); y < int(y1 * float(h)); ++y)
                for (int x = int(x0 * float(w)); x < int(x1 * float(w)); ++x, ++n)
                    for (int c = 0; c < 3; ++c) m[c] += rgba[4 * (std::size_t(y) * std::size_t(w) + std::size_t(x)) + std::size_t(c)];
            for (int c = 0; c < 3; ++c) m[c] /= double(n ? n : 1);
        };
        double bg[3], car[3], fl[3];
        mean(0.35f, 0.05f, 0.95f, 0.2f, bg);
        mean(0.45f, 0.3f, 0.95f, 0.7f, car);
        mean(0.35f, 0.78f, 0.95f, 0.88f, fl);
        std::printf("[b3live] bench frame %u poll %u: build %.2f ms draw %.2f ms; background %.1f %.1f %.1f car %.1f %.1f %.1f floor %.1f %.1f %.1f\n",
                    bench_dump_n, poll, double(build_ns) / 1e6, double(draw_ns) / 1e6, bg[0], bg[1], bg[2], car[0], car[1], car[2], fl[0], fl[1], fl[2]);
        if (bench_dump_n++ % 4 == 0) {
            const int qw = w / 4, qh = h / 4;
            std::vector<std::uint8_t> q(std::size_t(qw) * std::size_t(qh) * 4);
            for (int y = 0; y < qh; ++y)
                for (int x = 0; x < qw; ++x)
                    for (int c = 0; c < 4; ++c) {
                        unsigned sum = 0;
                        for (int dy = 0; dy < 4; ++dy)
                            for (int dx = 0; dx < 4; ++dx) sum += rgba[4 * (std::size_t(4 * y + dy) * std::size_t(w) + std::size_t(4 * x + dx)) + std::size_t(c)];
                        q[4 * (std::size_t(y) * std::size_t(qw) + std::size_t(x)) + std::size_t(c)] = std::uint8_t(sum / 16);
                    }
            char nm[64];
            std::snprintf(nm, sizeof nm, "/bench_%05u_%04u.png", poll, bench_dump_n - 1);
            b3asset::write_png_rgba(bench_dump + nm, qw, qh, q.data());
        }
    };
    if (o.bench_w > 0 && b3perf::init_from_env()) {
        char inf[160];
        std::snprintf(inf, sizeof inf, "offscreen-bench driver=%s msaa=%d", dev->driver_name(), dev->msaa());
        b3perf::set_info(inf);
    }
    LiveScene ls(o);
    if (o.bench_w > 0 && std::getenv("B3_BENCH_ASYNC") && std::getenv("B3_BENCH_ASYNC")[0] == '1') ls.view.async_paint = true;
    ls.async_routes = o.bench_w > 0 && o.shots.empty();   // the bench without shots draws as the window does
    // (nightfix, test path) the shot runner keeps 60 s of decoded ticks: a shot is taken only once the renderer reaches
    // it, and a split-screen shot (24 bloom warm-ups, both views) takes ~11 s in the software rasteriser at night
    if (!o.shots.empty()) ls.feed.keep_ticks = 3600;
    Capture ref;
    if (!o.verify.empty()) {
        if (!ref.load(o.verify, &err, false)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
        ls.feed.verify = &ref;
        for (std::size_t i = 0; i < ref.ticks.size(); ++i) ls.feed.verify_index[ref.ticks[i].poll] = i;
    }
    std::vector<bool> shot_done(o.shots.size(), false);
    int shots_written = 0;
    // the tuning console's favourites (offscreen: beside --settings, or B3TUNE_FAVOURITES, else kept in memory)
    TuneConsole::instance().set_user_dir(o.settings_path.empty() ? std::string() : std::filesystem::path(o.settings_path).parent_path().string());
    carlook::load_user(o.settings_path.empty() ? std::string() : std::filesystem::path(o.settings_path).parent_path().string());
    DisplayClock clock;
    clock.old_rule = o.clock_old;
    MotionBlend blend;   // low mode's correction blend (set below)
    std::vector<double> t_build, t_draw, t_frame;   // ms per bench frame: drain + frame + draw list
    std::vector<double> fe_build, fe_draw, fe_frame;   // the same for front-end frames
    std::vector<b3gfx::DrawItem> items;
    std::vector<b3gfx::Device::ViewPass> views;   // split-screen frames
    b3gfx::FrameParams sfp;
    std::vector<std::uint8_t> rgba;
    const std::uint64_t start = b3live::now_ns();
    std::uint64_t bench_frames = 0, bench_failed = 0;
    ViewSplit vsplit;   // B3_VIEW_SPLIT=1
    vsplit.arm(ls.view);
    const int cull_check = env_int("B3_TRACK_CULL_CHECK", 0);
    // b3gfx/batch.h car_palette_order, a proof aid: every n-th bench frame drawn offscreen in list order and in the GXM
    // car palette's order (unblended car parts moved to their group's first place), compared pixel for pixel
    const int carpal_check = env_int("B3_CARPAL_CHECK", 0);
    std::uint64_t cp_checks = 0, cp_bad = 0, cp_moved = 0, cp_bytes = 0;
    const bool bench_nodraw = env_int("B3_BENCH_NODRAW", 0) != 0;

    // the bench's 60 mode (B3NATIVE_PRESENT=60) and its checks
    const bool kBench60 = [] { const char* e = std::getenv("B3NATIVE_PRESENT"); return e && std::strcmp(e, "60") == 0; }();
    const int kSixtyCheck = env_int("B3_SIXTY_CHECK", 0);
    const bool kAheadSelf = env_int("B3_HUD_AHEAD_SELF", 0) != 0;
    // WP-C step 4, a proof aid (B3_HUD_UPLOAD_TEST=1, with B3_HUD_AHEAD_SELF=1): that build also waited for and
    // uploaded ahead (view.h hud_ahead_upload) before hud_prep_arm
    const bool kUploadTest = kAheadSelf && env_int("B3_HUD_UPLOAD_TEST", 0) != 0;
    const bool kSixtyForce = env_int("B3_SIXTY_FORCE", 0) != 0;
    set_lod60(ls.view, kBench60);   // gpu9
    std::uint64_t b60_frames[2] = {}, b60_ns[2] = {}, b60_between = 0, b60_checks = 0, b60_bad = 0, b60_bytes = 0;
    std::FILE* present_log = nullptr;
    if (const char* e = std::getenv("B3NATIVE_PRESENT_LOG"); e && *e) present_log = std::fopen(e, "w");
    std::uint64_t cull_checks = 0, cull_bad = 0, bench_items = 0, bench_race = 0;
    // display clock statistics of the bench frames: per tick rate class (races 60, crashes 30)
    struct ClockStats { std::vector<double> lag_ms, speed; std::uint64_t frames = 0, starved = 0, backwards = 0; };
    ClockStats cstat[2];
    MotionStats bstats;   // the same "race motion" line as the window's (the offscreen proxy)
    double prev_x = -1;
    std::uint64_t prev_ns = 0, prev_seg = ~0ull;
    RaceStartLog race_log;
    if (o.native_pad) NativePad::instance().enable();   // headless, the pad takes scripted keys (b3r_pad_key)
    if (o.native_pad) PcPage::instance().controls_start(o.controls_path);   // the bindings (empty: the defaults)
    LatencyLog lat_log;
    lat_log.path = o.latency_log;
    const Latency lat_mode = latency_mode(o);
    blend.ms = lat_mode == Latency::kLow && o.lead > 0 ? o.blend_ms : 0.0;
    std::vector<double> sched_age;   // latch -> read-back done of the bench's race frames (ms)
    PcPage& pc_page = PcPage::instance();
    if (o.settings) pc_page.load_settings(*o.settings);
    NativePad::instance().set_boost_toggle(pc_page.settings().boost_mode == 1);   // BOOST Toggle (opt-in)
    NativePad::instance().set_instant_restart(pc_page.settings().instant_restart == 1);
    NativePad::instance().set_series_shoulders(pc_page.settings().series_shoulders == 1);   // on by default, input-changing
    GarageCam::instance().set_enabled(pc_page.settings().garage_camera);
    OrbitCam::instance().set_enabled(pc_page.settings().orbit_camera);
    OrbitCam::instance().set_style(pc_page.settings().orbit_style);
    OrbitCam::instance().set_roll(pc_page.settings().camera_roll);
    FinishCam::instance().set_level(pc_page.settings().finish_camera);
    ReplayCams::instance().set_stay(pc_page.settings().replay_camera_stay);   // replaycams
    NativePad::instance().set_rumble(pc_page.settings().rumble == 1, pc_page.settings().rumble_strength, pc_page.settings().rumble_triggers);
    NativePad::instance().set_analog_pedals(pc_page.settings().analog_pedals);
    NativePad::instance().set_adaptive_triggers(pc_page.settings().adaptive_triggers == 1, pc_page.settings().adaptive_triggers_strength);   // pad1
    std::uint64_t pc_page_ns = 0;
    SkipHint skip_hint;
    RaceTimeLabel race_label;   // todrace
    PaintSelPrompt paint_prompt;   // paintsel
    ReplayPrompt replay_prompt;    // replayview
    ElimCountdown elim_countdown;  // TIMED ELIMINATION's countdown
    GearIndicator gear_indicator;  // the manual gearbox's gear
    DriverLabels driver_labels;    // DRIVER LABELS
    SpeedrunPanel speedrun_panel;
    // a script's HD TEXTURES key switches at the poll it was stamped with (NativePad::take_hd_presses), so a shot of
    // poll N shows the textures, and the key's notice, as the window would at N (the notice's age in game time)
    Notice hd_notice;
    Notice replay_notice;   // the shots' camera / driver line
    std::uint32_t hd_notice_poll = 0;
    float hd_notice_age = 0.0f;
    // photo mode in game time (photomode.h): the free camera follows the game's polls, its keys stamped on the game
    // thread; a shot of poll N shows it at N however far the game has run ahead.
    if (o.native_pad) PhotoMode::instance().enable_game_time();
    std::vector<std::size_t> shot_order(o.shots.size());
    for (std::size_t k = 0; k < shot_order.size(); ++k) shot_order[k] = k;
    std::stable_sort(shot_order.begin(), shot_order.end(), [&](std::size_t a, std::size_t b) { return o.shots[a].first < o.shots[b].first; });
    auto photo_game_cam = [&](std::uint32_t p, Camera& cam) {   // the game's camera at poll p (else the newest)
        long i = ls.feed.index_of_poll(p);
        if (i < 0 || std::size_t(i) < ls.feed.segment().first) i = long(ls.feed.last());
        Frame pf;
        if (!ls.frame(double(i), false, pf) || pf.split || !pf.cam.valid) return false;
        cam = pf.cam;
        return true;
    };
    struct PictureOff { ~PictureOff() { picture_live().store(false, std::memory_order_release); } } picture_off;   // the loop's end
    while (true) {
        const std::uint64_t f0 = b3live::now_ns();
        { B3PERF_SCOPE(kFeedDrain); ls.feed.drain(); }
        lat_log.drained(ls.feed, b3live::now_ns());
        if (ls.feed.state() == LiveFeed::State::kNoWriter && o.wait_writer_s > 0 && double(f0 - start) * 1e-9 > o.wait_writer_s) {
            std::fprintf(stderr, "[b3live] no writer %s after %.0f s\n", o.name.c_str(), o.wait_writer_s);
            return 1;
        }
        { B3PERF_SCOPE(kSceneUpdate); ls.update(*dev); }
        scene_epoch().fetch_add(1, std::memory_order_release);   // a pass with the feed drained (fastforward.h)
        if (ls.async_routes) ls.publish_picture();   // the bench drawing as the window does (no shots)
        if (b3live::event_wake_on()) b3live::wakes().pass.notify();   // native_play's lag / scene waits
        ls.probe_traffic();   // traffic-popin (B3_TRAFFIC_PROBE=1)
        ls.ghosts();
        ls.chase_trace();   // camfixes (B3_CHASE_TRACE=1)
        ls.speedrun_ticks(PcPage::instance().settings().speedrun_timer);
        // accessibility diagnostics (SCREEN FLASHES, a11y.h): B3_FLASH_TRACE=1 lists every tick's large light 2D draws
        // as they arrive (the shots alone see few ticks), with what Reduced makes of each
        if (static const bool flash_trace = std::getenv("B3_FLASH_TRACE") != nullptr; flash_trace && !ls.feed.empty()) {
            static std::size_t scanned = 0;
            for (std::size_t i = std::max(scanned + 1, ls.feed.first()); i <= ls.feed.last(); ++i) {
                scanned = i;
                const Tick& tk = ls.feed.at(i);
                if (tk.post.valid) {   // the game's own screen passes, on change: the bloom's strength, the crash pulse
                    static float last[5] = {-1, -1, -1, -1, -1};
                    const float now[5] = {tk.post.bloom_on ? 1.0f : 0.0f, tk.post.bloom_threshold, tk.post.bloom_intensity,
                                          tk.post.dir_amount, float(tk.post.branch)};
                    if (std::memcmp(now, last, sizeof now) != 0) {
                        std::memcpy(last, now, sizeof now);
                        std::printf("[a11y-trace] poll %u post: bloom %d threshold %.3f intensity %.3f feedback %.3f, dir blur %.3f, branch %d choice %d\n",
                                    tk.poll, tk.post.bloom_on ? 1 : 0, double(tk.post.bloom_threshold), double(tk.post.bloom_intensity),
                                    double(tk.post.bloom_feedback), double(tk.post.dir_amount), tk.post.branch, tk.post.choice);
                    }
                }
                if (!tk.hud) continue;
                for (std::size_t di = 0; di < tk.hud->draws.size(); ++di) {
                    const HudDraw& d = tk.hud->draws[di];
                    if (d.tri.empty() || d.video >= 0) continue;
                    std::string name;
                    const a11y::FlashDraw fd = ls.view.hud_flash_draw(*tk.hud, d, ls.feed.models().hud.textures, &name);
                    if (fd.coverage < 0.3f || (fd.light < 0.3f && name.rfind(a11y::kStaticFirstFrame, 0) != 0)) continue;
                    const a11y::FlashCut c = a11y::flash_cut(fd);
                    std::printf("[a11y-trace] poll %u draw %zu: %s cover %.2f light %.2f white %.2f alpha %.2f gs %02X abe %d -> %.3f%s\n", tk.poll, di,
                                name.empty() ? "(fill)" : name.c_str(), double(fd.coverage), double(fd.light), double(fd.white), double(fd.alpha), d.alpha,
                                d.abe ? 1 : 0, double(c.factor), c.scale_alpha ? " (alpha)" : "");
                }
            }
        }
        // B3LIVE_CAM_PROBE=<from poll>:<to poll> prints, as each tick arrives, the camera a window would show between
        // the two newest ticks (x = last - 1 + 0 .. 1, interpolated as live)
        if (static const char* probe = std::getenv("B3LIVE_CAM_PROBE"); probe && ls.ready() && !ls.feed.empty()) {
            static std::size_t probed = 0;
            unsigned p0 = 0, p1 = 0;
            const std::size_t li = ls.feed.last();
            if (std::sscanf(probe, "%u:%u", &p0, &p1) == 2 && li != probed && li > ls.feed.segment().first) {
                probed = li;
                const std::uint32_t poll = ls.feed.at(li).poll;
                if (poll >= p0 && poll <= p1)
                    for (int k = 0; k < 4; ++k) {
                        Frame pf;
                        if (!ls.frame(double(li - 1) + 0.25 * k, true, pf)) continue;
                        std::printf("[camprobe] poll %u tpf %d x %.2f cam %.3f %.3f %.3f\n", poll, ls.feed.at(li).ticks_per_frame,
                                    0.25 * k, double(pf.cam.m.r[3][0]), double(pf.cam.m.r[3][1]), double(pf.cam.m.r[3][2]));
                    }
            }
        }
        // night mode (diagnostics, remaster-features): B3_NIGHT_MOONSCAN=1 prints, as each race tick arrives
        if (static const bool scan = std::getenv("B3_NIGHT_MOONSCAN") != nullptr; scan && ls.ready() && !ls.feed.empty() && ls.view.sky.has_enviro) {
            static std::size_t scanned = 0;
            const std::size_t li = ls.feed.last();
            Frame pf;
            if (li != scanned && ls.frame(double(li), true, pf) && !pf.vehicles.empty()) {
                scanned = li;
                float m[3];
                moon_direction(ls.view.sky.enviro.to_sun, m);
                const float* at = pf.cam.m.r[2];
                const float al = std::sqrt(at[0] * at[0] + at[1] * at[1] + at[2] * at[2]);
                const float c = al > 0 ? (at[0] * m[0] + at[1] * m[1] + at[2] * m[2]) / al : -1.0f;
                const float deg = std::acos(std::clamp(c, -1.0f, 1.0f)) * 57.29578f;
                if (deg < 35.0f) std::printf("[moonscan] poll %u moon %.1f deg off the view axis\n", ls.feed.at(li).poll, double(deg));
            }
        }
        // the button prompts' device (BUTTON PROMPTS, else the pad's last used; offscreen shots: B3_PROMPT_DEVICE) and
        // the key caps
        ls.view.prompt_device = prompt_resolve(pc_page.settings().button_prompts, NativePad::instance().device());
        ls.view.prompt_keys = NativePad::instance().prompt_keys(ls.view.prompt_device);   // a pad's moved buttons too
        pc_page.set_prompts(ls.view.prompt_device, ls.view.prompt_keys);
        if (!ls.feed.empty()) ls.view.hud_fonts = ls.feed.at(ls.feed.last()).host_fonts;   // the title's Start glyph
        if (o.native_pad) {   // the PC SETTINGS page (scripted keys reach it through NativePad as in a window)
            const std::uint64_t t = b3live::now_ns();
            const float dt = pc_page_ns ? float(double(t - pc_page_ns) * 1e-9) : 1.0f / 60.0f;
            pc_page_ns = t;
            const MenuMouse::PagePointer mp = MenuMouse::instance().page_pointer();
            const float pa = o.size_set ? float(o.w) / float(o.h) : 4.0f / 3.0f;
            pc_page.set_context(!ls.feed.empty() && race_tick(ls.feed.at(ls.feed.last())), o.replay_playback);   // nextstart
            if (pc_page.frame(NativePad::instance().last(), dt, o.settings_path, &mp, pa)) {
                apply_view(ls.view, pc_page.settings());
                NativeAudio::instance().set_rain_volume(ls.view.rain_audio_volume());   // RAIN VOLUME at once
                NativePad::instance().set_boost_toggle(pc_page.settings().boost_mode == 1);
                NativePad::instance().set_instant_restart(pc_page.settings().instant_restart == 1);
                NativePad::instance().set_series_shoulders(pc_page.settings().series_shoulders == 1);
                GarageCam::instance().set_enabled(pc_page.settings().garage_camera);
                OrbitCam::instance().set_enabled(pc_page.settings().orbit_camera);
                OrbitCam::instance().set_style(pc_page.settings().orbit_style);
                OrbitCam::instance().set_roll(pc_page.settings().camera_roll);
                FinishCam::instance().set_level(pc_page.settings().finish_camera);
                ReplayCams::instance().set_stay(pc_page.settings().replay_camera_stay);   // replaycams
                NativePad::instance().set_rumble(pc_page.settings().rumble == 1, pc_page.settings().rumble_strength, pc_page.settings().rumble_triggers);
                NativePad::instance().set_analog_pedals(pc_page.settings().analog_pedals);
                NativePad::instance().set_adaptive_triggers(pc_page.settings().adaptive_triggers == 1, pc_page.settings().adaptive_triggers_strength);
            }
            // menumouse.h: scripted mouse events against the newest tick's 2D, laid out as a shot of it would be
            MenuMouse& mm = MenuMouse::instance();
            if (mm.pending() && !ls.feed.empty()) {
                const std::size_t li = ls.feed.last();
                const Tick& tk = ls.feed.at(li);
                const int mw = o.size_set ? o.w : 640, mh = o.size_set ? o.h : 448;
                std::vector<b3gfx::DrawItem> scratch;
                std::shared_ptr<const HudFrame> laid;
                if (ls.ready() && li >= ls.feed.segment().first) {   // a race tick (the pause menu: the race's 2D layout)
                    if (tk.hud) { ls.view.hud_list(*dev, tk.hud, ls.feed.models().hud.textures, pa, scratch, mh, mw, nullptr); laid = tk.hud; }
                } else {
                    Frame lf;
                    b3gfx::FrameParams lfp;
                    if (ls.frontend_frame(double(li), lf)) {
                        ls.view.frontend_frame(*dev, lf, ls.feed.models().heads, ls.feed.models().hud.textures, pa, mw, mh, lfp, scratch);
                        laid = lf.hud;
                    }
                }
                MenuTargets mt;
                if (laid && ls.view.hud_pieces_frame == laid)
                    mt = menu_targets_of(*laid, ls.view.hud_draw_pieces, tk.menu.get(), ls.feed.models().hud.textures);
                mt.car = laid && tk.fe_car != 0 && GarageCam::instance().enabled();   // a drag turns the view
                if (std::getenv("B3_MENU_MOUSE_TRACE")) {
                    std::printf("[b3mouse] poll %u: %zu rows, %zu prompts, menu %d, text %d\n", tk.poll, mt.rows.size(), mt.prompts.size(),
                                mt.menu ? 1 : 0, mt.text_entry ? 1 : 0);
                    if (tk.menu)
                        for (const b3live::MenuSelect& s : tk.menu->selects)
                            std::printf("[b3mouse]   record select %08X row %u of %u%s, rows %08X %08X ...\n", s.addr, s.index, s.count,
                                        s.idle ? " idle" : "", s.rows[0], s.rows[1]);
                    if (laid && std::getenv("B3_MENU_MOUSE_TRACE")[0] == '2')
                        for (const HudObject& ob : laid->objects) std::printf("[b3mouse]   object %08X pc %08X\n", ob.addr, ob.pc);
                    for (const MenuRowTarget& r : mt.rows)
                        std::printf("[b3mouse]   row %08X/%u %.3f,%.3f-%.3f,%.3f\n", r.select, r.row, double(r.box.x0), double(r.box.y0),
                                    double(r.box.x1), double(r.box.y1));
                    for (const MenuPromptTarget& q : mt.prompts)
                        std::printf("[b3mouse]   prompt %u %.3f,%.3f-%.3f,%.3f\n", q.button, double(q.box.x0), double(q.box.y0), double(q.box.x1),
                                    double(q.box.y1));
                    std::fflush(stdout);
                }
                mm.frame(mt, pc_page.active(), double(SDL_GetTicks()) / 1000.0);
            }
        }
        // B3TUNE_OVERLAY_SCRIPT drives the F9 overlay as keys would, on the game's newest poll (tuning_check.sh)
        if (!ls.feed.empty()) TuneConsole::instance().script_step(ls.feed.at(ls.feed.last()).poll);
        // photo mode (photomode.h; scripted keys reach it through NativePad): a race on screen can be photographed; the
        // free camera replayed in game time to the newest poll, or to the first shot still to be taken
        if (o.native_pad && !ls.feed.empty()) {
            PhotoMode& photo = PhotoMode::instance();
            const std::size_t li = ls.feed.last();
            photo.set_scene(ls.ready() && li >= ls.feed.segment().first && !pc_page.active());
            photo.set_mirror((ls.feed.at(li).race_time.game_options & 1u) != 0);   // gameopts (MIRROR MODE)
            GarageCam::instance().set_blocked(pc_page.active() || photo.active());   // the stick is the page's then
            OrbitCam::instance().set_blocked(pc_page.active() || photo.active());
            std::uint32_t to = ls.feed.at(li).poll;
            for (const std::size_t k : shot_order)
                if (!shot_done[k]) { to = std::min(to, o.shots[k].first); break; }
            if (to > photo.game_time_poll()) photo.advance_to(to, photo_game_cam);
        }
        const bool ended = ls.feed.state() == LiveFeed::State::kEnded;
        // the feed keeps the race ticks the first pending shot's bloom warm-up will draw (LiveFeed::hold_poll).
        const auto set_hold = [&] {
            std::uint32_t hold = 0xFFFFFFFFu;
            for (const std::size_t k : shot_order)
                if (!shot_done[k]) {
                    const std::uint32_t back = std::uint32_t(std::max(0, o.bloom_warmup)) + 64u;
                    hold = o.shots[k].first > back ? o.shots[k].first - back : 0u;
                    break;
                }
            ls.feed.hold_poll.store(hold, std::memory_order_relaxed);
            ls.feed.trim();
        };
        set_hold();
        // shots: the tick of the poll once the camera keys after it have arrived (or the session ended)
        for (const std::size_t k : shot_order) {
            if (shot_done[k] || ls.feed.empty()) continue;
            set_hold();   // the shots before this one in the pass are drawn: their ticks go
            const auto [poll, alpha] = o.shots[k];
            if (!ended && ls.feed.at(ls.feed.last()).poll < poll + std::uint32_t(kCameraKeyReach) + 1) continue;
            shot_done[k] = true;
            if (o.native_pad && poll > PhotoMode::instance().game_time_poll()) PhotoMode::instance().advance_to(poll, photo_game_cam);
            if (o.native_pad)   // the script's HD TEXTURES presses up to this poll
                for (const std::uint32_t p : NativePad::instance().take_hd_presses(poll)) {
                    hd_notice.show(hd_key(*dev, pc_page.settings(), pc_page.ui_language(), "script, poll " + std::to_string(p)), 1.5f);
                    hd_notice_poll = p;
                    hd_notice_age = 0.0f;
                }
            const long idx = ls.feed.index_of_poll(poll);
            bool spec = o.specular;
            FpsView fps_shot = o.fps_counter ? FpsView::kStandard : FpsView::kOff;   // the view the shot's settings ask for
            FpsCorner fps_shot_corner = FpsCorner::kTopLeft;
            FpsInfo fps_shot_info;   // the settings in effect at the shot's tick
            if (o.settings) {   // no record at the tick: the settings of the start, as the live window fills them
                fps_shot_info.preset = b3settings::preset_name(b3settings::matching_preset(*o.settings));
                fps_shot_info.msaa = dev->msaa();
                fps_shot_info.target_fps = frame_cap_in_effect(o.settings->frame_cap) > 0 ? float(frame_cap_in_effect(o.settings->frame_cap)) : 60.0f;
            } else {
                fps_shot_info.preset = b3settings::preset_name(b3settings::matching_preset(b3settings::Settings{}));
                fps_shot_info.msaa = dev->msaa();
            }
            if (idx >= 0) if (const auto& hs = ls.feed.at(std::size_t(idx)).host_settings) {
                const b3settings::Settings ps = b3settings::from_ini(hs->text);
                apply_view(ls.view, ps);
                spec = o.specular && ps.specular;
                if (ps.fps_view != 0) fps_shot = fps_view_from_setting(ps.fps_view);
                fps_shot_corner = fps_corner_from_setting(ps.fps_corner);
                fps_shot_info.preset = b3settings::preset_name(b3settings::matching_preset(ps));
                fps_shot_info.msaa = dev->msaa();
                fps_shot_info.target_fps = frame_cap_in_effect(ps.frame_cap) > 0 ? float(frame_cap_in_effect(ps.frame_cap)) : 60.0f;
                std::printf("[b3settings] shot poll %u: record %u, preset %s\n", poll, hs->serial, b3settings::preset_name(b3settings::matching_preset(ps)));
            }
            Frame f;
            const int w = o.size_set ? o.w : 640, h = o.size_set ? o.h : 448;
            b3gfx::FrameParams fp;
            items.clear();
            bool split_shot = false;   // `views` / `sfp` / `items` (the 2D) for draw_views_offscreen
            bool photo_shot = false;   // photo mode: the scene from its free camera at this poll (game time; no 2D)
            int pay_variant = -1, pay_pieces = 0;
            float pay_piece0[12] = {};
            Camera photo_cam;
            HudProjection hp;
            std::size_t hud_lo = 0, hud_hi = 0;   // the race HUD's items (B3_HUD_SIZE_SHOTS below)
            bool hud_variants = false;
            // the segment holding the shot's tick (not only the feed's current one: a late shot of an earlier segment
            // of the same route draws as that segment's race tick; a tick outside every race is a front-end shot)
            ls.shot_seg.reset();
            const std::optional<LiveFeed::Seg> shot_in = idx >= 0 ? ls.feed.segment_at(std::size_t(idx)) : std::nullopt;
            if (shot_in && shot_in->id != ls.feed.segment().id) ls.shot_seg = shot_in;
            const bool race = idx >= 0 && shot_in && ls.ready();
            if (idx >= 0) ls.feed.note_shown(double(idx));
            if (!race) {   // a front-end shot (2D only)
                if (idx < 0 || !ls.frontend_frame(double(idx) + double(alpha), f)) {
                    std::printf("[b3live] shot poll %u: not kept, or no 2D frame (index %ld)\n", poll, idx);
                    continue;
                }
                ls.view.frontend_frame(*dev, f, ls.feed.models().heads, ls.feed.models().hud.textures, o.size_set ? float(w) / float(h) : 4.0f / 3.0f, w, h, fp, items);
            } else if (ls.frame(double(idx) + double(alpha), true, f) && f.split) {
                // a split-screen shot, as b3replay --offscreen draws it (both views' blooms warmed first)
                split_shot = true;
                const float va = o.size_set ? 2.0f * float(w) / float(h) : 0.0f, ha = o.size_set ? float(w) / float(h) : 4.0f / 3.0f;
                if (ls.view.show_bloom && o.bloom_warmup > 0) {
                    ls.view.bloom_last = -1;
                    ls.view.view2_state.bloom_last = -1;
                    std::vector<std::uint8_t> scratch;
                    const std::size_t i = std::size_t(idx), lo = std::max(ls.feed.segment().first, ls.feed.first());
                    // (diagnostics, $B3_SPLIT_TIMING=1 prints the warm-up frames' mean build and draw time)
                    static const bool split_timing = [] { const char* e = std::getenv("B3_SPLIT_TIMING"); return e && *e == '1'; }();
                    double build_ms = 0, draw_ms = 0;
                    int frames = 0;
                    for (std::size_t k = i > lo + std::size_t(o.bloom_warmup) ? i - std::size_t(o.bloom_warmup) : lo; k < i; ++k) {
                        Frame wf;
                        if (!ls.frame(double(k), true, wf) || !wf.split || !wf.cam.valid) continue;
                        const auto t0 = b3live::FastClock::now();
                        ls.view.split_frame(*dev, wf, ls.feed.models().heads, ls.feed.models().hud.textures, true, o.fog, spec, w, h, va, ha,
                                            views, sfp, items);
                        const auto t1 = b3live::FastClock::now();
                        dev->draw_views_offscreen(w, h, views, sfp, items, scratch);
                        build_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
                        draw_ms += std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t1).count();
                        ++frames;
                    }
                    if (split_timing && frames)
                        std::printf("[b3live] split timing poll %u %dx%d: %d warm-up frames, mean ms build %.1f, draw %.1f\n", poll, w, h, frames,
                                    build_ms / frames, draw_ms / frames);
                }
                ls.view.split_frame(*dev, f, ls.feed.models().heads, ls.feed.models().hud.textures, true, o.fog, spec, w, h, va, ha,
                                    views, sfp, items);
            } else if (const char* ps = std::getenv("B3_PAYLOAD_SHOT"); ps && f.cam.valid &&
                       payload_camera(f, float(std::atof(ps)), photo_cam, &pay_variant, &pay_pieces,
                                      [&](const Vehicle& v) -> bool {
                                          static const char* want = std::getenv("B3_PAYLOAD_SHOT_MODEL");
                                          if (!want) return v.npay > 0;
                                          if (v.model < 0 || std::size_t(v.model) >= ls.feed.models().heads.size()) return false;
                                          const int file = ls.view.car_file(ls.feed.models().heads[std::size_t(v.model)]);
                                          return file >= 0 && ls.view.cars[std::size_t(file)].path.find(want) != std::string::npos;
                                      }, pay_piece0)) {
                // the shot from a camera on the nearest vehicle with payload objects
                photo_shot = true;
                ls.photo_frame(*dev, f, photo_cam, o.size_set ? float(w) / float(h) : f.cam.half_w / f.cam.half_h, o.fog, spec, fp, items,
                               o.size_set ? float(w) / float(h) : 4.0f / 3.0f);
                std::printf("[payloads1] shot poll %u (+%.2f): the camera at (%.2f, %.2f, %.2f) on a payload vehicle (variant %d, %d pieces; "
                            "the first at", poll, double(alpha), double(photo_cam.m.r[3][0]), double(photo_cam.m.r[3][1]), double(photo_cam.m.r[3][2]),
                            pay_variant, pay_pieces);
                for (int i = 0; i < 4 && i < pay_pieces; ++i)
                    std::printf(" (%.3f, %.3f, %.3f)", double(pay_piece0[3 * i]), double(pay_piece0[3 * i + 1]), double(pay_piece0[3 * i + 2]));
                std::printf(")\n");
            } else if (o.native_pad && f.cam.valid && PhotoMode::instance().camera_at(poll, f.cam, photo_cam)) {
                photo_shot = true;   // (a free view's bloom is its own frame's: no warm-up)
                ls.photo_frame(*dev, f, photo_cam, o.size_set ? float(w) / float(h) : f.cam.half_w / f.cam.half_h, o.fog, spec, fp, items,
                               o.size_set ? float(w) / float(h) : 4.0f / 3.0f);
                PhotoMode::instance().dof_at(poll, photo_cam, ls.player_car(f), fp.view_proj, fp.dof);   // off unless turned on
                if (fp.dof.on)
                    std::printf("[b3photo] shot poll %u: depth of field, blur radius %.3f of the height, autofocus at (%.3f, %.3f) x %.2f\n", poll,
                                double(fp.dof.radius), double(fp.dof.point[0]), double(fp.dof.point[1]), double(fp.dof.focus_scale));
                if (PhotoMode::instance().motion_at(poll, photo_cam, f.vehicles, fp.motion) && fp.motion.on) {   // off unless turned on
                    std::printf("[b3photo] shot poll %u: motion blur, %d boxes, camera offset (%.3f, %.3f, %.3f) m", poll, fp.motion.boxes,
                                double(fp.motion.cam[0]), double(fp.motion.cam[1]), double(fp.motion.cam[2]));
                    for (int k = 0; k < fp.motion.boxes; ++k)
                        std::printf("%s box %d move (%.3f, %.3f, %.3f) lo (%.2f, %.2f, %.2f) hi (%.2f, %.2f, %.2f)", k ? ";" : ":", k,
                                    double(fp.motion.box[k].move[0]), double(fp.motion.box[k].move[1]), double(fp.motion.box[k].move[2]),
                                    double(fp.motion.box[k].lo[0]), double(fp.motion.box[k].lo[1]), double(fp.motion.box[k].lo[2]),
                                    double(fp.motion.box[k].hi[0]), double(fp.motion.box[k].hi[1]), double(fp.motion.box[k].hi[2]));
                    std::printf("\n");
                }
                std::printf("[b3photo] shot poll %u: the free camera at (%.2f, %.2f, %.2f), field of view %.1f degrees\n", poll,
                            double(photo_cam.m.r[3][0]), double(photo_cam.m.r[3][1]), double(photo_cam.m.r[3][2]),
                            2.0 * std::atan(double(photo_cam.half_h)) * 180.0 / 3.14159265358979);
            } else {
            if (ls.view.show_bloom && o.bloom_warmup > 0) {
                // the bloom's kept picture warmed over the ticks before, as b3replay --offscreen does it
                // (--bloom-warmup), so a shot compares like for like with the offline frame
                ls.view.bloom_last = -1;
                std::vector<std::uint8_t> scratch;
                const std::size_t i = std::size_t(idx), lo = std::max(ls.feed.segment().first, ls.feed.first());
                // a warm-up cut short by ticks the feed had already dropped (not by the segment's start) is said
                const std::size_t want = i > std::size_t(o.bloom_warmup) ? i - std::size_t(o.bloom_warmup) : 0;
                if (want < lo && ls.feed.first() > ls.feed.segment().first && ls.feed.first() > want)
                    std::printf("[b3live] shot poll %u: bloom warm-up from tick %zu, not %zu (the feed had dropped the ticks before)\n", poll, lo, want);
                for (std::size_t k = i > lo + std::size_t(o.bloom_warmup) ? i - std::size_t(o.bloom_warmup) : lo; k < i; ++k) {
                    Frame wf;
                    if (!ls.frame(double(k), true, wf) || !wf.cam.valid) continue;
                    b3gfx::FrameParams wp;
                    ls.params(wf, o.size_set ? float(w) / float(h) : wf.cam.half_w / wf.cam.half_h, o.fog, spec, wp,
                              o.size_set ? float(w) / float(h) : 4.0f / 3.0f);
                    std::vector<b3gfx::DrawItem> witems;
                    ls.view.render_aspect = o.size_set ? float(w) / float(h) : 0.0f;
                    ls.view.draw_list(*dev, wf, ls.feed.models().heads, !ls.feed.at(k).replay_cam.on, wp.eye, witems);
                    dev->draw_offscreen(w, h, wp, witems, scratch);
                }
            }
            ls.frame(double(idx) + double(alpha), true, f);
            ls.params(f, o.size_set ? float(w) / float(h) : f.cam.half_w / f.cam.half_h, o.fog, spec, fp,
                      o.size_set ? float(w) / float(h) : 4.0f / 3.0f);
            ls.view.render_aspect = o.size_set ? float(w) / float(h) : 0.0f;
            // (shots draw what the game streamed, culled by its camera, as it does: the golden's pictures; a view of
            // ours on a car far from the game's camera has the whole track, as the window always draws it)
            if (kAheadSelf) ls.view.hud_prefetch(*dev, f.hud, ls.feed.models().hud.textures, o.size_set ? float(w) / float(h) : 4.0f / 3.0f, h, w);
            if (kUploadTest) ls.view.hud_ahead_upload(*dev, true);
            ls.view.hud_prep_arm(f.hud, ls.feed.models().hud.textures, o.size_set ? float(w) / float(h) : 4.0f / 3.0f, h, w);   // r9B step 2
            ls.view.draw_list(*dev, f, ls.feed.models().heads, !ls.feed.at(idx).replay_cam.on, fp.eye, items);
            std::memcpy(hp.view_proj, fp.view_proj, sizeof hp.view_proj);
            hp.vehicles = &f.vehicles;
            driver_labels_list(ls, driver_labels, *dev, f, fp.view_proj, o.size_set ? float(w) / float(h) : 4.0f / 3.0f, items, h, w);
            hud_lo = items.size();
            ls.view.hud_carousel = f.carousel; ls.view.hud_tick = f.tick;
            ls.view.hud_list(*dev, f.hud, ls.feed.models().hud.textures, o.size_set ? float(w) / float(h) : 4.0f / 3.0f, items, h, w, &hp);
            hud_hi = items.size();
            hud_variants = true;
            }
            // the code mods' 2D of the shot's tick, after the game's HUD (not over photo mode's free view)
            if (idx >= 0 && !photo_shot)
                if (const auto& mo = ls.feed.at(std::size_t(idx)).mod_overlay) {
                    const std::size_t n = ModOverlay::instance().draw_list(*dev, w, h, *mo, items);
                    std::printf("[b3live] shot poll %u: mod overlay drawn (%zu of %zu items, record %u)\n", poll, n, mo->items.size(), mo->serial);
                }
            if (pc_page.active()) {   // the page as it is now (a shot is taken a few polls after its own)
                pc_page.set_clock(float(poll) / 60.0f);   // the focused row's pulse at the shot's poll, not at host time
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, pc_page.ui(ls.feed.at(ls.feed.last()).host_fonts, ls.feed.models().hud.textures),
                                     o.size_set ? float(w) / float(h) : 4.0f / 3.0f, items, h, w);
                for (int part = 1; part <= 2; ++part)   // B3NATIVE_PCPAGE_PULSE_SPLIT: the split parts in order
                    ls.view.host_ui_list(*dev, pc_page.ui_part(part), o.size_set ? float(w) / float(h) : 4.0f / 3.0f, items, h, w, part + 1);
                std::printf("[b3live] shot poll %u: %s drawn\n", poll, pc_page.panel_open() ? "car paint panel" : "PC SETTINGS page");   // paintsel
            }
            // racetime.h: the track page's DAY / NIGHT label of the shot's tick (its opacity the game's, in game time)
            if (idx >= 0 && !photo_shot && !pc_page.active() && ls.feed.at(std::size_t(idx)).race_time.label_opacity) {
                const HostRaceTime& rt = ls.feed.at(std::size_t(idx)).race_time;
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, race_time_ui(race_label, ls, pc_page, rt), o.size_set ? float(w) / float(h) : 4.0f / 3.0f, items, h, w);
                std::printf("[b3live] shot poll %u: time of day label drawn (%s, opacity %u, %s)\n", poll,
                            race_time_text(rt.label_choice, ls.view.night.on, "").c_str(), unsigned(rt.label_opacity),
                            prompt_device_name(ls.view.prompt_device));
            }
            // racetime.h: the REPLAY prompt on a results page at the shot's tick
            if (idx >= 0 && !photo_shot && !pc_page.active() && ls.feed.at(std::size_t(idx)).replay == 1) {
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, replay_prompt_ui(replay_prompt, ls, pc_page, true), o.size_set ? float(w) / float(h) : 4.0f / 3.0f, items, h, w);
                std::printf("[b3live] shot poll %u: REPLAY prompt drawn (%s)\n", poll, prompt_device_name(ls.view.prompt_device));
            }
            // paintsel.h: the PAINT prompt on SELECT CAR at the shot's tick (its opacity the game's, in game time)
            if (idx >= 0 && !photo_shot && !pc_page.active() && ls.feed.at(std::size_t(idx)).paint_sel.opacity) {
                const HostPaintSel& ps = ls.feed.at(std::size_t(idx)).paint_sel;
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, paint_sel_ui(paint_prompt, ls, pc_page, ps), o.size_set ? float(w) / float(h) : 4.0f / 3.0f, items, h, w);
                std::printf("[b3live] shot poll %u: PAINT prompt drawn (player %u, opacity %u, %s)\n", poll, unsigned(ps.player) + 1,
                            unsigned(ps.opacity), prompt_device_name(ls.view.prompt_device));
            }
            // racetime.h: TIMED ELIMINATION's countdown at the shot's tick
            if (idx >= 0 && !photo_shot && !pc_page.active() && ls.feed.at(std::size_t(idx)).elim_timer.seconds >= 0) {
                const int sec = ls.feed.at(std::size_t(idx)).elim_timer.seconds;
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, elim_countdown.ui(ls.feed.at(ls.feed.last()).host_fonts, ls.feed.models().hud.textures,
                                                             ls.feed.at(std::size_t(idx)).elim_timer, pc_page.ui_language()),
                                     o.size_set ? float(w) / float(h) : 4.0f / 3.0f, items, h, w);
                std::printf("[b3live] shot poll %u: elimination countdown drawn (%d s)\n", poll, sec);
            }
            // racetime.h: the manual gearbox's gear at the shot's tick
            if (idx >= 0 && !photo_shot && !pc_page.active() && ls.feed.at(std::size_t(idx)).gear.gear >= -1) {
                const HostGear& gt = ls.feed.at(std::size_t(idx)).gear;
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, gear_indicator.ui(ls.feed.at(ls.feed.last()).host_fonts, ls.feed.models().hud.textures, gt,
                                                             pc_page.ui_language()),
                                     o.size_set ? float(w) / float(h) : 4.0f / 3.0f, items, h, w);
                std::printf("[b3live] shot poll %u: gear indicator drawn (%s)\n", poll, gear_text(gt.gear).c_str());
            }
            // the video skip hint at the shot's tick (its opacity is the game's, in game time)
            if (idx >= 0 && !photo_shot && ls.feed.at(std::size_t(idx)).skip_hint && pc_page.settings().skip_hint) {
                const float op = float(ls.feed.at(std::size_t(idx)).skip_hint) / 255.0f;
                skip_hint.draw_list(*dev, w, h, op, ls.view.prompt_device, items);
                std::printf("[b3live] shot poll %u: skip hint drawn (opacity %.2f, %s)\n", poll, double(op),
                            prompt_device_name(ls.view.prompt_device));
            }
            // the speedrun timer of the shot's tick (its numbers the game's, the marks up to its poll)
            if (race && !photo_shot && !split_shot && !pc_page.active()) {
                const std::vector<speedrun::Row> rows = ls.speedrun_rows(pc_page.settings().speedrun_timer, std::size_t(idx));
                if (!rows.empty()) {
                    speedrun_panel.draw_list(*dev, w, h, rows, items);
                    std::string text;
                    for (const speedrun::Row& r : rows) text += (text.empty() ? "" : " | ") + r.label + " " + r.value;
                    // (the exact values, and the tick before's text: evidence against the game's own HUD lap timer in
                    // the shot)
                    const Tick& tk = ls.feed.at(std::size_t(idx));
                    const Tick* pv = std::size_t(idx) > ls.feed.first() ? &ls.feed.at(std::size_t(idx) - 1) : nullptr;
                    std::printf("[b3live] shot poll %u: speedrun timer drawn: %s (race time %.9g, lap time %.9g = %08X; ticks per frame %d; the "
                                "tick before: race %s, lap %.9g = %s)\n", poll, text.c_str(), double(tk.score.time), double(tk.score.lap_time),
                                ls.b3_f32_bits(tk.score.lap_time), tk.ticks_per_frame, pv ? speedrun::time_text(pv->score.time).c_str() : "-",
                                pv ? double(pv->score.lap_time) : 0.0, pv ? speedrun::time_text(pv->score.lap_time).c_str() : "-");
                }
            }
            // the FPS panel when the setting (or --fps-counter) asks for it (an offscreen shot counts no frames: 0)
            if (!photo_shot && fps_shot != FpsView::kOff) {
                FpsPanel none;
                fps_shot_info.width = w;
                fps_shot_info.height = h;
                none.draw_list(*dev, w, h, b3live::now_ns(), fps_shot, fps_shot_corner, ls.view.hud_size, fps_shot_info, nullptr, race, items);
                std::printf("[b3live] shot poll %u: FPS counter drawn (%s)\n", poll, fps_shot == FpsView::kMinimal ? "minimal" : fps_shot == FpsView::kStandard ? "standard" : "detailed");
            }
            if (std::uint32_t since = 0; !photo_shot) {   // the camera / driver line as it was at this poll
                if (const std::string l = ReplayCams::instance().label_at(poll, &since); !l.empty() && poll - since < 4u * 60u) {
                    Notice& n = replay_notice;   // (one kept: its texture made again only when the line changes)
                    n.show_bubble({l}, Notice::Tone::kNeutral, 3.0f);
                    n.draw_list(*dev, w, h, float(poll - since) / 60.0f, items);
                    if (n.visible()) std::printf("[b3live] shot poll %u: replay camera line \"%s\" drawn\n", poll, l.c_str());
                }
            }
            if (!photo_shot && hd_notice.visible() && poll >= hd_notice_poll) {   // the key's notice, aged to this poll
                const float age = float(poll - hd_notice_poll) / 60.0f;
                hd_notice.draw_list(*dev, w, h, std::max(0.0f, age - hd_notice_age), items);
                hd_notice_age = std::max(hd_notice_age, age);
                if (hd_notice.visible()) std::printf("[b3live] shot poll %u: HD TEXTURES notice drawn (%.2f s after the key)\n", poll, double(age));
            }
            char path[512];
            std::snprintf(path, sizeof path, "%s/live_%u_%g.png", o.out_dir.c_str(), poll, double(alpha));
            if (!(split_shot ? dev->draw_views_offscreen(w, h, views, sfp, items, rgba) : dev->draw_offscreen(w, h, fp, items, rgba)) ||
                !b3asset::write_png_rgba(path, w, h, rgba.data())) {
                std::printf("[b3live] shot poll %u: draw or write failed\n", poll);
                continue;
            }
            // surface (diagnostics, docs/remaster-features.md): B3_SURFACE_ABTIME=N redraws this shot's frame N times
            // in each of four forms (surface off, relief + sheen, ambient occlusion, all)
            if (static const int abn = [] { const char* e = std::getenv("B3_SURFACE_ABTIME"); return e ? std::atoi(e) : 0; }(); abn > 0 && !split_shot) {
                b3gfx::FrameParams::Surface on = fp.surface;
                if (on.relief <= 0) on.relief = 3.0f;
                if (on.sheen <= 0) on.sheen = 0.35f;
                if (on.ao <= 0) on.ao = 0.8f;
                std::vector<double> ms[4];
                std::vector<std::uint8_t> scratch;
                for (int r = 0; r < abn; ++r)
                    for (int k = 0; k < 4; ++k) {
                        b3gfx::FrameParams afp = fp;
                        afp.surface = b3gfx::FrameParams::Surface{};
                        afp.surface.ao_radius = on.ao_radius;
                        if (k == 1 || k == 3) { afp.surface.relief = on.relief; afp.surface.sheen = on.sheen; }
                        if (k == 2 || k == 3) afp.surface.ao = on.ao;
                        const auto t0 = b3live::FastClock::now();
                        dev->draw_offscreen(w, h, afp, items, scratch);
                        ms[k].push_back(std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count());
                    }
                double med[4];
                for (int k = 0; k < 4; ++k) { std::sort(ms[k].begin(), ms[k].end()); med[k] = ms[k][ms[k].size() / 2]; }
                std::printf("[b3live] surface abtime poll %u %dx%d x%d: median ms off %.2f, relief+sheen %.2f (+%.2f), ao %.2f (+%.2f), all %.2f (+%.2f)\n",
                            poll, w, h, abn, med[0], med[1], med[1] - med[0], med[2], med[2] - med[0], med[3], med[3] - med[0]);
            }
            // night mode (diagnostics, docs/remaster-features.md): B3_NIGHT_ABTIME=N redraws a night shot's frame N
            // times with the night stage off (the same items: the pools are skipped by day)
            if (static const int nbn = [] { const char* e = std::getenv("B3_NIGHT_ABTIME"); return e ? std::atoi(e) : 0; }(); nbn > 0 && fp.night.on && !split_shot) {
                std::vector<double> ms[3];
                std::vector<std::uint8_t> scratch;
                for (int r = 0; r < nbn; ++r)
                    for (int k = 0; k < 3; ++k) {
                        b3gfx::FrameParams afp = fp;
                        afp.night.on = k > 0;
                        if (k == 1) { afp.night.spot = false; afp.night.enclosed = 0; }
                        const auto t0 = b3live::FastClock::now();
                        dev->draw_offscreen(w, h, afp, items, scratch);
                        ms[k].push_back(std::chrono::duration<double, std::milli>(b3live::FastClock::now() - t0).count());
                    }
                double med[3];
                for (int k = 0; k < 3; ++k) { std::sort(ms[k].begin(), ms[k].end()); med[k] = ms[k][ms[k].size() / 2]; }
                std::printf("[b3live] night abtime poll %u %dx%d x%d: median ms day %.2f, night %.2f (+%.2f, %+.1f%%), night without beams %.2f; "
                            "the beams +%.2f (%d lamps)\n", poll, w, h, nbn, med[0], med[2], med[2] - med[0],
                            100.0 * (med[2] - med[0]) / std::max(med[0], 1e-6), med[1], med[2] - med[1], fp.night.spot ? fp.night.lamps : 0);
            }
            ++shots_written;
            std::printf("[b3live] shot poll %u (+%.2f): tick %ld, %s, route %s, %zu draws, %zu vehicles -> %s\n", poll, double(alpha), idx,
                        race ? (split_shot ? "race, split screen" : photo_shot ? "race (photo mode)" : "race") : "front end", ls.view.route.c_str(),
                        items.size(), f.vehicles.size(), path);
            // night mode (the track page's choice or TIME OF DAY). racetimefix: the view's night_on, not the frame's
            // night pass -- rain by day runs that pass for its overcast grade (no lights), which is not night
            if (race && ls.view.night_on(f))
                std::printf("[b3live] shot poll %u: drawn at night (%s)\n", poll, f.race_time ? "the race's own choice" : "TIME OF DAY");
            if (race && ls.view.rain_on(f))   // the checks' word that a race shot is in the rain
                std::printf("[b3live] shot poll %u: drawn in the rain (%s)\n", poll, f.race_time ? "the race's own choice" : "WEATHER");
            // the F9 overlay as a script left it (live_<poll>_<alpha>_tune.png), and B3TUNE_OVERLAY_SHOTS' views of it
            // (live_<poll>_<alpha>_tune<k>.png), each over this shot's picture
            if (!photo_shot && !pc_page.active()) {
                TuneConsole& tc = TuneConsole::instance();
                auto tune_shot = [&](const std::string& what, const char* suffix) {
                    std::vector<b3gfx::DrawItem> titems = items;
                    tc.draw_list(*dev, w, h, titems);
                    b3gfx::FrameParams tfp = fp;
                    if (tfp.bloom.on) { tfp.bloom.restart = true; tfp.bloom.renders = 1.0f; }
                    char tp[512];
                    std::snprintf(tp, sizeof tp, "%s/live_%u_%g_tune%s.png", o.out_dir.c_str(), poll, double(alpha), suffix);
                    if ((split_shot ? dev->draw_views_offscreen(w, h, views, sfp, titems, rgba) : dev->draw_offscreen(w, h, tfp, titems, rgba)) &&
                        b3asset::write_png_rgba(tp, w, h, rgba.data()))
                        std::printf("[b3live] shot poll %u: tuning overlay %s -> %s\n", poll, what.c_str(), tp);
                };
                if (const char* cl = std::getenv("B3_CARLOOK_PANEL_SHOT")) {   // the CAR LOOK panel over this shot (docs/car-look.md)
                    CarLookPanel& cp = CarLookPanel::instance();
                    cp.set_enabled(true);
                    cp.open_now(true);
                    for (int k = 0; k < std::atoi(cl); ++k) cp.move(1);
                    std::vector<b3gfx::DrawItem> citems = items;
                    cp.draw_list(*dev, w, h, citems);
                    b3gfx::FrameParams cfp = fp;
                    if (cfp.bloom.on) { cfp.bloom.restart = true; cfp.bloom.renders = 1.0f; }
                    char cpth[512];
                    std::snprintf(cpth, sizeof cpth, "%s/live_%u_%g_carlook.png", o.out_dir.c_str(), poll, double(alpha));
                    if (dev->draw_offscreen(w, h, cfp, citems, rgba) && b3asset::write_png_rgba(cpth, w, h, rgba.data()))
                        std::printf("[b3live] shot poll %u: CAR LOOK panel -> %s\n", poll, cpth);
                    cp.open_now(false);
                    cp.set_enabled(false);
                }
                if (tc.open()) tune_shot("(as the script left it)", "");
                static const char* tune_shots = std::getenv("B3TUNE_OVERLAY_SHOTS");
                if (tune_shots && *tune_shots && tc.available()) {
                    const std::string list = tune_shots;
                    int k = 0;
                    for (std::size_t at = 0; at <= list.size(); ++k) {
                        const std::size_t comma = list.find(',', at);
                        const std::string st = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
                        at = comma == std::string::npos ? list.size() + 1 : comma + 1;
                        if (tc.shot_state(st)) tune_shot(st, std::to_string(k).c_str());
                    }
                    tc.end_shots();
                }
            }
            // B3_HUD_SIZE_SHOTS=<level,...> (1 115 %, 2 130 %, 3 150 %) -- the same race shot again with the HUD at
            // those sizes (live_<poll>_<alpha>_hud<percent>.png; only the HUD's items are built again).
            static const char* size_shots = std::getenv("B3_HUD_SIZE_SHOTS");
            if (size_shots && hud_variants && hud_hi <= items.size()) {
                const int keep = ls.view.hud_size;
                b3gfx::FrameParams vfp = fp;
                if (vfp.bloom.on) { vfp.bloom.restart = true; vfp.bloom.renders = 1.0f; }
                for (const char* p = size_shots; *p;) {
                    char* end = nullptr;
                    const long lvl = std::strtol(p, &end, 10);
                    if (end == p) break;
                    p = *end == ',' ? end + 1 : end;
                    if (lvl < 0 || lvl >= a11y::kHudSizeLevels) continue;
                    std::vector<b3gfx::DrawItem> vitems(items.begin(), items.begin() + std::ptrdiff_t(hud_lo));
                    ls.view.hud_size = int(lvl);
                    ls.view.hud_carousel = f.carousel; ls.view.hud_tick = f.tick;
                    ls.view.hud_list(*dev, f.hud, ls.feed.models().hud.textures, o.size_set ? float(w) / float(h) : 4.0f / 3.0f, vitems, h, w, &hp);
                    vitems.insert(vitems.end(), items.begin() + std::ptrdiff_t(hud_hi), items.end());
                    std::snprintf(path, sizeof path, "%s/live_%u_%g_hud%d.png", o.out_dir.c_str(), poll, double(alpha), a11y::hud_size_percent(int(lvl)));
                    if (dev->draw_offscreen(w, h, vfp, vitems, rgba) && b3asset::write_png_rgba(path, w, h, rgba.data()))
                        std::printf("[b3live] shot poll %u: HUD SIZE %d%% -> %s\n", poll, a11y::hud_size_percent(int(lvl)), path);
                }
                ls.view.hud_size = keep;
            }
            std::fflush(stdout);
        }
        ls.shot_seg.reset();   // (the shots' own segments only while each is drawn)
        if (ended) break;
        // bench: one display frame as the window draws it (game camera, interpolated), offscreen with read-back
        if (o.bench_w > 0 && !ls.ready() && ls.feed.state() == LiveFeed::State::kSynced && !ls.feed.empty()) {
            // a front-end frame as the window draws it
            const std::uint64_t cnow = b3live::now_ns();
            double x = display_x(clock, ls.feed, o, o.delay, cnow);
            if (const long hold = ls.hold_before_race(); hold >= 0) x = std::min(x, double(hold));
            Frame f;
            if (ls.frontend_frame(x, f)) {
                race_log.frame(ls, false, 0);
                b3gfx::FrameParams fp;
                items.clear();
                const float fa = float(o.bench_w) / float(o.bench_h);
                fe_prep_arm(ls, f, fa, o.bench_h, o.bench_w);
                ls.view.frontend_frame(*dev, f, ls.feed.models().heads, ls.feed.models().hud.textures, fa, o.bench_w, o.bench_h, fp, items);
                fe_prep_next(ls, *dev, f, fa, o.bench_h, o.bench_w);
                const std::uint64_t f1 = b3live::now_ns();
                if (!dev->draw_offscreen(o.bench_w, o.bench_h, fp, items, rgba)) ++bench_failed;
                const std::uint64_t f2 = b3live::now_ns();
                // B3NATIVE_FE_FRAMEHASH=1: each front-end bench frame's pixels, by the tick shown (and x on the car
                // pages, whose frames are interpolated): two runs compared on the keys both drew
                static const bool fe_hash = [] { const char* e = std::getenv("B3NATIVE_FE_FRAMEHASH"); return e && *e == '1'; }();
                if (fe_hash && !rgba.empty()) {
                    std::uint64_t hh = 1469598103934665603ull;
                    for (const std::uint8_t b : rgba) hh = (hh ^ b) * 1099511628211ull;
                    if (f.fe_car) std::printf("[b3live] FE-2 frame hash tick %zu x %.6f: %016llx\n", f.tick, x, (unsigned long long)hh);
                    else std::printf("[b3live] FE-2 frame hash tick %zu: %016llx\n", f.tick, (unsigned long long)hh);
                }
                lat_log.frame(ls.feed, f, clock, f0, cnow, f2);
                if (!bench_dump.empty()) bench_frame_dump(ls.feed.at(std::min(f.tick, ls.feed.last())).poll, f1 - f0, f2 - f1, rgba);
                static const double slow_ms = [] { const char* e = std::getenv("B3_BENCH_SLOW"); return e ? std::atof(e) : 0.0; }();
                if (slow_ms > 0 && double(f1 - f0) / 1e6 >= slow_ms)   // the front end's slow builds
                    std::printf("[b3live] bench slow front-end build: poll %u, %.1f ms\n", ls.feed.at(std::min(f.tick, ls.feed.last())).poll, double(f1 - f0) / 1e6);
                fe_build.push_back(double(f1 - f0) / 1e6);
                fe_draw.push_back(double(f2 - f1) / 1e6);
                fe_frame.push_back(double(f2 - f0) / 1e6);
            } else SDL_Delay(1);
        } else if (o.bench_w > 0 && ls.ready()) {
            const std::uint64_t cnow = b3live::now_ns();
            const double x = display_x(clock, ls.feed, o, o.delay, cnow);
            {
                ClockStats& c = cstat[clock.rate < 45.0 ? 1 : 0];
                ++c.frames;
                c.starved += clock.starved;
                c.lag_ms.push_back(clock.age_ms);
                if (prev_seg == ls.feed.segment().id && prev_ns && cnow > prev_ns) {
                    if (x < prev_x) ++c.backwards;
                    c.speed.push_back((x - prev_x) / (double(cnow - prev_ns) * 1e-9 * clock.rate));
                }
                if (prev_seg == ls.feed.segment().id && !clock.ff_hold && ls.feed.state() != LiveFeed::State::kEnded)   // (motionend)
                    bstats.frame(cnow, x, clock.rate);
                else bstats.reset_run();
                bstats.ticks(ls.feed);
                prev_x = x; prev_ns = cnow; prev_seg = ls.feed.segment().id;
            }
            Frame f;
            b3perf::Scope drawlist_scope(b3perf::kDrawList);   // the bench's frames: B3_PERF_LOG
            {
                b3perf::Scope interp_scope(b3perf::kDlInterp);
                ls.frame(x, lat_mode != Latency::kNewest, f);
                blend.apply(ls, x, lat_mode != Latency::kNewest, f, cnow);
                race_log.frame(ls, true, ls.feed.at(f.tick).poll);
            }
            b3gfx::FrameParams fp;
            ls.view.list_done(items);   // view.h list_handback
            items.clear();
            const float ba = float(o.bench_w) / float(o.bench_h);
            if (f.split) {
                ls.view.split_frame(*dev, f, ls.feed.models().heads, ls.feed.models().hud.textures, false, o.fog, o.specular, o.bench_w, o.bench_h,
                                    2.0f * ba, ba, views, sfp, items);
            } else {
            ls.params(f, ba, o.fog, o.specular, fp);
            ls.view.render_aspect = ba;
            {
                b3perf::Scope world_scope(b3perf::kDlWorld);
                ls.view.cull_view_proj = kTrackCull ? fp.view_proj : nullptr;   // natfps R4
                // B3NATIVE_PRESENT=60: the window loop's 60 mode in the bench (the PC proof: tick and in-between
                // frames, their list CPU, B3NATIVE_PRESENT_LOG, B3_SIXTY_CHECK=<n>'s pixel check)
                ls.view.static_reuse = kBench60;
                ls.view.cull_guard = kBench60 ? 1.3f : 1.02f;
                const std::uint64_t reused0 = ls.view.static_reused, l0 = b3live::now_ns();
                if (kAheadSelf) ls.view.hud_prefetch(*dev, f.hud, ls.feed.models().hud.textures, ba, o.bench_h, o.bench_w);
                if (kUploadTest) ls.view.hud_ahead_upload(*dev, true);
                ls.view.hud_prep_arm(f.hud, ls.feed.models().hud.textures, ba, o.bench_h, o.bench_w);   // r9B step 2: built during draw_list
                ls.view.list_handback = true;
                ls.view.draw_list(*dev, f, ls.feed.models().heads, false, fp.eye, items);
                ls.view.list_handback = false;
                ls.view.static_reuse = false;
                const int kind = ls.view.static_reused != reused0 ? 1 : 0;
                if (kBench60) {
                    ++b60_frames[kind];
                    b60_ns[kind] += b3live::now_ns() - l0;
                }
                if (kBench60 && kind == 1 && kSixtyCheck > 0 && ++b60_between % std::uint64_t(kSixtyCheck) == 0) {
                    std::vector<b3gfx::DrawItem> fresh;   // the same frame's list built whole (no reuse)
                    // (B3_SIXTY_CHECK_ANIM=0: the animated materials at the tick's first frame in both, as the reused
                    // list has them: what is left is the cull and the list's order)
                    ls.view.cull_guard = 1.02f;
                    const bool anim = ls.view.animate;
                    if (env_int("B3_SIXTY_CHECK_ANIM", 1) == 0) ls.view.animate = false;
                    ls.view.draw_list(*dev, f, ls.feed.models().heads, false, fp.eye, fresh);
                    ls.view.animate = anim;
                    if (env_int("B3_SIXTY_CHECK_SELF", 0)) fresh = items;   // the control: the same list drawn twice
                    std::vector<std::uint8_t> pa, pb;
                    // (the bloom off in both: its picture is kept in the device from draw to draw, so two draws of one
                    // list differ)
                    b3gfx::FrameParams fpc = fp;
                    fpc.bloom.on = false;
                    const bool ok = dev->draw_offscreen(o.bench_w, o.bench_h, fpc, items, pa) && dev->draw_offscreen(o.bench_w, o.bench_h, fpc, fresh, pb);
                    std::size_t diff = 0;
                    for (std::size_t i = 0; ok && i < pa.size() && i < pb.size(); ++i) diff += pa[i] != pb[i];
                    ++b60_checks;
                    if (!ok || diff || pa.size() != pb.size()) ++b60_bad;
                    if (diff) b60_bytes += diff;
                    std::printf("[b3live] sixty check frame %llu (tick %zu, alpha %.3f): %zu reused items vs %zu built, %zu bytes differ%s\n",
                                static_cast<unsigned long long>(bench_frames), f.tick, double(f.alpha), items.size(), fresh.size(), diff,
                                ok ? "" : " (draw failed)");
                }
                if (kBench60 && kSixtyForce && kind == 0 && !f.split) {
                    Frame fa, f2;
                    if (f.tick >= 1 + ls.feed.first()) {
                        ls.frame(double(f.tick) - 0.75, true, fa);
                        ls.frame(double(f.tick) - 0.25, true, f2);
                    }
                    if (f.tick >= 1 + ls.feed.first() && fa.tick + 1 == f.tick && f2.tick == fa.tick && !fa.split && !f2.split) {
                        b3gfx::FrameParams fpa, fp2;
                        ls.params(fa, ba, o.fog, o.specular, fpa);
                        ls.params(f2, ba, o.fog, o.specular, fp2);
                        std::vector<b3gfx::DrawItem> mid, fresh;
                        ls.view.static_reuse = true;
                        ls.view.cull_guard = 1.3f;
                        ls.view.cull_view_proj = kTrackCull ? fpa.view_proj : nullptr;
                        ls.view.list_handback = true;   // the pair through the hand-back (view.h list_handback)
                        ls.view.draw_list(*dev, fa, ls.feed.models().heads, false, fpa.eye, mid);   // the tick frame (its list dropped)
                        ls.view.list_done(mid);
                        mid.clear();
                        ls.view.cull_view_proj = kTrackCull ? fp2.view_proj : nullptr;
                        const std::uint64_t r0 = ls.view.static_reused;
                        ls.view.draw_list(*dev, f2, ls.feed.models().heads, false, fp2.eye, mid);
                        ls.view.list_handback = false;
                        ls.view.static_reuse = false;
                        ls.view.cull_guard = 1.02f;
                        const bool was_reused = ls.view.static_reused != r0;
                        const bool anim = ls.view.animate;
                        if (env_int("B3_SIXTY_CHECK_ANIM", 1) == 0) ls.view.animate = false;
                        ls.view.draw_list(*dev, f2, ls.feed.models().heads, false, fp2.eye, fresh);
                        ls.view.animate = anim;
                        std::vector<std::uint8_t> pa, pb;
                        fp2.bloom.on = false;
                        const bool ok = dev->draw_offscreen(o.bench_w, o.bench_h, fp2, mid, pa) && dev->draw_offscreen(o.bench_w, o.bench_h, fp2, fresh, pb);
                        std::size_t diff = 0;
                        for (std::size_t i = 0; ok && i < pa.size() && i < pb.size(); ++i) diff += pa[i] != pb[i];
                        ++b60_checks;
                        if (!ok || diff || pa.size() != pb.size()) ++b60_bad;
                        if (diff) b60_bytes += diff;
                        std::printf("[b3live] sixty force check frame %llu (tick %zu, alpha %.3f -> %.3f): %s, %zu in-between items vs %zu built, %zu bytes differ%s\n",
                                    static_cast<unsigned long long>(bench_frames), f2.tick, double(fa.alpha), double(f2.alpha),
                                    was_reused ? "in-between" : "NOT an in-between frame", mid.size(), fresh.size(), diff, ok ? "" : " (draw failed)");
                        ls.view.list_done(mid);
                        ls.view.cull_view_proj = kTrackCull ? fp.view_proj : nullptr;
                    }
                }
                if (present_log && !f.vehicles.empty() && !f.split) {
                    const float* pc = LiveScene::player_car(f);
                    if (!pc) pc = f.vehicles.front().body.r[3];
                    std::fprintf(present_log, "%llu %.4f %zu %.4f %.4f %.4f %.4f %.4f %.4f %.4f %d\n", (unsigned long long)cnow, x, f.tick, double(f.alpha),
                                 double(f.cam.m.r[3][0]), double(f.cam.m.r[3][1]), double(f.cam.m.r[3][2]), double(pc[0]), double(pc[1]), double(pc[2]),
                                 kBench60 ? kind : -1);
                }
                ls.view.cull_view_proj = nullptr;
            }
            if (cull_check > 0 && kTrackCull && bench_frames % std::uint64_t(cull_check) == 0) {   // the pixel check
                std::vector<b3gfx::DrawItem> full;   // neither culled nor merged (natfps R4)
                const bool wm = ls.view.world_merge;
                ls.view.world_merge = false;
                ls.view.draw_list(*dev, f, ls.feed.models().heads, false, fp.eye, full);
                ls.view.world_merge = wm;
                std::vector<std::uint8_t> pa, pb;
                const bool ok = dev->draw_offscreen(o.bench_w, o.bench_h, fp, items, pa) && dev->draw_offscreen(o.bench_w, o.bench_h, fp, full, pb);
                std::size_t diff = 0;
                for (std::size_t i = 0; ok && i < pa.size() && i < pb.size(); ++i) diff += pa[i] != pb[i];
                ++cull_checks;
                if (!ok || diff || pa.size() != pb.size()) ++cull_bad;
                std::printf("[b3live] track cull check frame %llu: %zu items culled vs %zu full, %zu bytes differ%s\n",
                            static_cast<unsigned long long>(bench_frames), items.size(), full.size(), diff, ok ? "" : " (draw failed)");
            }
            if (carpal_check > 0 && bench_frames % std::uint64_t(carpal_check) == 0) {   // the pixel check
                std::vector<b3gfx::DrawItem> pal;
                const std::size_t moved = b3gfx::batch::car_palette_order(items, pal);
                std::vector<std::uint8_t> pa, pb;
                const bool ok = dev->draw_offscreen(o.bench_w, o.bench_h, fp, items, pa) && dev->draw_offscreen(o.bench_w, o.bench_h, fp, pal, pb);
                std::size_t diff = 0;
                for (std::size_t i = 0; ok && i < pa.size() && i < pb.size(); ++i) diff += pa[i] != pb[i];
                ++cp_checks;
                cp_moved += moved;
                cp_bytes += diff;
                if (!ok || diff || pa.size() != pb.size()) ++cp_bad;
                if (diff || !ok)
                    std::printf("[b3live] WP-I car palette check frame %llu: %zu parts moved, %zu bytes differ%s\n",
                                static_cast<unsigned long long>(bench_frames), moved, diff, ok ? "" : " (draw failed)");
            }
            HudProjection hp;
            std::memcpy(hp.view_proj, fp.view_proj, sizeof hp.view_proj);
            hp.vehicles = &f.vehicles;
            const std::uint64_t h0 = vsplit.on ? b3live::now_ns() : 0;
            const std::size_t nworld = items.size();
            b3perf::Scope hud_scope(b3perf::kDlHud);
            ls.view.hud_carousel = f.carousel; ls.view.hud_tick = f.tick;
            ls.view.hud_list(*dev, f.hud, ls.feed.models().hud.textures, ba, items, o.bench_h, o.bench_w, &hp);
            hud_scope.end();
            {   // view.h hud_ahead: the next tick frame's HUD built on the worker meanwhile
                const std::size_t nt = ls.view.hud_ahead_target(f.tick);
                if (!ls.feed.empty() && nt >= ls.feed.first() && nt <= ls.feed.last()) ls.view.hud_prefetch(*dev, ls.feed.at(nt).hud, ls.feed.models().hud.textures, ba, o.bench_h, o.bench_w);
            }
            vsplit.frame(ls.view, vsplit.on ? b3live::now_ns() - h0 : 0, items, nworld);   // natfps R4
            }
            drawlist_scope.end();
            const std::uint64_t f1 = b3live::now_ns();
            if (!bench_nodraw &&   // B3_BENCH_NODRAW=1
                !(f.split ? dev->draw_views_offscreen(o.bench_w, o.bench_h, views, sfp, items, rgba) : dev->draw_offscreen(o.bench_w, o.bench_h, fp, items, rgba))) ++bench_failed;
            if (!f.split) { bench_items += items.size(); ++bench_race; }
            const std::uint64_t f2 = b3live::now_ns();
            {   // paint3 diagnostics (B3_BENCH_DUMP, B3_BENCH_SLOW), as the front end's above
                const unsigned poll = ls.feed.at(std::min(f.tick, ls.feed.last())).poll;
                static const double slow_ms = [] { const char* e = std::getenv("B3_BENCH_SLOW"); return e ? std::atof(e) : 0.0; }();
                if (slow_ms > 0 && double(f1 - f0) / 1e6 >= slow_ms)
                    std::printf("[b3live] bench slow build: poll %u, %.1f ms\n", poll, double(f1 - f0) / 1e6);
                if (!bench_dump.empty()) bench_frame_dump(poll, f1 - f0, f2 - f1, rgba);
            }
            lat_log.frame(ls.feed, f, clock, f0, cnow, f2);
            if (const double a = clock.latch_age_ms(ls.feed, double(std::min(f.tick, ls.feed.last())) + double(f.alpha), f2); a >= 0) sched_age.push_back(a);
            t_build.push_back(double(f1 - f0) / 1e6);
            t_draw.push_back(double(f2 - f1) / 1e6);
            t_frame.push_back(double(f2 - f0) / 1e6);
            ++bench_frames;
            b3perf::frame_end(o.bench_w, o.bench_h);
        } else {
            SDL_Delay(1);
        }
    }
    const auto& f = ls.feed;
    std::printf("[b3live] feed %s ended: %llu records (%llu keyframes), %llu ticks, %llu resyncs; %d track loads (%.0f ms total); %d of %zu shots\n",
                o.name.c_str(), static_cast<unsigned long long>(f.records), static_cast<unsigned long long>(f.keyframes),
                static_cast<unsigned long long>(f.ticks_total), static_cast<unsigned long long>(f.resyncs), ls.loads, ls.load_ms_total,
                shots_written, o.shots.size());
    ls.view.prep_log(true);   // r9B: the tick prep totals of the run
    if (b3live::memlog_quiet::mode() != 0) ls.memq.line(true);
    if (!o.verify.empty())
        std::printf("[b3live] verify against %s: %llu ticks identical, %llu differ, %llu polls not in the file\n", o.verify.c_str(),
                    static_cast<unsigned long long>(f.verified), static_cast<unsigned long long>(f.verify_differ),
                    static_cast<unsigned long long>(f.verify_missing));
    if (!fe_frame.empty()) {
        double total = 0;
        for (double v : fe_frame) total += v;
        std::printf("[b3live] bench %dx%d front end: %zu frames, %.1f fps; ms p50/p95/p99/max: frame %.2f/%.2f/%.2f/%.2f, CPU %.2f/%.2f/%.2f/%.2f,"
                    " GPU draw + read-back %.2f/%.2f/%.2f/%.2f\n", o.bench_w, o.bench_h, fe_frame.size(), 1000.0 * double(fe_frame.size()) / total,
                    pct(fe_frame, 50), pct(fe_frame, 95), pct(fe_frame, 99), pct(fe_frame, 100), pct(fe_build, 50), pct(fe_build, 95),
                    pct(fe_build, 99), pct(fe_build, 100), pct(fe_draw, 50), pct(fe_draw, 95), pct(fe_draw, 99), pct(fe_draw, 100));
    }
    if (kBench60) {   // sixty R5
        auto ms = [](std::uint64_t ns, std::uint64_t n) { return n ? double(ns) / double(n) / 1e6 : 0.0; };
        ls.view.sixty_log();
        std::printf("[b3live] sixty bench (sixty R5): %llu tick frames (list %.3f ms), %llu in-between (list %.3f ms); pixel checks %llu, %llu "
                    "differ (%llu bytes)\n",
                    (unsigned long long)b60_frames[0], ms(b60_ns[0], b60_frames[0]), (unsigned long long)b60_frames[1], ms(b60_ns[1], b60_frames[1]),
                    (unsigned long long)b60_checks, (unsigned long long)b60_bad, (unsigned long long)b60_bytes);
    }
    if (present_log) std::fclose(present_log);
    if (cp_checks > 0)
        std::printf("[b3live] WP-I car palette check (B3_CARPAL_CHECK): %llu frames, %.1f parts moved a frame, %llu frames differ (%llu bytes)\n",
                    static_cast<unsigned long long>(cp_checks), double(cp_moved) / double(cp_checks), static_cast<unsigned long long>(cp_bad),
                    static_cast<unsigned long long>(cp_bytes));
    if (bench_race > 0 || cull_checks > 0)   // natfps R4
        std::printf("[b3live] track cull: %s; race list items %.1f a frame (%llu frames); culled %llu units, %llu items; merged %llu items; pixel checks %llu, %llu differ\n",
                    kTrackCull ? "on" : "off", double(bench_items) / double(bench_race ? bench_race : 1), static_cast<unsigned long long>(bench_race),
                    static_cast<unsigned long long>(ls.view.cull_units_cut), static_cast<unsigned long long>(ls.view.cull_items_cut), static_cast<unsigned long long>(ls.view.world_merged),
                    static_cast<unsigned long long>(cull_checks), static_cast<unsigned long long>(cull_bad));
    if (bench_frames > 0) {
        double total = 0;
        for (double v : t_frame) total += v;
        std::printf("[b3live] bench %dx%d: %llu frames (%llu failed), %.1f fps while racing; ms p50/p95/p99/max: frame %.2f/%.2f/%.2f/%.2f,"
                    " CPU (drain + frame + draw list) %.2f/%.2f/%.2f/%.2f, GPU draw + read-back %.2f/%.2f/%.2f/%.2f\n",
                    o.bench_w, o.bench_h, static_cast<unsigned long long>(bench_frames), static_cast<unsigned long long>(bench_failed),
                    1000.0 * double(bench_frames) / total, pct(t_frame, 50), pct(t_frame, 95), pct(t_frame, 99), pct(t_frame, 100),
                    pct(t_build, 50), pct(t_build, 95), pct(t_build, 99), pct(t_build, 100), pct(t_draw, 50), pct(t_draw, 95),
                    pct(t_draw, 99), pct(t_draw, 100));
        for (int k = 0; k < 2; ++k) {
            ClockStats& c = cstat[k];
            if (!c.frames) continue;
            std::printf("[b3live] clock %s ticks (%s rule): %llu frames, delay %.1f ticks; age of the shown state ms p1/p50/p99/max %.1f/%.1f/%.1f/%.1f;"
                        " at the newest tick %llu (%.2f %%), steps backwards %llu; speed / tick rate p0.1/p1/p50/p99/p99.9 %.2f/%.2f/%.3f/%.2f/%.2f\n",
                        k ? "30 Hz (crash)" : "60 Hz (race)", o.clock_old ? "db55faa" : "live2 groups", static_cast<unsigned long long>(c.frames), o.delay, pct(c.lag_ms, 1),
                        pct(c.lag_ms, 50), pct(c.lag_ms, 99), pct(c.lag_ms, 100), static_cast<unsigned long long>(c.starved),
                        100.0 * double(c.starved) / double(c.frames), static_cast<unsigned long long>(c.backwards), pct(c.speed, 0.1),
                        pct(c.speed, 1), pct(c.speed, 50), pct(c.speed, 99), pct(c.speed, 99.9));
        }
        if (bstats.frames) std::printf("%s\n", bstats.summary("bench").c_str());   // stutter
        if (!sched_age.empty())
            std::printf("[b3live] latency %s: latch -> frame done ms p5/p50/p95/p99 %.1f/%.1f/%.1f/%.1f, schedule margin %.1f ms\n", o.latency.c_str(),
                        pct(sched_age, 5), pct(sched_age, 50), pct(sched_age, 95), pct(sched_age, 99), clock.margin_ms);
    }
    WindowStats::print_decode(ls.feed);   // perf
    lat_log.write(o, "offscreen", 0);
    warm_end(*dev, warm_file);
    std::fflush(stdout);
    dev.reset();
    if (hidden) SDL_DestroyWindow(hidden);
    SDL_Quit();
    return shots_written == int(o.shots.size()) && f.verify_differ == 0 ? 0 : 1;
}

// Start-up stages of the live window, logged with a watchdog that reports a stage taking over 5 s (first windowed
// test).
struct StageLog {
    std::atomic<const char*> stage{"start"};
    std::atomic<std::uint64_t> since{0};
    std::atomic<bool> done{false};
    std::thread watch;
    StageLog() {
        since = b3live::now_ns();
        watch = std::thread([this] {
            std::uint64_t reported = 0;
            while (!done) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                const std::uint64_t at = since, now = b3live::now_ns();
                if (!done && now - at > 5000000000ull && now - reported > 5000000000ull) {
                    std::printf("[b3live] watchdog: still in stage '%s' after %.1f s\n", stage.load(), double(now - at) * 1e-9);
                    std::fflush(stdout);
                    reported = now;
                }
            }
        });
    }
    ~StageLog() { finish(); }
    void enter(const char* s) {
        std::printf("[b3live] stage: %s\n", s);
        std::fflush(stdout);
        stage = s;
        since = b3live::now_ns();
    }
    void finish() {
        done = true;
        if (watch.joinable()) watch.join();
    }
};

// the game's stop (live.h set_game_stopped)
namespace {
std::mutex g_stop_m;
std::string g_stop_function;
std::atomic<bool> g_stopped{false};
}  // namespace
void set_game_stopped(const std::string& function) {
    std::lock_guard<std::mutex> lk(g_stop_m);
    g_stop_function = function.empty() ? std::string("unknown") : function;
    g_stopped.store(true, std::memory_order_release);
}
std::string game_stopped() {
    if (!g_stopped.load(std::memory_order_acquire)) return {};
    std::lock_guard<std::mutex> lk(g_stop_m);
    return g_stop_function;
}

// whether the PC runs on battery (BATTERY SAVER). SDL's power state; B3_FORCE_BATTERY=1 / 0 forces it (a test aid: the
// checks run on desktops)
static bool on_battery_power() {
    if (const char* e = std::getenv("B3_FORCE_BATTERY")) return e[0] == '1';
    return SDL_GetPowerInfo(nullptr, nullptr) == SDL_POWERSTATE_ON_BATTERY;
}

int run_live_window(const LiveOptions& o) {
    StageLog sl;
    sl.enter("SDL_Init");
    // The game's window keeps the focus when this one appears (the player plays there; this window only shows).
    // (--activate when this is the only window)
    SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, o.activate ? "1" : "0");
    // the game's identity for the desktop (Wayland app-id, the Windows / macOS app name)
    if (o.inproc) SDL_SetAppMetadata("Burnout 3 Native", b3port::version(), "b3port.native");
    // issue #16 (b3port/trigger_rumble.h): TRIGGER RUMBLE on Windows: SDL's RawInput controller path, which reaches an
    // Xbox pad's trigger motors (read at the joystick subsystem's start: before SDL_Init; only with the row on)
    if (b3port::apply_trigger_rumble_hints(o.settings && o.settings->rumble_triggers))
        std::printf("[b3pad] TRIGGER RUMBLE: SDL's RawInput controller path (the trigger motors of Xbox pads)\n");
    if (!SDL_Init(SDL_INIT_VIDEO)) { std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()); return 1; }
    sl.enter("SDL_CreateWindow");
    // test builds: the native game's title carries the build's version (include/b3report/version.h)
    const std::string title_name = o.inproc ? std::string("Burnout 3 (native) ") + b3port::version() : std::string("b3live");
    SDL_Window* win = SDL_CreateWindow((title_name + (o.inproc && o.safe_mode ? " - SAFE MODE" : "")).c_str(), o.w, o.h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                                             (o.fullscreen ? SDL_WINDOW_FULLSCREEN : 0));
    if (!win) { std::fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError()); return 1; }
    if (o.inproc) {   // the game's window: the built-in B3 icon (taskbar, Dock, Alt-Tab)
        if (SDL_Surface* icon = b3port::app_icon_surface()) {
            SDL_SetWindowIcon(win, icon);
            SDL_DestroySurface(icon);
        }
    }
    sl.enter("GPU device and swapchain");
    b3gfx::Options opt;
    opt.msaa = o.msaa;
    opt.dither = o.dither;
    if (o.settings) { filter_options(o.settings->filter, opt); scale_options(*o.settings, opt); }
    if (o.settings && o.settings->dither) opt.dither = 1.0f;   // DITHER
    opt.driver = o.driver;
    if (opt.driver.empty() && o.settings) opt.driver = graphics_api_driver(*o.settings);   // d3d12 (GRAPHICS API; --driver wins)
    opt.present = o.vsync ? b3gfx::PresentMode::kVsync : b3gfx::PresentMode::kUncapped;
    const Latency lat_mode = latency_mode(o);
    // the low-latency modes keep the GPU's frame queue short and wait for the swapchain before sampling the clock.
    const bool fif_auto = lat_mode != Latency::kSmooth && o.frames_in_flight < 0 && o.latency_auto &&
                          !(std::getenv("B3_FIF_AUTO") && std::getenv("B3_FIF_AUTO")[0] == '0');
    if (lat_mode != Latency::kSmooth) opt.frames_in_flight = o.frames_in_flight < 0 ? 1 : o.frames_in_flight;
    // Auto's 1 / 2 held by the device (no SDL_SetGPUAllowedFramesInFlight at a change: that one stalls a frame)
    opt.frames_soft = fif_auto && !(std::getenv("B3_FIF_SOFT") && std::getenv("B3_FIF_SOFT")[0] == '0');
    std::string err;
    auto dev = b3gfx::Device::create(win, opt, &err);
    if (!dev) { std::fprintf(stderr, "b3gfx: %s\n", err.c_str()); return 1; }
    // renderpipe.h; B3NATIVE_RENDER_PIPE=1, the GXM device: the loop's device behind the two-stage pipeline, active in
    // the race's full-frame 60 mode only (set at each pass's top below)
    b3replay::PipeDevice* render_pipe = nullptr;
    if (const b3replay::PipeConfig pipe_cfg = b3replay::PipeConfig::from_env(); b3replay::PipeDevice::wanted(*dev, pipe_cfg)) {
        auto pd = std::make_unique<b3replay::PipeDevice>(std::move(dev), pipe_cfg);
        render_pipe = pd.get();
        dev = std::move(pd);
    }
    b3asset::set_hd_compressed(dev->supports_bc());   // HD replacements stay BC on the GPU
    hd_memory_mode(*dev, o.settings ? &*o.settings : nullptr);   // HD TEXTURE MEMORY
    std::printf("[b3live] window: feed %s, driver %s, MSAA %dx, present %s, %d frames in flight%s, latency %s\n", o.name.c_str(), dev->driver_name(),
                dev->msaa(), dev->present_mode_name(), dev->frames_in_flight(), fif_auto ? " (auto)" : "", o.latency.c_str());
    b3gfx::FramesAuto fif;
    fif.set_current(dev->frames_in_flight());
    // FRAMES IN FLIGHT Auto judges the GPU's waits (the fences); the swapchain acquire's wait is the presentation
    // side's (a free image / drawable: macOS's compositor hands CAMetalLayer drawables back at the display's rate)
    const bool fif_all_waits = std::getenv("B3_FIF_WAITS") && std::string(std::getenv("B3_FIF_WAITS")) == "all";
    // B3_PERF_BISECT=<seconds per step> (perfbisect.h); B3_GPU_TIME=<n>: the GPU's work on every n-th frame
    b3replay::PerfBisect bisect(std::getenv("B3_PERF_BISECT") ? std::atof(std::getenv("B3_PERF_BISECT")) : 0.0);
    const int gpu_every = std::getenv("B3_GPU_TIME") ? std::max(0, std::atoi(std::getenv("B3_GPU_TIME"))) : bisect.on() ? 4 : 0;
    dev->set_gpu_timing(gpu_every);
    if (bisect.on())
        std::printf("[perfbisect] on: during the race frames each step turns passes off for its seconds (then the table); GPU work "
                    "sampled on every %d-th frame; MSAA %dx, present %s, %d frames in flight%s\n", gpu_every, dev->msaa(),
                    dev->present_mode_name(), dev->frames_in_flight(), fif_auto ? " (auto)" : "");
    else if (gpu_every) std::printf("[b3live] GPU work timed on every %d-th window frame (B3_GPU_TIME)\n", gpu_every);
    float fif_refresh = -1.0f;   // the display's refresh rate Auto aims for (< 0: read it)
    const std::string warm_file = warm_path(o, true);
    warm_start(*dev, warm_file);
    // test builds: the system in the run log (bug reports: the same lines as their system-info.txt)
    const std::string gpu_desc = b3port::gpu_description(static_cast<SDL_GPUDevice*>(dev->sdl_gpu_device()));
    if (o.native_pad) {
        const std::string info = b3port::system_info(gpu_desc, false);
        for (std::size_t a = 0, b; a < info.size(); a = b + 1) {
            b = info.find('\n', a);
            if (b == std::string::npos) b = info.size();
            std::printf("[b3live] system %s\n", info.substr(a, b - a).c_str());
        }
    }
    std::fflush(stdout);
    sl.enter("feed and car scan");
    const std::uint64_t boot_stage_t0 = b3live::now_ns();   // the stage's parts (log only)
    LiveScene ls(o);
    const std::uint64_t boot_stage_t1 = b3live::now_ns();
    const bool env_world_set = ls.view.car_env_world;   // B3_PERF_BISECT's reflections step puts it back
    ls.async_routes = true;   // the route decoded on a worker, the window drawing meanwhile
    DisplayClock clock;
    clock.old_rule = o.clock_old;
    MotionBlend blend;   // low mode's correction blend
    blend.ms = lat_mode == Latency::kLow && o.lead > 0 ? o.blend_ms : 0.0;
    ls.view.effects.async_sparks = true;   // a crash's spark build on a worker, not in the frame
    ls.view.async_paint = true;            // a car's paint map made on a worker, not in the frame
    bool running = true, interpolate = true, game_cull = false, fog = o.fog, specular = o.specular;
    // our PC settings (--settings at start, then each HSET record the game publishes when they change)
    double max_fps = o.max_fps;
    bool skip_hint_setting = true;
    // the FPS COUNTER's view (the setting, or --fps-counter; the shortcut cycles it for the session) and its corner
    FpsView fps_view = o.fps_counter ? FpsView::kStandard : FpsView::kOff;
    FpsCorner fps_corner = FpsCorner::kTopLeft;
    FpsInfo fps_info;
    {
        const std::size_t paren = gpu_desc.find(" (");
        fps_info.gpu = gpu_desc.substr(0, paren);
        const std::string drv = dev->driver_name() ? dev->driver_name() : "";
        fps_info.backend = drv == "vulkan" ? "VULKAN" : drv == "direct3d12" ? "D3D12" : drv == "metal" ? "METAL" : drv;
        for (char& ch : fps_info.backend) ch = char(std::toupper(static_cast<unsigned char>(ch)));
        for (char& ch : fps_info.gpu) ch = char(std::toupper(static_cast<unsigned char>(ch)));
        if (gpu_desc.empty() || fps_info.gpu == "UNKNOWN GPU") fps_info.gpu.clear();
    }
    int prompts_setting = 0;   // SETTINGS > BUTTON PROMPTS
    std::uint32_t settings_serial = 0;
    // BATTERY SAVER (opt-in): while SDL reports the PC on battery the settings in effect are b3settings::on_battery's
    // copy (60 fps, sparks and debris at most Medium); the power state is read every couple of seconds
    b3settings::Settings cur_settings;
    // FULLSCREEN applies when the setting changes, not on every apply (any other setting's change, a new HSET record):
    // F11 / Alt+Enter's choice stays until the setting itself is changed.
    int fullscreen_applied = -1;   // the FULLSCREEN setting last applied; -1: none yet
    bool battery_now = false;
    std::uint64_t battery_checked_ns = 0;
    int vsync_setting = -1;   // the VSYNC row as last seen (-1: not yet; the start's present mode stands)
    std::uint64_t settings_applies = 0;   // apply_settings calls (an armed part dropped when one ran after it)
    auto apply_settings = [&](const b3settings::Settings& stored) {
        ++settings_applies;
        cur_settings = stored;
        battery_now = stored.battery_saver && on_battery_power();
        const b3settings::Settings s = battery_now ? b3settings::on_battery(stored) : stored;
        if (battery_now) std::printf("[b3settings] on battery: BATTERY SAVER holds the frame rate to 60 and the effects to Medium at most\n");
        apply_view(ls.view, s);
        NativeAudio::instance().set_rain_volume(ls.view.rain_audio_volume());   // RAIN VOLUME at once
        NativePad::instance().set_hold_unfocused(s.pause_unfocused);   // native_play's focus hold
        NativePad::instance().set_boost_toggle(s.boost_mode == 1);    // BOOST Toggle (opt-in, input-changing)
        NativePad::instance().set_instant_restart(s.instant_restart == 1);   // INSTANT RESTART (opt-in, input-injecting)
        NativePad::instance().set_series_shoulders(s.series_shoulders == 1);   // CAR SERIES ON L1 / R1 (on by default, input-changing)
        GarageCam::instance().set_enabled(s.garage_camera);   // GARAGE CAMERA (drawn only)
        OrbitCam::instance().set_enabled(s.orbit_camera);     // ORBIT CAMERA (drawn only)
        OrbitCam::instance().set_style(s.orbit_style);        // ORBIT STYLE
        OrbitCam::instance().set_roll(s.camera_roll);          // CAMERA ROLL (drawn only)
        FinishCam::instance().set_level(s.finish_camera);      // FINISH CAMERA (drawn only)
        ReplayCams::instance().set_stay(s.replay_camera_stay);   // REPLAY CAMERA CUTS (drawn only)
        NativePad::instance().set_rumble(s.rumble == 1, s.rumble_strength, s.rumble_triggers);
        NativePad::instance().set_analog_pedals(s.analog_pedals);
        NativePad::instance().set_adaptive_triggers(s.adaptive_triggers == 1, s.adaptive_triggers_strength);   // pad1 (presentation only)
        interpolate = s.interpolation;
        specular = o.specular && s.specular;
        max_fps = frame_cap_in_effect(s.frame_cap) > 0 ? double(frame_cap_in_effect(s.frame_cap)) : o.max_fps;   // Auto
        fps_view = fps_view_from_setting(s.fps_view);
        if (o.fps_counter && fps_view == FpsView::kOff) fps_view = FpsView::kStandard;
        fps_corner = fps_corner_from_setting(s.fps_corner);
        fps_info.preset = b3settings::preset_name(b3settings::matching_preset(stored));   // what the user chose, not the battery copy
        skip_hint_setting = s.skip_hint;
        prompts_setting = s.button_prompts;
        dev->set_dither(o.dither > 0.0f || s.dither ? 1.0f : 0.0f);   // DITHER
        // VSYNC live (the swapchain's present mode set again when the row changes; the start's own, from the row,
        // --vsync or $B3_VSYNC, stays until then)
        if (vsync_setting < 0) {
            vsync_setting = int(s.vsync);
        } else if (int(s.vsync) != vsync_setting) {
            vsync_setting = int(s.vsync);
            const bool ok = dev->set_present(s.vsync ? b3gfx::PresentMode::kVsync : b3gfx::PresentMode::kUncapped);
            std::printf("[b3settings] VSYNC %s: present mode %s%s\n", s.vsync ? "On" : "Off", dev->present_mode_name(), ok ? "" : " (not changed)");
            std::fflush(stdout);
        }
        dev->set_render_scale(float(std::clamp(s.render_scale, 50, 200)) / 100.0f);   // RENDER SCALE (up to 200)
        dev->set_sharp_upscale(s.upscaling != 0);   // 1.1 UPSCALING
        const bool want_full = fullscreen_applied < 0 ? (s.fullscreen || o.fullscreen) : s.fullscreen;
        if (fullscreen_applied < 0 || int(s.fullscreen) != fullscreen_applied) {
            const bool full = (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) != 0;
            if (full != want_full) SDL_SetWindowFullscreen(win, want_full);
            fullscreen_applied = int(s.fullscreen);
        }
    };
    if (o.settings) apply_settings(*o.settings);
    const std::uint64_t boot_stage_t2 = b3live::now_ns();
    // the PC SETTINGS page (pcpage.h) starts from the settings loaded at start and saves to the same file
    PcPage& pc_page = PcPage::instance();
    if (o.settings) pc_page.load_settings(*o.settings);
    std::uint64_t pc_page_ns = 0;
    // the tuning console's favourites and recently changed values, kept beside the settings
    TuneConsole::instance().set_user_dir(o.settings_path.empty() ? std::string() : std::filesystem::path(o.settings_path).parent_path().string());
    carlook::load_user(o.settings_path.empty() ? std::string() : std::filesystem::path(o.settings_path).parent_path().string());
    int loop_stage = 0;   // the first loop's steps are logged too
    {   // where the stage's time went
        const std::uint64_t t3 = b3live::now_ns();
        const double scene = double(boot_stage_t1 - boot_stage_t0) * 1e-6;
        std::printf("[b3live] stage 'feed and car scan' in %.0f ms: the scene %.0f (VDB.XML %.0f, the car scan %.0f: %zu car files%s, the "
                    "rest %.0f), the settings applied %.0f, the PC SETTINGS page / tuning / car looks %.0f\n",
                    double(t3 - boot_stage_t0) * 1e-6, scene, ls.boot_vdb_ms, ls.boot_cars_ms, ls.view.cars.size(),
                    ls.view.cars_job ? " (BOOT-3: started on a worker)" : "",
                    scene - ls.boot_vdb_ms - ls.boot_cars_ms, double(boot_stage_t2 - boot_stage_t1) * 1e-6, double(t3 - boot_stage_t2) * 1e-6);
    }
    sl.enter("first events");
    double delay = o.delay;
    int w = o.w, h = o.h, frames = 0;
    std::uint64_t title_at = b3live::now_ns(), ended_at = 0;
    std::vector<b3gfx::DrawItem> items;
    std::vector<b3gfx::Device::ViewPass> views;   // split-screen frames
    b3gfx::FrameParams sfp;
    bool shot_pending = false;   // F12 -- the next frame also drawn offscreen and saved as a PNG (screenshots/)
    // test builds: F10 (the native game) -- a bug report zip (include/b3report/bug_report.h) on the Desktop (else
    // Documents, else the user data folder), made on a thread; the banner says where
    bool report_pending = false;
    std::future<b3port::BugReportResult> report_job;
    // (a check: $B3_REPORT_AFTER=<s> presses F10 once, that many seconds after the window opened)
    double report_after = [] { const char* e = std::getenv("B3_REPORT_AFTER"); return e && *e ? std::atof(e) : -1.0; }();
    const std::uint64_t report_t0 = b3live::now_ns();
    std::vector<std::thread> shot_writers;
    // F12's results: written by a writer thread, shown here once done (the banner says what happened, not what was
    // meant)
    struct ShotResult { std::string name; std::atomic<int> state{0}; };   // 0 writing, 1 saved, 2 failed
    std::vector<std::shared_ptr<ShotResult>> shot_results;
    std::vector<std::string> shot_names;
    // with --native-pad the window is the native game's pad (nativepad.h): keys and gamepads go to the game, the
    // viewer's keys need Ctrl, and closing the window asks the game to end (native_play)
    NativePad& npad = NativePad::instance();
    if (o.native_pad) npad.enable();
    if (o.native_pad) pc_page.controls_start(o.controls_path);   // the bindings (controls.ini; none: the defaults)
    if (o.native_audio) NativeAudio::instance().open();   // the native game's sound (this thread: SDL's)
    std::uint64_t close_deadline = 0;
    bool cursor_shown = true;   // the system cursor (hidden until the mouse moves: menumouse.h)
    // photo mode (photomode.h; native_play only): the mouse in relative mode while it is on; the camera's frame time
    PhotoMode& photo = PhotoMode::instance();
    bool photo_was = false;
    std::uint64_t photo_ns = 0;
    FpsPanel fps_panel;   // the FPS COUNTER setting or --fps-counter
    SkipHint skip_hint;   // the video skip hint (native_play)
    RaceTimeLabel race_label;   // the track page's DAY / NIGHT label (native_play)
    PaintSelPrompt paint_prompt;   // the PAINT prompt on SELECT CAR (native_play)
    ReplayPrompt replay_prompt;    // the REPLAY prompt on a results page (native_play)
    ElimCountdown elim_countdown;  // TIMED ELIMINATION's countdown (native_play)
    GearIndicator gear_indicator;  // the manual gearbox's gear (native_play)
    DriverLabels driver_labels;    // DRIVER LABELS (native_play)
    SpeedrunPanel speedrun_panel;   // the speedrun timer
    Notice notice;        // safe mode's banner
    std::uint64_t notice_ns = 0;
    Notice save_bubble;   // the save notices (show_save_bubble), apart from the banner
    std::uint64_t save_bubble_ns = 0;
    Notice replay_bubble;   // the replay viewer's camera and driver
    std::uint64_t replay_bubble_ns = 0;
    std::uint32_t replay_bubble_serial = 0;
    if (o.safe_mode) {
        std::vector<std::string> lines = o.safe_forced ? std::vector<std::string>{"SAFE MODE", "STARTED WITH LOW SETTINGS AS ASKED",
                                                                                  "CHANGE THEM IN SETTINGS AT ANY TIME"}
                                                       : std::vector<std::string>{"SAFE MODE", "THE LAST TWO STARTS DID NOT CLOSE CLEANLY",
                                                                                  "THIS RUN USES LOW SETTINGS - YOURS ARE KEPT", "CHANGE THEM IN SETTINGS"};
        if (o.mods_safe_off > 0)   // and without mods (native_play)
            lines.push_back(o.mods_safe_off == 1 ? "YOUR MOD IS OFF FOR THIS RUN" : "YOUR " + std::to_string(o.mods_safe_off) + " MODS ARE OFF FOR THIS RUN");
        notice.show(lines, 12.0f);
    }
    if (!o.settings_path.empty()) {   // portable mode: a write-protected stick
        const b3io::UserDirChoice in_use = b3io::user_dir_choice();
        std::error_code dec;
        if (in_use.kind == b3io::UserDirKind::kPortable && std::filesystem::is_directory(in_use.dir, dec) && !b3io::dir_writable(in_use.dir)) {
            const std::string alert = "SAVE WARNING - THE PORTABLE DATA FOLDER CAN'T BE WRITTEN - SAVES AND SETTINGS WON'T BE KEPT";
            std::printf("[b3live] notice: %s\n", alert.c_str());
            show_save_bubble(save_bubble, alert, pc_page.ui_language());
            save_bubble_ns = 0;
        }
    }
#if defined(__vita__)
    if (const char* sn = std::getenv("B3VITA_START_NOTICE"); sn && *sn) {   // vita_main.cpp's start warning (low ux0 space)
        std::vector<std::string> lines;
        Notice::save_bubble_lines(sn, lines);   // one line per " - " part
        std::printf("[b3live] notice: %s\n", sn);
        save_bubble.show_bubble(std::move(lines), Notice::Tone::kWarn, 12.0f);
        save_bubble_ns = 0;
    }
#endif
    RaceStartLog race_log;
    FpsView fps_logged = FpsView::kOff;
    LatencyLog lat_log;
    lat_log.path = o.latency_log;
    double lat_ema = -1;  // input -> screen estimate for the title and the FPS panel (ms)
    WindowStats wstats;   // perf
    ViewSplit vsplit;     // B3_VIEW_SPLIT=1
    vsplit.arm(ls.view);
    // B3NATIVE_PRESENT_NEW=1 (default in a native-mode Vita build, else 0) -- a frame is drawn only when the feed has a
    // tick it has not drawn yet (30 a second with the 30 Hz race step, B3NATIVE_STEP_HZ=30)
    enum class Present { kAll, kNew, k60 };
    const Present present = [] {
        if (const char* e = std::getenv("B3NATIVE_PRESENT"); e && *e) {
            if (std::strcmp(e, "60") == 0) return Present::k60;
            if (std::strcmp(e, "new") == 0) return Present::kNew;
            return Present::kAll;
        }
        if (const char* e = std::getenv("B3NATIVE_PRESENT_NEW"); e && *e) return std::atoi(e) != 0 ? Present::kNew : Present::kAll;
#if defined(__vita__) && defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        return Present::kNew;
#else
        return Present::kAll;
#endif
    }();
    const bool present_new = present != Present::kAll;   // (the 60 mode: new ticks only outside the race view)
    const bool present60 = present == Present::k60;
    bool last_race_view = false;   // the last drawn frame was the race view
    std::size_t presented_tick = ~std::size_t{0};
    std::uint64_t presented_ns = 0;
    if (present == Present::kNew) std::printf("[b3live] frames drawn on new ticks only (natfps R3)\n");
    if (present60) {
        std::printf("[b3live] 60 FPS present mode (sixty R5): the race every frame, in-between frames reuse their tick's static list\n");
        ls.view.cull_guard = 1.3f;   // the camera's motion over a tick inside the cull's guard band
    }
    set_lod60(ls.view, present60);   // gpu9
    // B3NATIVE_SIXTY_REPROJ=1, the 60 mode; default 0; NOT exact, a switchable picture option: a tick's first race
    // frame goes as FrameParams::reproj kind 1 (the device keeps its 3D, view and cars)
    const bool replay_env = present60 && [] { const char* e = std::getenv("B3NATIVE_SIXTY_REPLAY"); return e && *e == '1'; }();
    const bool reproj_on = present60 && [replay_env] { const char* e = std::getenv("B3NATIVE_SIXTY_REPROJ"); return e && *e ? *e != '0' : !replay_env; }();   // default on in the 60 mode (36.8 -> 43.7-45.2 FPS)
    float reproj_box[4] = {0.45f, -0.4f, 0.6f, 1.0f};
    if (const char* e = std::getenv("B3NATIVE_SIXTY_REPROJ_BOX"); e && *e)
        std::sscanf(e, "%f,%f,%f,%f", &reproj_box[0], &reproj_box[1], &reproj_box[2], &reproj_box[3]);
    // warping around the car and its trail; B3NATIVE_SIXTY_REPROJ_TIGHT=1, default 0: the radius box above (half length
    // 1.0 x the bounding radius, bottom 0.4 x it below the car's origin) holds the road under and behind the car
    const int reproj_tight = env_int("B3NATIVE_SIXTY_REPROJ_TIGHT", 0);
    const float reproj_tight_pad = [] { const char* e = std::getenv("B3NATIVE_SIXTY_REPROJ_TIGHT_PAD"); return e && *e ? float(std::atof(e)) : 0.15f; }();
    std::uint64_t rp_tight_n = 0;   // cars given their own box
    if (reproj_on && reproj_tight > 0)
        std::printf("[b3live] PLAY-2 reprojection car box (B3NATIVE_SIXTY_REPROJ_TIGHT %d): each car's own box (the shadow box + %.2f m, bottom "
                    "5 cm above the ground), the main pose\n", reproj_tight, double(reproj_tight_pad));
    struct ReprojLive { std::size_t tick = ~std::size_t{0}; int prev = 0; std::uint64_t n[3] = {}, list_ns[3] = {}, cmd_ns[3] = {}; } rpl;
    // B3NATIVE_SIXTY_REPROJ_PACE; 0: WP-R's own rule: the pair's display times.
    //   tick frame:        x_T = max(x_last, min(clock x, newest - 0.5))
    //   reprojected frame: x_R = min(x_T + 0.5, newest)                       (half a tick after its tick frame)
    const bool reproj_pace = reproj_on && [] { const char* e = std::getenv("B3NATIVE_SIXTY_REPROJ_PACE"); return !(e && *e == '0'); }();
    // B3NATIVE_SIXTY_PACE, default 1 in the 60 mode with the reprojection off: the full-render 60 mode paced as WP-R2,
    // without the device's kept frame.
    const bool full_pace = present60 && !reproj_on && [] { const char* e = std::getenv("B3NATIVE_SIXTY_PACE"); return !(e && *e == '0'); }();
    const bool pace = reproj_pace || full_pace;
    if (present60 && !reproj_on)
        std::printf("[b3live] WP-SCHED pace (B3NATIVE_SIXTY_PACE %d): %s\n", full_pace ? 1 : 0,
                    full_pace ? "after each new tick L a frame at L - 0.5 (in-between) then one at L (tick frame)" : "off (the clock's x)");
    struct FullPace {   // WP-SCHED step 3's tallies (the full-render 60 mode)
        std::uint64_t frames = 0, alpha[4] = {}, steps[5] = {}, repeats = 0, between_repeats = 0, kinds[2] = {};
        double x_last = -1;
    } fpace;
    // B3NATIVE_SIXTY_ARM, default 1 in the 60 mode with the reprojection off: the next tick's HUD started when that
    // tick is in hand, not inside its tick frame.
    const bool sixty_arm = present60 && !reproj_on && [] { const char* e = std::getenv("B3NATIVE_SIXTY_ARM"); return e && *e && *e != '0'; }();
    // B3NATIVE_POPCORN_KICK_EARLY=1, default 0; view.h popcorn_kick_early: every frame drawn by the loop's draw_list
    static const bool pop_kick_early = [] {
        const char* e = std::getenv("B3NATIVE_POPCORN_KICK_EARLY");
        const bool v = e && *e && *e != '0';
        if (v) {
            std::printf("[b3live] RACE-LIMIT T0 item 2 B3NATIVE_POPCORN_KICK_EARLY 1: each frame's popcorn build started on its helper after "
                        "the frame's params, before the HUD arm and the list\n");
            std::fflush(stdout);
        }
        return v;
    }();
    // B3NATIVE_STATIC_LATE_JOIN=1, default 0: a tick frame's static part (track units, sky, backdrops, water: view.h
    // static_part) started on the tick-prep worker right after the frame's params
    static const bool static_late_join = [] {
        const char* e = std::getenv("B3NATIVE_STATIC_LATE_JOIN");
        const bool v = e && *e && *e != '0';
        if (v) {
            std::printf("[b3live] RACE-STAB F4 B3NATIVE_STATIC_LATE_JOIN 1: each tick frame's static part started on the tick-prep worker "
                        "after the frame's params (before the popcorn kick, the HUD arm and draw_list), joined at the sort as before\n");
            std::fflush(stdout);
        }
        return v;
    }();
    struct {
        std::uint64_t tries = 0, armed = 0, refused = 0, taken = 0;
        void line(bool at_exit) const {
            std::printf("[b3live] RACE-STAB F4 static late join (B3NATIVE_STATIC_LATE_JOIN 1)%s: %llu tick frames tried, %llu parts started "
                        "early, %llu refused (kept part / pending / no worker), %llu taken by their draw_list (the rest dropped and built there)\n",
                        at_exit ? " at exit" : "", (unsigned long long)tries, (unsigned long long)armed, (unsigned long long)refused,
                        (unsigned long long)taken);
            std::fflush(stdout);
        }
    } slj;
    // L60 WP-1 (1) (B3NATIVE_STATIC_ARM=1, default 0; not with SIXTY_ARM, which arms the same part with its whole
    // frame)
    const bool static_ahead = present60 && !reproj_on && !sixty_arm && [] { const char* e = std::getenv("B3NATIVE_STATIC_ARM"); return e && *e == '1'; }();
    const bool sixty_hud_arm = present60 && !reproj_on && [] {
        const char* e = std::getenv("B3NATIVE_SIXTY_HUD_ARM");
        if (!(e && *e)) e = std::getenv("B3NATIVE_SIXTY_ARM");
        return !(e && *e == '0');
    }();
    // view.h hud_ahead_upload; B3NATIVE_HUD_UPLOAD_AHEAD, default 1: the in-between frame, after its draw_frame,
    // uploads the next tick's HUD build when it is done, so the tick frame does not
    const bool hud_up_ahead = present60 && !reproj_on && ls.view.hud_upload_ahead;
    // B3NATIVE_SIXTY_REPLAY=1, with WP-SCHED's paced full frames; default 0; NOT exact: a switchable picture option
    const bool replay_on = replay_env && full_pace;
    const int replay_diff = env_int("B3NATIVE_SIXTY_REPLAY_DIFF", 0);
    float replay_cut[2] = {10.0f, 8.0f};
    if (const char* e = std::getenv("B3NATIVE_SIXTY_REPLAY_CUT"); e && *e) std::sscanf(e, "%f,%f", &replay_cut[0], &replay_cut[1]);
    struct ReplayVehicle { std::uint32_t id = 0, data = 0; Mat34 body; };
    struct ReplayState {
        bool tick_ok = false;   // the last tick frame's vehicles and camera (`tick`)
        std::size_t tick = 0;
        std::vector<ReplayVehicle> vehicles;
        Camera cam;
        std::vector<b3gfx::FrameParams::Replay::Car> cars;   // this frame's (FrameParams::replay.cars)
        float prev_vp[16] = {};   // the last drawn race frame's view_proj (frame `prev_frame`)
        int prev_frame = -10;
        std::uint64_t n[3] = {}, loop_ns[3] = {}, cmd_ns[3] = {}, replayed = 0, moved = 0, no_tick = 0, no_record = 0, cut = 0;
        std::uint64_t diffs = 0, diff_px = 0, diff_big = 0, diff_all = 0, diff_bad = 0;
        int diff_max = 0;
        // The frame's render-thread time to draw_frame in three parts by kind (the loop's top to the list's decision;
        // the list: replay_try, the HUD arm, draw_list; the list's end to draw_frame: HUD, overlays, tail)
        std::uint64_t t_pre = 0, t_post = 0, part_ns[3][3] = {}, rec_n = 0, rec_skip = 0;
    } rps;
    // B3NATIVE_SIXTY_REPLAY_RECORD=all: every tick frame recorded (the earlier rule).
    const bool replay_rec_all = [] { const char* e = std::getenv("B3NATIVE_SIXTY_REPLAY_RECORD"); return e && std::strcmp(e, "all") == 0; }();
    ls.view.replay_tag = replay_on;
    if (replay_env)
        std::printf("[b3live] WP-R1 replay (B3NATIVE_SIXTY_REPLAY 1): %s\n",
                    replay_on ? "in-between frames of a recorded tick frame: the effects made at their time, the 3D world drawn again at their pose"
                              : "off: it needs the 60 mode's paced full frames (B3NATIVE_SIXTY_REPROJ unset or 0, B3NATIVE_SIXTY_PACE not 0)");
    // the camera half a tick on (the last half tick's motion again, the same projection): vp x inverse(prev) x vp
    auto replay_predict = [](const float vp[16], const float prev[16], float out[16]) -> bool {
        const float* m = prev;
        float inv[16];
        inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
        inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
        inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
        inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
        inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
        inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
        inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
        inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
        inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
        inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
        inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
        inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
        inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
        inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
        inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
        inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
        const double det = double(m[0]) * inv[0] + double(m[1]) * inv[4] + double(m[2]) * inv[8] + double(m[3]) * inv[12];
        if (!(std::fabs(det) > 1e-30)) return false;
        for (float& v : inv) v = float(double(v) / det);
        float t[16];
        b3gfx::mat4_mul(vp, inv, t);
        b3gfx::mat4_mul(t, vp, out);
        for (int k = 0; k < 16; ++k)
            if (!std::isfinite(out[k])) return false;
        return true;
    };
    // an in-between frame of the recorded tick: no camera cut since its tick frame, the vehicles' motion since then
    auto replay_try = [&](const Frame& f, b3gfx::FrameParams& fp) -> bool {
        if (!rps.tick_ok || rps.tick != f.tick) {
            ++rps.no_tick;
            return false;
        }
        if (!dev->replay_ready(f.tick)) {
            ++rps.no_record;
            return false;
        }
        const float* a = rps.cam.m.r[2];
        const float* b = f.cam.m.r[2];
        const float la = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]), lb = std::sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
        const float c = la > 0 && lb > 0 ? (a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) / (la * lb) : -1.0f;
        float d2 = 0;
        for (int k = 0; k < 3; ++k) d2 += (rps.cam.m.r[3][k] - f.cam.m.r[3][k]) * (rps.cam.m.r[3][k] - f.cam.m.r[3][k]);
        if (!f.cam.valid || c < std::cos(replay_cut[0] * 3.14159265f / 180.0f) || d2 > replay_cut[1] * replay_cut[1]) {
            ++rps.cut;
            return false;
        }
        rps.cars.assign(rps.vehicles.size(), b3gfx::FrameParams::Replay::Car{});
        for (std::size_t k = 0; k < rps.vehicles.size(); ++k) {
            const ReplayVehicle& t = rps.vehicles[k];
            const Vehicle* v = k < f.vehicles.size() && f.vehicles[k].id == t.id && f.vehicles[k].data == t.data ? &f.vehicles[k] : nullptr;
            for (std::size_t j = 0; !v && j < f.vehicles.size(); ++j)
                if (f.vehicles[j].id == t.id && f.vehicles[j].data == t.data) v = &f.vehicles[j];
            if (!v) continue;
            b3gfx::FrameParams::Replay::Car& rc = rps.cars[k];
            to_colmajor(mul(inverse_affine(t.body), v->body), rc.delta);   // a part then: (x inverse(body then)) x body now
            for (int j = 0; j < 3; ++j) rc.pos[j] = v->main.r[3][j];
            rc.valid = true;
            ++rps.moved;
        }
        fp.replay.kind = 2;
        fp.replay.tick = f.tick;
        fp.replay.cars = rps.cars.data();
        fp.replay.ncars = int(rps.cars.size());
        ++rps.replayed;
        return true;
    };
    // pixels whose colour differs, and by more than 8 levels
    auto replay_diff_check = [&](const Frame& f, const b3gfx::FrameParams& fp, const std::vector<b3gfx::DrawItem>& fx) {
        std::vector<b3gfx::DrawItem> full;
        b3gfx::FrameParams f0 = fp;
        f0.replay = b3gfx::FrameParams::Replay{};
        ls.view.cull_view_proj = kTrackCull ? fp.view_proj : nullptr;
        ls.view.static_reuse = true;
        ls.view.draw_list(*dev, f, ls.feed.models().heads, game_cull, fp.eye, full);
        ls.view.static_reuse = false;
        ls.view.cull_view_proj = nullptr;
        std::vector<std::uint8_t> s0, s1;
        const int dw = 960, dh = 544;
        const bool ok = dev->draw_offscreen(dw, dh, f0, full, s0) && dev->draw_offscreen(dw, dh, fp, fx, s1) && s0.size() == s1.size() &&
                        s0.size() == std::size_t(dw) * dh * 4;
        std::uint64_t px = 0, big = 0;
        int mx = 0;
        for (std::size_t i = 0; ok && i < s0.size(); i += 4) {
            int d = 0;
            for (int k = 0; k < 3; ++k) d = std::max(d, std::abs(int(s0[i + std::size_t(k)]) - int(s1[i + std::size_t(k)])));
            px += d > 0;
            big += d > 8;
            mx = std::max(mx, d);
        }
        ++rps.diffs;
        if (!ok) ++rps.diff_bad;
        rps.diff_px += px;
        rps.diff_big += big;
        rps.diff_all += std::uint64_t(dw) * dh;
        rps.diff_max = std::max(rps.diff_max, mx);
        std::printf("[b3live] WP-R1 replay diff (B3NATIVE_SIXTY_REPLAY_DIFF %d) frame %d tick %zu alpha %.3f: %s %llu of %d pixels differ "
                    "(%llu by more than 8 levels, max %d; %zu items in the whole list, %zu effects); %llu checks: %.0f pixels a check (%.0f by "
                    "more than 8), max %d, %llu not drawn\n",
                    replay_diff, frames, f.tick, double(f.alpha), ok ? "" : "NOT DRAWN:", (unsigned long long)px, dw * dh, (unsigned long long)big,
                    mx, full.size(), fx.size(), (unsigned long long)rps.diffs, double(rps.diff_px) / double(rps.diffs),
                    double(rps.diff_big) / double(rps.diffs), rps.diff_max, (unsigned long long)rps.diff_bad);
        std::fflush(stdout);
    };
    // B3NATIVE_SIXTY_REPROJ_DIFF=<n>, default 0; a picture check, not a timing item: every n-th reprojected in-between
    // frame, right after its draw_frame
    const int reproj_diff = reproj_on ? env_int("B3NATIVE_SIXTY_REPROJ_DIFF", 0) : 0;
    const char* const reproj_diff_raw = std::getenv("B3NATIVE_SIXTY_REPROJ_DIFF_RAW");
    struct ReprojDiff { std::uint64_t seen = 0, checks = 0, bad = 0, px = 0, big = 0, huge = 0, all = 0, car_px = 0, car_big = 0, car_all = 0; int mx = 0; } rdd;
    auto reproj_diff_check = [&](const Frame& f, const b3gfx::FrameParams& fp) {
        std::vector<std::uint8_t> warp, whole;
        const std::vector<b3gfx::DrawItem> none;
        int dw = 0, dh = 0;
        bool ok = dev->draw_offscreen(960, 544, fp, none, warp);
        if (ok && warp.size() == std::size_t(960) * 544 * 4) { dw = 960; dh = 544; }
        else if (ok && warp.size() == std::size_t(720) * 408 * 4) { dw = 720; dh = 408; }
        else ok = false;
        if (ok) {
            std::vector<b3gfx::DrawItem> full;
            b3gfx::FrameParams f0 = fp;
            f0.reproj = b3gfx::FrameParams::Reproj{};
            ls.view.cull_view_proj = kTrackCull ? fp.view_proj : nullptr;
            ls.view.static_reuse = true;
            ls.view.draw_list(*dev, f, ls.feed.models().heads, game_cull, fp.eye, full);
            ls.view.static_reuse = false;
            ls.view.cull_view_proj = nullptr;
            ok = dev->draw_offscreen(dw, dh, f0, full, whole) && whole.size() == warp.size();
        }
        ++rdd.checks;
        if (!ok) {
            ++rdd.bad;
            std::printf("[b3live] PLAY-2 reproj diff (B3NATIVE_SIXTY_REPROJ_DIFF %d) frame %d: NOT DRAWN (no kept tick frame or no offscreen target)\n",
                        reproj_diff, frames);
            return;
        }
        std::uint64_t px = 0, big = 0, huge = 0, cpx = 0, cbig = 0, call = 0;
        int mx = 0;
        const int cx0 = dw * 3 / 10, cx1 = dw * 7 / 10, cy0 = dh / 2;
        for (int y = 0; y < dh; ++y)
            for (int x = 0; x < dw; ++x) {
                const std::size_t i = (std::size_t(y) * dw + x) * 4;
                int d = 0;
                for (int k = 0; k < 3; ++k) d = std::max(d, std::abs(int(warp[i + std::size_t(k)]) - int(whole[i + std::size_t(k)])));
                const bool car = x >= cx0 && x < cx1 && y >= cy0;
                px += d > 0;
                big += d > 8;
                huge += d > 32;
                mx = std::max(mx, d);
                if (car) { ++call; cpx += d > 0; cbig += d > 8; }
            }
        const std::uint64_t all = std::uint64_t(dw) * dh;
        rdd.px += px; rdd.big += big; rdd.huge += huge; rdd.all += all; rdd.car_px += cpx; rdd.car_big += cbig; rdd.car_all += call;
        rdd.mx = std::max(rdd.mx, mx);
        if (reproj_diff_raw && *reproj_diff_raw && rdd.checks <= 2) {
            for (int s = 0; s < 2; ++s) {
                char path[512];
                std::snprintf(path, sizeof path, "%s_%d_%s_%dx%d.raw", reproj_diff_raw, frames, s ? "full" : "warp", dw, dh);
                if (std::FILE* rf = std::fopen(path, "wb")) {
                    std::fwrite((s ? whole : warp).data(), 1, warp.size(), rf);
                    std::fclose(rf);
                }
            }
        }
        const double n = double(rdd.checks - rdd.bad);
        std::printf("[b3live] PLAY-2 reproj diff (B3NATIVE_SIXTY_REPROJ_DIFF %d) frame %d tick %zu alpha %.3f, %dx%d: warp vs whole %llu of %llu pixels "
                    "differ (%llu by more than 8 levels, %llu by more than 32, max %d); the car's part %llu of %llu (%llu by more than 8); %llu checks: "
                    "%.2f%% differ (%.2f%% by more than 8, %.2f%% by more than 32), the car's part %.2f%% (%.2f%%), max %d, %llu not drawn\n",
                    reproj_diff, frames, f.tick, double(f.alpha), dw, dh, (unsigned long long)px, (unsigned long long)all, (unsigned long long)big,
                    (unsigned long long)huge, mx, (unsigned long long)cpx, (unsigned long long)call, (unsigned long long)cbig,
                    (unsigned long long)rdd.checks, n > 0 ? 100.0 * double(rdd.px) / double(rdd.all) : 0.0,
                    n > 0 ? 100.0 * double(rdd.big) / double(rdd.all) : 0.0, n > 0 ? 100.0 * double(rdd.huge) / double(rdd.all) : 0.0,
                    rdd.car_all ? 100.0 * double(rdd.car_px) / double(rdd.car_all) : 0.0,
                    rdd.car_all ? 100.0 * double(rdd.car_big) / double(rdd.car_all) : 0.0, rdd.mx, (unsigned long long)rdd.bad);
        std::fflush(stdout);
    };
    // the picture's lag behind the game, a line every 600 race frames: "[b3live] PLAY-2 lag ..."
    struct PlayLag { std::vector<float> age, ahead; std::uint64_t crashed = 0; } plag;
    // B3NATIVE_FIRSTUSE_LOG=1, default 0; log only: the LAP / CRASH attempt lines
    const bool firstuse_log = env_int("B3NATIVE_FIRSTUSE_LOG", 0) != 0;
    struct LapLog {
        bool in = false, crash = false;
        int lap = -1, away = 0;
        std::uint32_t vb0 = 0, vb = 0;
        std::uint64_t seg = 0, attempts = 0, n = 0, over33 = 0, t0 = 0, prev_done = 0, shown0 = 0, max_ns = 0;
        std::uint64_t dec0 = 0, dns0 = 0, mk0 = 0, mkns0 = 0, mksync0 = 0, grows0 = 0;
        std::vector<float> lag;
    } lapl;
    // PLAY-5 (flags (props in the map) flickering / missing their texture with DYNBUF on; B3NATIVE_FLICKER_LOG=1,
    // default 0; a measurement)
    struct Flicker {
        bool on = [] { const char* e = std::getenv("B3NATIVE_FLICKER_LOG"); return e && *e && *e != '0'; }();
        struct V { std::uint32_t tex, state; };
        std::unordered_map<std::uint64_t, V> f[3];   // [0] two frames back, [1] the frame before, [2] this frame
        std::unordered_map<std::uint64_t, std::uint32_t> pops, flips;
        std::unordered_map<std::uint64_t, std::string> what;
        std::uint64_t frames = 0, npop = 0, nflip = 0, notex = 0;
        static std::uint64_t key(const b3gfx::DrawItem& d) {
            std::uint64_t h = 1469598103934665603ull;
            auto mix = [&h](std::uint64_t v) { h ^= v; h *= 1099511628211ull; };
            mix(d.vertices); mix(d.indices); mix(d.first_index); mix(d.index_count);
            for (int k = 12; k < 15; ++k) mix(std::uint64_t(std::int64_t(std::lround(double(d.model[k]) * 100.0))));
            return h;
        }
        void frame(const b3gfx::DrawItem* a, std::size_t na, const b3gfx::DrawItem* b, std::size_t nb, int frame_no) {
            (void)frame_no;
            f[0].swap(f[1]);
            f[1].swap(f[2]);
            f[2].clear();
            auto take = [&](const b3gfx::DrawItem* v, std::size_t n) {
                for (std::size_t i = 0; i < n; ++i) {
                    const b3gfx::DrawItem& d = v[i];
                    if (d.overlay || d.vertices == b3gfx::kNone) continue;
                    if (d.textured && d.texture == b3gfx::kNone) ++notex;
                    const std::uint64_t k = key(d);
                    f[2][k] = V{std::uint32_t(d.texture), std::uint32_t(d.gs_test) ^ (std::uint32_t(d.blend) << 28)};
                    if (what.size() < 4096 && !what.count(k)) {
                        char t[96];
                        std::snprintf(t, sizeof t, "vb %u ib %u first %u count %u tex %u at (%.0f %.0f %.0f)", unsigned(d.vertices), unsigned(d.indices),
                                      d.first_index, d.index_count, unsigned(d.texture), double(d.model[12]), double(d.model[13]), double(d.model[14]));
                        what[k] = t;
                    }
                }
            };
            take(a, na);
            take(b, nb);
            ++frames;
            if (frames >= 3) {
                for (const auto& kv : f[0]) {
                    const auto it2 = f[2].find(kv.first);
                    if (it2 == f[2].end()) continue;
                    const auto it1 = f[1].find(kv.first);
                    if (it1 == f[1].end()) { ++npop; ++pops[kv.first]; continue; }
                    if (it1->second.tex != kv.second.tex && it2->second.tex == kv.second.tex) { ++nflip; ++flips[kv.first]; }
                }
            }
            if (frames % 300 == 0) line();
        }
        void line() {
            auto top = [this](const std::unordered_map<std::uint64_t, std::uint32_t>& m) {
                std::vector<std::pair<std::uint32_t, std::uint64_t>> v;
                for (const auto& kv : m) v.push_back({kv.second, kv.first});
                std::sort(v.rbegin(), v.rend());
                std::string t;
                for (std::size_t i = 0; i < v.size() && i < 4; ++i) {
                    const auto w = what.find(v[i].second);
                    t += " [" + (w == what.end() ? std::string("?") : w->second) + " x" + std::to_string(v[i].first) + "]";
                }
                return t;
            };
            std::printf("[b3live] PLAY-5 list flicker (B3NATIVE_FLICKER_LOG): %llu frames, %llu pops (in %zu draws), %llu texture flips (in %zu draws), "
                        "%.1f textured draws without a texture a frame; most popped:%s; most flipped:%s\n", (unsigned long long)frames,
                        (unsigned long long)npop, pops.size(), (unsigned long long)nflip, flips.size(), double(notex) / 300.0, top(pops).c_str(),
                        top(flips).c_str());
            std::fflush(stdout);
            npop = nflip = notex = 0;
            pops.clear();
            flips.clear();
            if (what.size() > 3000) what.clear();
        }
    } flick;
    struct ArmStats { std::uint64_t skipped = 0, started = 0, armed = 0, adopted0 = 0, jobs0 = 0, wait0 = 0, waitahead0 = 0; } arm;
    // the same switch; view.h static_arm / popcorn_arm: paced, the in-between frame drawn when tick L arrives (plan 1,
    // x1 = L - 0.5) makes the next frame's Frame
    struct Ahead {
        int state = 0;      // 0 none, 1 armed by this pass's in-between frame, 2 kept for this pass's frame
        double x = 0;
        std::size_t first = 0, last = 0;
        std::uint64_t seg = 0;
        std::uint64_t armed = 0, taken = 0, dropped_drain = 0, dropped_frame = 0, refused = 0;
    } ahead;
    Frame fslots[2];     // the race frame's two slots (the next frame made ahead in the other one)
    int fslot = 0;
    struct StaticAhead {   // L60 WP-1 (1) (static_ahead)
        Frame f;           // the next tick frame's Frame the armed part reads (kept until taken or dropped)
        float vp[16] = {}, eye[3] = {};
        std::uint64_t settings0 = 0;
        int loads0 = 0;
        std::string route0;
        std::uint64_t tries = 0, made = 0, no_frame = 0, same_tick = 0, dropped_pass = 0, arm_ns = 0, waits = 0, wait_ns = 0, wait_max = 0;
    } sta;
    // B3NATIVE_REPROJ_HUD_ADOPT, default 1 with the reprojection: paced, the reprojected frame shows x = the newest
    // tick (its own HUD frame: floor(x)), not its tick frame's
    const bool reproj_hud_adopt = reproj_on && [] { const char* e = std::getenv("B3NATIVE_REPROJ_HUD_ADOPT"); return !(e && *e == '0'); }();
    struct ReprojHud { std::uint64_t frames = 0, adopted = 0, built = 0, ns = 0, light = 0, light_ns = 0, full = 0, full_ns = 0, checked = 0, bad = 0; } rph;
    // B3NATIVE_REPROJ_LIGHT, default 1 with the pacing: see ls.frame's call
    const bool reproj_light = reproj_pace && [] { const char* e = std::getenv("B3NATIVE_REPROJ_LIGHT"); return !(e && *e == '0'); }();
    const int reproj_light_check = [] { const char* e = std::getenv("B3NATIVE_REPROJ_LIGHT_CHECK"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    struct ReprojPace {
        double x_last = -1, x_t = -1;
        int plan = 0;                              // this frame's kind as paced (0: not paced)
        int prev = 0;                              // the last race frame's plan (full_pace)
        std::uint64_t wait_from = 0, waits = 0, wait_ns = 0, cap = 0, dup = 0;
        std::uint64_t step_n[3] = {}, step_bin[3][5] = {};   // steps of x by kind: < 0.05, < 0.35, < 0.65, < 0.9, more
        double step_sum[3] = {};
    } rpp;
    // hybrid.h: with the pipe and WP-R2's paced reprojection, the in-between frames whole while the display takes them
    // at one VBlank each, reprojected only while whole ones miss
    const bool hybrid_on = render_pipe && reproj_on && reproj_pace && !replay_on && b3replay::HybridCtl::wanted();
    b3replay::HybridCtl hyb;
    if (render_pipe && reproj_on)
        std::printf("[b3live] RES-P hybrid (B3NATIVE_SIXTY_HYBRID): %s\n", hybrid_on ? "on: the pipe with the paced reprojection, in-between frames whole "
                    "unless they miss their VBlanks" : "off (the pipe idles while the reprojection runs)");
    if (reproj_on)
        std::printf("[b3live] WP-R2 pace (B3NATIVE_SIXTY_REPROJ_PACE %d): %s\n", reproj_pace ? 1 : 0,
                    reproj_pace ? "a tick frame then one reprojected frame half a tick later" : "off (WP-R's rule: a tick's later frames reprojected at the clock's x)");
    if (reproj_on)
        std::printf("[b3live] WP-R (B3NATIVE_SIXTY_REPROJ=1): in-between frames reprojected from their tick frame on the GPU (car box %.2f, %.2f..%.2f, "
                    "%.2f of the radius)\n",
                    double(reproj_box[0]), double(reproj_box[1]), double(reproj_box[2]), double(reproj_box[3]));
    // pace1.h: each paced race frame's display VBlank, its x from that VBlank, the race's 60 / 30 lock, the front end's
    // steady cadence, the pacing line (B3NATIVE_PACE1, _LOCK, _VBLANK_X, _FE, _LOG)
    Pace1 p1;
    p1.start(*dev, present60, pace);
    // B3NATIVE_FE_HOLD=<n> (default 0: off; 2 for the menus' 30 Hz) -- while the window shows the front end (menus,
    // movies, loading screens, results) every frame stays on the screen at least n VBlanks
    const int fe_hold = std::clamp(env_int("B3NATIVE_FE_HOLD", 0), 0, 4);
    int fe_hold_set = 0;
    // CRASH30 (a 30 fps limit for Crash Mode; the pile-up's 60-mode frames came at 1-5 VBlanks: avg 41, 1 % low 14)
    const int crash30 = std::clamp(env_int("B3NATIVE_CRASH30", 0), 0, 2);
    bool crash30_on = false;   // the last drawn race frame was in the mode (applies to the next frame)
    std::uint64_t crash30_switches = 0, crash30_frames = 0;
    bool crash30_c30 = false;   // CRASH30's own condition (its line)
    // framerate.h: the FRAME RATE setting -- CRASH30's hold for every race view at 30, 60 (Auto)'s drop to it while the
    // display cannot hold 60; crash30_on is then the combined state
    b3replay::FrameRateCtl frc;
    frc.start_line();
    bool cad45_set = false;   // FRAME RATE 45's cadence as last given to the device
    std::uint64_t fe_hold_switches = 0;
    FeAdopt fe_adopt;
    // every drawn pass's time split into the PC SETTINGS page's step (PcPage::frame), its build (ui + host_ui_list),
    // draw_frame and the rest
    struct PassClock {
        std::uint64_t t0 = 0, page_ns = 0, ui_ns = 0;
        std::uint64_t n = 0, slow = 0, sum[4] = {}, max[4] = {};
        View* v = nullptr;
        std::uint64_t wait0 = 0, rt0 = 0, ap0 = 0, fe_n = 0, fe_late = 0, fe_late_logged = 0;
        std::uint64_t last_own_ns = 0;   // framerate.h B3NATIVE_FRAMERATE_LOAD: the last pass without draw_frame
        void begin(std::uint64_t now, View& view) {
            t0 = now;
            page_ns = ui_ns = 0;
            v = &view;
            wait0 = view.prep_stats.wait_ahead_ns + view.prep_stats.wait_hud_ns;
            rt0 = view.fe_stats.rt_ns;
            ap0 = view.fe_stats.apply_ns;
            view.pass_car_ns = view.pass_car_n = view.pass_bake_ns = 0;
        }
        void end(std::uint64_t df0, std::uint64_t now, bool page, bool race, bool fe, std::size_t items, std::size_t tick) {
            if (!t0) return;
            const std::uint64_t all = now - t0, df = now - df0;
            const std::uint64_t rest = all > page_ns + ui_ns + df ? all - page_ns - ui_ns - df : 0;
            last_own_ns = all > df ? all - df : 0;
            if (b3live::longframe_on()) {   // the totals the device's LONG-1 line reads over a long frame's window
                auto& c = b3live::g_loop_clock;
                c.passes.fetch_add(1, std::memory_order_relaxed);
                c.own_ns.fetch_add(all > df ? all - df : 0, std::memory_order_relaxed);
                c.df_ns.fetch_add(df, std::memory_order_relaxed);
                if (v) {
                    const std::uint64_t w1 = v->prep_stats.wait_ahead_ns + v->prep_stats.wait_hud_ns;
                    c.prep_ns.fetch_add(w1 > wait0 ? w1 - wait0 : 0, std::memory_order_relaxed);
                    c.car_ns.fetch_add(v->pass_car_ns, std::memory_order_relaxed);
                }
            }
            if (v && fe && !page) {
                ++fe_n;
                if (all > 45000000ull) {
                    ++fe_late;
                    if (++fe_late_logged <= 300) {
                        const double wait = double(v->prep_stats.wait_ahead_ns + v->prep_stats.wait_hud_ns - wait0) * 1e-6;
                        std::printf("[b3live] PLAY-3 late front-end pass: %.1f ms (tick %zu): waited for the worker's 2D %.1f, 2D built here %.1f, "
                                    "texture jobs %.1f, car models %llu %.1f, showroom env bake %.1f, draw_frame %.1f, the rest %.1f ms\n",
                                    double(all) * 1e-6, tick, wait, double(v->fe_stats.rt_ns - rt0) * 1e-6, double(v->fe_stats.apply_ns - ap0) * 1e-6,
                                    (unsigned long long)v->pass_car_n, double(v->pass_car_ns) * 1e-6, double(v->pass_bake_ns) * 1e-6,
                                    double(df) * 1e-6, double(rest) * 1e-6);
                        std::fflush(stdout);
                    }
                }
                if (fe_n % 1800 == 0) {
                    std::printf("[b3live] PLAY-3 front-end passes: %llu, %llu over 45 ms\n", (unsigned long long)fe_n, (unsigned long long)fe_late);
                    std::fflush(stdout);
                }
            }
            if (all > 200000000ull && ++slow <= 200)
                std::printf("[b3live] PLAY-3 slow pass: %.0f ms (%s%s, tick %zu, %zu items): page step %.1f, page build %.1f, draw_frame %.1f, "
                            "the rest %.1f ms\n", double(all) * 1e-6, page ? "PC SETTINGS open, " : "", race ? "race view" : fe ? "front end" : "no frame",
                            tick, items, double(page_ns) * 1e-6, double(ui_ns) * 1e-6, double(df) * 1e-6, double(rest) * 1e-6);
            if (page) {
                const std::uint64_t v[4] = {page_ns, ui_ns, df, rest};
                for (int k = 0; k < 4; ++k) { sum[k] += v[k]; max[k] = std::max(max[k], v[k]); }
                if (++n % 120 == 0) {
                    std::printf("[b3live] PLAY-3 PC SETTINGS passes: %llu (%s): ms a pass (max): page step %.1f (%.1f), page build %.1f (%.1f), "
                                "draw_frame %.1f (%.1f), the rest %.1f (%.1f)\n", (unsigned long long)n, race ? "race view" : "front end",
                                double(sum[0]) * 1e-6 / 120, double(max[0]) * 1e-6, double(sum[1]) * 1e-6 / 120, double(max[1]) * 1e-6,
                                double(sum[2]) * 1e-6 / 120, double(max[2]) * 1e-6, double(sum[3]) * 1e-6 / 120, double(max[3]) * 1e-6);
                    for (int k = 0; k < 4; ++k) sum[k] = max[k] = 0;
                }
            }
            if (all > 200000000ull && slow <= 200) std::fflush(stdout);
            t0 = 0;
        }
    } pass_clock;
    // the page turns the present limiter off (every pass draws: in a race whole frames back to back through the render
    // pipe's submitter and the particle helper on cores 2 / 3, where the audio worker runs).
    const int page_hz = std::clamp(env_int("B3NATIVE_PAGE_HZ", 0), 0, 120);
    std::uint64_t page_last = 0, page_paced = 0;
    if (page_hz > 0) std::printf("[b3live] PLAY-3 PC SETTINGS passes at most %d a second (B3NATIVE_PAGE_HZ)\n", page_hz);
    const bool room_ahead = [] { const char* e = std::getenv("B3NATIVE_ROOM_AHEAD"); return e && *e && *e != '0'; }();
    // B3NATIVE_PAGE_HIDE_FE=1, default 0: while PC SETTINGS covers the whole picture (PcPage::opaque: the full page,
    // its opening fade over, its opaque backdrop drawn last pass) the front end's own 2D under it is not built
    const bool page_hide_fe = [] { const char* e = std::getenv("B3NATIVE_PAGE_HIDE_FE"); return e && *e && *e != '0'; }();
    if (page_hide_fe) std::printf("[b3live] SET-30 F2 B3NATIVE_PAGE_HIDE_FE 1: the front end under an opaque PC SETTINGS page not built\n");
    bool fe_hidden_was = false;
    std::uint64_t fe_hidden_passes = 0, fe_hidden_runs = 0;
    ls.view.room_keep = room_ahead;
    // B3NATIVE_CARSET_SLICE=<ms> (default 0: off): the race's car set loaded in slices of about that many ms a pass
    // after its route's GPU half (view.h car_set_slice_ms), the loading screen drawn between
    ls.view.car_set_slice_ms = [] { const char* e = std::getenv("B3NATIVE_CARSET_SLICE"); return e && *e ? std::max(0.0, std::atof(e)) : 0.0; }();
    if (ls.view.car_set_slice_ms > 0)
        std::printf("[b3live] PLAY-3 car set slices (B3NATIVE_CARSET_SLICE): %.0f ms a pass\n", ls.view.car_set_slice_ms);
    if (fe_hold > 1 || fe_adopt.on || room_ahead)
        std::printf("[b3live] PLAY-3 front end: FE_HOLD %d (frames held >= %d VBlanks while no race is shown), FE_ADOPT %d, ROOM_AHEAD %d\n", fe_hold,
                    fe_hold, fe_adopt.on ? 1 : 0, room_ahead ? 1 : 0);
    bool p1_race = false;   // this pass's race frame planned by PACE-1
    std::uint64_t p1_commit = 0;
    auto reproj_fill = [&](const Frame& fr, b3gfx::FrameParams& p, int kind) {   // the frame's kind and its cars
        auto& r = p.reproj;
        r.kind = kind;
        r.ncars = 0;
        const Vehicle* pick[4] = {};
        float d2[4] = {};
        int n = 0;
        for (const Vehicle& v : fr.vehicles)
            if (v.id == kPlayerRaceCar && v.kind == VehicleKind::kRaceCar) { pick[n++] = &v; break; }
        const int first = n;
        for (const Vehicle& v : fr.vehicles) {
            if (first == 1 && &v == pick[0]) continue;
            const float dx = v.body.r[3][0] - p.eye[0], dy = v.body.r[3][1] - p.eye[1], dz = v.body.r[3][2] - p.eye[2];
            const float d = dx * dx + dy * dy + dz * dz;
            if (!(d < 80.0f * 80.0f)) continue;
            int at = n < 4 ? n : 4;
            while (at > first && d < d2[at - 1]) --at;   // insertion into the nearest ones (after the player's)
            if (at >= 4) continue;
            for (int k = std::min(n, 3); k > at; --k) { pick[k] = pick[k - 1]; d2[k] = d2[k - 1]; }
            pick[at] = &v;
            d2[at] = d;
            if (n < 4) ++n;
        }
        for (int i = 0; i < n; ++i) {
            const Vehicle& v = *pick[i];
            auto& c = r.cars[i];
            c.id = v.id;
            std::memcpy(c.body, v.body.r, sizeof c.body);
            const float rad = v.radius > 0.5f ? v.radius : 2.5f;
            const float b[6] = {-reproj_box[0] * rad, reproj_box[1] * rad, -reproj_box[3] * rad, reproj_box[0] * rad, reproj_box[2] * rad, reproj_box[3] * rad};
            std::memcpy(c.box, b, sizeof b);
            const Vehicle::Shadow& s = v.shadow;
            if (reproj_tight > 0 && s.sup[0] > s.inf[0] && s.sup[1] > s.inf[1] && s.sup[2] > s.inf[2]) {   // the car's own box
                std::memcpy(c.body, v.main.r, sizeof c.body);   // (the shadow box is in EssentialParams space: main)
                const float t[6] = {s.inf[0] - reproj_tight_pad, s.inf[1], s.inf[2] - reproj_tight_pad, s.sup[0] + reproj_tight_pad,
                                    s.sup[1] + reproj_tight_pad, s.sup[2] + reproj_tight_pad};
                std::memcpy(c.box, t, sizeof t);
                c.box[1] = s.dist > 0.05f && s.dist < 1.5f ? 0.05f - s.dist : s.inf[1] + 0.05f;   // above the ground under the car
                ++rp_tight_n;
            }
        }
        r.ncars = n;
    };
    // the frames of the 60 mode, tick (static list built) and in-between (reused), their draw-list CPU
    struct SixtyStats { std::uint64_t frames[2] = {}, list_ns[2] = {}, cmd_ns[2] = {}; } sixty;
    // B3NATIVE_TICK60_STAGES=1, default 0: the two kinds' frames by stage (top to the swapchain, to the list, the HUD
    // arm, draw_list, after the list to draw_frame, draw_frame), with the 60 mode line
    const bool t60_stages = [] { const char* e = std::getenv("B3NATIVE_TICK60_STAGES"); return e && *e == '1'; }();
    struct T60Stages { std::uint64_t n[2] = {}, sw[2] = {}, pre[2] = {}, arm[2] = {}, dl[2] = {}, post[2] = {}, draw[2] = {}; } t60s;
    // view.h t60pt_on; B3NATIVE_TICK60_PERTICK=<file>|1, default off: one text row a race render pass (tick or
    // in-between) with TICK-60's stages and the View's static join / HUD-ahead fields (view.h T60Pass), us
    struct T60PerTick {
        bool on = false, opened = false;
        std::string path;
        std::string buf;
        std::uint64_t rows = 0, seq = 0, awt_ns = 0;
        std::uint64_t fa_ns = 0;   // this pass's ls.frame (frame_at and the rest of the interpolation)
        int prev_kind = -1;   // the last recorded pass's kind (0 tick, 1 in-between)
        void flush() {
            if (!on || buf.empty()) return;
            FILE* fp = std::fopen(path.c_str(), opened ? "ab" : "wb");
            if (!fp) {
                std::printf("[b3live] DT-SJ per-pass records (B3NATIVE_TICK60_PERTICK): %s not writable: off\n", path.c_str());
                std::fflush(stdout);
                on = false;
                buf.clear();
                return;
            }
            if (!opened)
                std::fputs("# DT-SJ t60pt v2: us; kind 0 tick after an in-between pass, 1 in-between, 2 tick after a tick; flags view.h kPt*; "
                           "DT-CUT M2: draw_list's parts dhd..daf (head props cars effects crash popcorn coronas sparks static-join after), dlc "
                           "its CPU, fa ls.frame (frame_at), ovl the loop tail's overlays\n"
                           "tick vb seq kind flags pass sw pre arm dl post draw awt join wait emit ecpu steal queue run rcpu own spec claim "
                           "pullw pullc stc0 stc1 spc0 spc1 dhd dpr cars fx dcr dpp cor dsp dsj daf dlc fa ovl\n", fp);
            std::fwrite(buf.data(), 1, buf.size(), fp);
            std::fclose(fp);
            opened = true;
            buf.clear();
        }
    } t60pt;
    if (ls.view.t60pt_on) {
        const char* e = std::getenv("B3NATIVE_TICK60_PERTICK");
        t60pt.on = true;
        t60pt.path = e && std::strcmp(e, "1") != 0 ? e : "ux0:data/burnout3/logs/t60pt.txt";
        t60pt.buf.reserve(1200 * 120);
        std::printf("[b3live] DT-SJ per-pass records (B3NATIVE_TICK60_PERTICK): a row a race render pass into %s (every 1200 and at the end)\n",
                    t60pt.path.c_str());
        std::fflush(stdout);
    }
    // view.h static_arm_idle; with B3NATIVE_STATIC_ARM 1: the in-between pass's hand-off idle runs the armed part
    struct {
        std::uint64_t tried = 0, runs = 0, not_queued = 0, no_wait = 0, gated = 0, n_run = 0, draw_run = 0, n_other = 0, draw_other = 0;
        void line(int mode, double min_ms, bool at_exit) const {
            std::printf("[b3live] DT-SJ R2 static arm idle (B3NATIVE_STATIC_ARM_IDLE %d, _MS %.1f)%s: %llu in-between passes with an armed part, %llu "
                        "run here before the hand-off, %llu not run (started / done / chunked), %llu the hand-off would not wait, %llu the record ends "
                        "too soon; draw_frame %.2f ms on those passes, %.2f ms on the other in-between passes\n", mode, min_ms, at_exit ? " at exit" : "",
                        (unsigned long long)tried, (unsigned long long)runs, (unsigned long long)not_queued, (unsigned long long)no_wait,
                        (unsigned long long)gated, n_run ? double(draw_run) / double(n_run) / 1e6 : 0.0,
                        n_other ? double(draw_other) / double(n_other) / 1e6 : 0.0);
            std::fflush(stdout);
        }
    } aidl;
    // b3live/longframe.h, B3VITA_LONGFRAME_SPLIT=1 with B3VITA_LONGFRAME > 0; default off: TICK-60's stage stamps taken
    // for the LONG-1 record too (t60_arm below)
    const bool lf_split = b3live::longframe_split_on();
    std::uint64_t t60_l0 = 0, t60_arm = 0, t60_dl = 0;
    // b3live/longflip.h, B3VITA_LONGFLIP > 0; default off: each drawn pass's stages into the long-flip line's ring
    const bool lfl_on = b3live::longflip_on();
    std::uint64_t lfl_list = 0;   // (this pass's list ns: the 60 mode's own stamp)
    // with B3VITA_LONGFRAME_SPLIT or B3VITA_LONGFLIP, no switch of its own: the drawn / front-end passes' sequence,
    // stamped on the LONG-1 split's per-pass records and the long-flip pass list
    std::uint64_t pass_seq = 0;
    std::uint64_t lf_tail0 = 0;   // the pass's loop-tail mark (kLpPostOverlays: from it to cpu_ns)
    std::FILE* present_log = nullptr;
    if (const char* e = std::getenv("B3NATIVE_PRESENT_LOG"); e && *e) present_log = std::fopen(e, "w");
    PresentCars present_cars;   // present_cars.h: B3NATIVE_PRESENT_CARS, default unset (off)
    MotionStats mstats;   // how evenly the shown game time moves (the run log's "race motion" line)
    // B3NATIVE_MOTION_DISPLAY=1, default 0; log only: the race motion per shown VBlank (motion_stats.h DisplayMotion)
    DisplayMotion m0;
    std::uint64_t m0_seq = 0, m0_report = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> m0_map;
    std::vector<b3gfx::Device::FlipInfo> m0_flips, m0_tee;
    if (m0.on) {
        p1.tee = &m0_tee;
        std::printf("[b3live] M0 race motion per shown VBlank (B3NATIVE_MOTION_DISPLAY 1): on (log only)\n");
    }
    // B3NATIVE_SCHED_JUMP=<J> ticks, default 0 = off; try 0.15: WP-SCHED's first frame of a pair moves at most 0.5 + J
    // ticks past the frame before
    const double sched_jump = [] {
        const char* e = std::getenv("B3NATIVE_SCHED_JUMP");
        return e && *e ? std::clamp(std::atof(e), 0.0, 2.0) : 0.0;
    }();
    // B3NATIVE_SCHED_GRIDX=1, default 0: WP-SCHED's first frame takes the schedule clock's x at a VBlank of the latch-
    // stamp grid (the newest tick's stamp + n VBlanks: 1 the nearest to now, 2 the next one at or after now)
    const int sched_gridx = [] {
        const char* e = std::getenv("B3NATIVE_SCHED_GRIDX");
        return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
    }();
    std::uint64_t sched_jump_cut = 0, sched_gridx_n = 0;
    double sched_jump_cut_sum = 0;
    // CMLAT (Crash Mode looked half speed and jumpy): F2's limit is 0.5 + J ticks a pair, which is the display time of
    // one VBlank at 30 ticks a second
    const bool sched_jump_time = [] { const char* e = std::getenv("B3NATIVE_SCHED_JUMP_TIME"); return !(e && *e == '0'); }();
    std::uint64_t sched_prev_ns = 0;   // the previous race frame's `now`
    // B3NATIVE_PAIR_TIME=1, default 0: the pair's second frame steps by the VBlanks since the first (see its use); line
    // at the end "[b3live] RACE-HITCH H2 pair time ..."
    const bool pair_time = [] { const char* e = std::getenv("B3NATIVE_PAIR_TIME"); return e && *e == '1'; }();
    std::uint64_t pair_time_frames = 0, pair_time_n = 0;
    double pair_time_extra = 0;
    if (pair_time) std::printf("[b3live] RACE-HITCH H2 (B3NATIVE_PAIR_TIME 1): WP-SCHED's second frames step half a tick per VBlank since the first\n");
    // B3NATIVE_SIXTY_PACE_SPANS=1, default 0: WP-SCHED's paced pairs stay on while the clock sees records of 2-4 units
    // (REALTIME k > 1 / CATCHUP frames: clock.h spans_now).
    const bool pace_spans = [] { const char* e = std::getenv("B3NATIVE_SIXTY_PACE_SPANS"); return e && *e == '1'; }();
    std::uint64_t pace_spans_frames = 0, pace_spans_wide = 0;   // paced race frames with spans on / with the newest span > 1
    if (pace_spans) std::printf("[b3live] RACER-TWITCH F5 (B3NATIVE_SIXTY_PACE_SPANS 1): WP-SCHED's pairs kept with records of 2-4 units (a pair step of half a unit)\n");
    if (sched_jump > 0 || sched_gridx)
        std::printf("[b3live] motion F2 / F3 (B3NATIVE_SCHED_JUMP %.3f, B3NATIVE_SCHED_GRIDX %d): WP-SCHED's first frames %s%s\n", sched_jump, sched_gridx,
                    sched_jump > 0 ? "limited to half a tick + J past the frame before; " : "",
                    sched_gridx == 1 ? "x at the nearest stamp-grid VBlank" : sched_gridx == 2 ? "x at the next stamp-grid VBlank" : "");
    if (b3perf::init_from_env()) {   // B3_PERF_LOG
        char inf[256];
        std::snprintf(inf, sizeof inf, "driver=%s msaa=%d present=%s frames_in_flight=%d gpu=\"%s\"", dev->driver_name(), dev->msaa(), dev->present_mode_name(),
                      dev->frames_in_flight(), gpu_desc.c_str());
        b3perf::set_info(inf);
    }
    struct PictureOff { ~PictureOff() { picture_live().store(false, std::memory_order_release); } } picture_off;   // the loop's end
    float refresh_hz = -1.0f;        // the window's display's refresh rate (0: unknown; -1: to be read)
    const bool event_wake = b3live::event_wake_on();   // FE-9 A4 (b3live/wake.h)
    std::uint64_t pace_next_ns = 0;  // the frame cap's next deadline
    // frames the device did not show (minimised / hidden window, or a device that stopped drawing)
    std::uint64_t no_frame_n = 0, no_frame_since = 0;
    bool no_frame_told = false;
    // B3NATIVE_LOOP_WAIT_MARK=1|2, default 0: no stamp, no line: the loop's waits before a drawn frame, split by place.
    // A frame here = the passes from one pass that went on to draw to the next.
    struct LoopWaitMark {
        int mode = 0;
        std::uint64_t from = 0;                       // the frame's start (the last pass that went on to draw)
        std::uint32_t passes = 0, n[3] = {};          // this frame's passes and waits (0 lim, 1 p1, 2 r2)
        std::uint64_t ns[3] = {};                     // this frame's wait time a place
        std::uint32_t wf = 0, lines = 0;              // the window's frames; per-frame lines so far
        std::uint64_t wwall = 0, wpass = 0, wn[3] = {}, wns[3] = {};
        void wait(int k, std::uint64_t d) { ++n[k]; ns[k] += d; }
        void frame(std::uint64_t now) {
            if (from && now > from) {
                const std::uint64_t wall = now - from, waits = ns[0] + ns[1] + ns[2];
                const std::uint64_t rest = wall > waits ? wall - waits : 0;
                if (mode == 2 && lines < 1200) {
                    ++lines;
                    std::printf("[b3live] A3 frame: wall %u us, passes %u, lim %u/%u us, p1 %u/%u us, r2 %u/%u us, rest %u us\n", unsigned(wall / 1000),
                                unsigned(passes), unsigned(n[0]), unsigned(ns[0] / 1000), unsigned(n[1]), unsigned(ns[1] / 1000), unsigned(n[2]),
                                unsigned(ns[2] / 1000), unsigned(rest / 1000));
                }
                ++wf;
                wwall += wall;
                wpass += passes;
                for (int k = 0; k < 3; ++k) {
                    wn[k] += n[k];
                    wns[k] += ns[k];
                }
                if (wf == 600) {
                    const double f = double(wf), ms = 1.0e6 * f;
                    const auto each = [](std::uint64_t t, std::uint64_t c) { return c ? double(t) / 1000.0 / double(c) : 0.0; };
                    const double wsum = double(wns[0] + wns[1] + wns[2]);
                    std::printf("[b3live] A3 loop waits (B3NATIVE_LOOP_WAIT_MARK, 600 frames, a frame): wall %.2f ms, passes %.2f; lim %.2f ms (%.2f waits, "
                                "%.0f us each), p1 %.2f ms (%.2f, %.0f us), r2 %.2f ms (%.2f, %.0f us); rest %.2f ms\n",
                                double(wwall) / ms, double(wpass) / f, double(wns[0]) / ms, double(wn[0]) / f, each(wns[0], wn[0]),
                                double(wns[1]) / ms, double(wn[1]) / f, each(wns[1], wn[1]), double(wns[2]) / ms, double(wn[2]) / f,
                                each(wns[2], wn[2]), (double(wwall) - wsum) / ms);
                    wf = 0;
                    wwall = wpass = 0;
                    for (int k = 0; k < 3; ++k) wn[k] = wns[k] = 0;
                }
            }
            from = now;
            passes = 0;
            for (int k = 0; k < 3; ++k) {
                n[k] = 0;
                ns[k] = 0;
            }
        }
    } lwm;
    if (const char* e = std::getenv("B3NATIVE_LOOP_WAIT_MARK"); e && (*e == '1' || *e == '2')) {
        lwm.mode = *e - '0';
        std::printf("[b3live] A3 loop wait marks on (B3NATIVE_LOOP_WAIT_MARK %d)\n", lwm.mode);
    }
    // vita_main.cpp sets both for B3VITA_SPLASH=2, unless set otherwise; off elsewhere:
    // - the boot hold (B3VITA_BOOT_HOLD=1): no frame presented until the shown tick is at or past the VBlank the game's
    // - the boot frame (B3VITA_BOOT_FRAME=1): the band's third drawn frame drawn once more offscreen
    struct BootHold { bool on = false, held = false; std::uint64_t t0 = 0, passes = 0, past_ns = 0; } boot_hold;
    struct BootFrame { bool on = false; int seen = 0; } boot_frame;
    boot_hold.on = [] { const char* e = std::getenv("B3VITA_BOOT_HOLD"); return e && *e == '1'; }();
    boot_frame.on = [] { const char* e = std::getenv("B3VITA_BOOT_FRAME"); return e && *e == '1'; }();
    if (boot_hold.on || boot_frame.on) {
        std::printf("[b3live] BOOT-3: boot hold %s (B3VITA_BOOT_HOLD), boot frame %s (B3VITA_BOOT_FRAME)\n", boot_hold.on ? "on" : "off",
                    boot_frame.on ? "on" : "off");
        std::fflush(stdout);
    }
    while (running) {
        if (lwm.mode) ++lwm.passes;   // headroom A3
        b3rmark::M rm_loop(b3rmark::kLoopTop);   // the render thread's place (B3VITA_RPROF; no-op elsewhere)
        if (ls.view.hud_tex_race) ls.view.hud_tex_race_pass(false);   // set again by the race view's branch below
        // pipelined while the race is drawn in the 60 mode with full frames (no reprojection, no replay: their kept
        // frames are the device's)
        if (render_pipe) render_pipe->set_active(present60 && (!reproj_on || hybrid_on) && last_race_view);
        // the frame's kind from the top of its pass, so the events, the feed drain, the scene update and the
        // interpolation are charged to this frame's kind
        if (last_race_view && present60) {
            if (full_pace) b3rmark::g_kind = std::uint8_t(rpp.prev == 1 ? 1 : 2);
            else if (reproj_on && reproj_pace) b3rmark::g_kind = std::uint8_t(rpl.prev == 1 ? 3 : 1);
        }
        const std::uint64_t top_ns = b3live::now_ns();
        lfl_list = 0;   // B3VITA_LONGFLIP
        if (lat_mode != Latency::kSmooth && !close_deadline) dev->wait_swapchain();   // the frame starts when it can be shown
        const std::uint64_t loop_ns = b3live::now_ns();
        if (page_hz > 0 && pc_page.active()) {   // B3NATIVE_PAGE_HZ: the page's passes at most page_hz a second
            const std::uint64_t period = 1000000000ull / std::uint64_t(page_hz), t = b3live::now_ns();
            if (page_last && t - page_last < period) SDL_Delay(std::uint32_t((period - (t - page_last)) / 1000000ull) + 1u);
            page_last = b3live::now_ns();
            ++page_paced;
        } else page_last = 0;
        b3perf::Scope loop_in_scope(b3perf::kLoopIn);   // r9B step 1: the loop's own work, to the feed drain
        pass_clock.begin(b3live::now_ns(), ls.view);
        rm_loop.to(b3rmark::kLoopEvents);
        if (o.native_audio) NativeAudio::instance().poll(loop_ns);   // no device yet / lost: tried again
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            // the window's shortcuts, whatever keys they are on (not a key that types a name meanwhile)
            if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && !npad.typing(std::uint16_t(e.key.scancode), e.key.mod)) {
                using b3native::input::PortAction;
                const std::uint64_t pm = npad.port_mask(std::uint16_t(e.key.scancode), e.key.mod);   // (0 during a rebind)
                if (pm >> int(PortAction::Screenshot) & 1) shot_pending = true;
                else if ((e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) && (npad.port_mask(std::uint16_t(e.key.scancode), 0) >> int(PortAction::Screenshot) & 1)) {
                    std::printf("[b3live] screenshot key ignored: Ctrl / Cmd is held\n");
                    std::fflush(stdout);
                }
                if ((pm >> int(PortAction::BugReport) & 1) && npad.enabled()) report_pending = true;
                if (pm >> int(PortAction::Fullscreen) & 1) SDL_SetWindowFullscreen(win, !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN));
                if (pm >> int(PortAction::FpsView) & 1) fps_view = fps_view_next(fps_view);
                if (pm >> int(PortAction::HdTextures) & 1) notice.show(hd_key(*dev, pc_page.settings(), pc_page.ui_language(), "key"), 1.5f);   // hdkey
            }
            // the display's refresh rate read again (the frame cap's pacing) when the window moves to another display
            // or a display's mode changes
            if (e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED || e.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED ||
                e.type == SDL_EVENT_DISPLAY_ADDED || e.type == SDL_EVENT_DISPLAY_REMOVED || e.type == SDL_EVENT_DISPLAY_MOVED)
                refresh_hz = -1.0f;
            if (o.native_audio) NativeAudio::instance().event(&e);   // a playback device added / removed
            if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) SDL_ResetKeyboard();
            if (e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED || e.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED) fif_refresh = -1.0f;   // perf4 // a modifier left held by an OS shortcut
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                if (npad.enabled()) {   // the native game ends; the window follows its feed
                    if (!close_deadline) {
                        npad.request_quit();
                        close_deadline = b3live::now_ns() + 15000000000ull;
                        SDL_HideWindow(win);
                        std::printf("[b3pad] window closed: the native game is asked to end\n");
                        std::fflush(stdout);
                    }
                }
                else running = false;
            }
            else if (npad.enabled() && photo.handle(e)) {}   // photo mode's keys and mouse
            else if (npad.enabled() && !pc_page.active() && CarLookPanel::instance().handle(e)) {}   // the CAR LOOK panel
            else if (npad.enabled() && !pc_page.active() && TuneConsole::instance().handle(e)) {}   // F9, the overlay's keys
            else if (npad.enabled() && !pc_page.active() && e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat &&
                     !npad.typing(std::uint16_t(e.key.scancode), e.key.mod) &&
                     (npad.port_mask(std::uint16_t(e.key.scancode), e.key.mod) >> int(b3native::input::PortAction::TuneOverlay) & 1)) {
                // the overlay key with no overlay in this run: say why instead of nothing (the console is installed at
                // the start)
                if (pc_page.settings().developer_mods != 0)
                    notice.show({"THE TUNING OVERLAY STARTS WITH THE GAME", "START THE GAME AGAIN TO USE IT"}, 5.0f);
                else
                    notice.show({"THE TUNING OVERLAY NEEDS DEVELOPER MODS", "SETTINGS / INTERFACE / DEVELOPER - THEN START AGAIN"}, 6.0f);
                std::printf("[b3tune] overlay key: no overlay in this run (DEVELOPER MODS %s at the start)\n",
                            pc_page.settings().developer_mods != 0 ? "turned on since" : "off");
                std::fflush(stdout);
            }
            else if (npad.handle(e)) {}
            else if (e.type == SDL_EVENT_KEY_DOWN) {
                const SDL_Keycode k = e.key.key;
                if (k == SDLK_ESCAPE) running = false;
                else if (k == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT))   // Alt + Enter: always fullscreen (the FULLSCREEN key: above)
                    SDL_SetWindowFullscreen(win, !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN));
                else if (k == SDLK_I) interpolate = !interpolate;
                else if (k == SDLK_V) game_cull = !game_cull;
                else if (k == SDLK_G) fog = !fog;
                else if (k == SDLK_F) ls.view.show_effects = !ls.view.show_effects;
                else if (k == SDLK_L) ls.view.show_coronas = !ls.view.show_coronas;
                else if (k == SDLK_O) ls.view.show_particles = !ls.view.show_particles;
                else if (k == SDLK_X) ls.view.show_sun = !ls.view.show_sun;
                else if (k == SDLK_B) ls.view.sun_occlusion = !ls.view.sun_occlusion;
                else if (k == SDLK_N) ls.view.show_blur = !ls.view.show_blur;
                else if (k == SDLK_T) ls.view.show_bloom = !ls.view.show_bloom;
                else if (k == SDLK_Z) { ls.view.post_game = !ls.view.post_game; ls.view.bloom_last = -1; }
                else if (k == SDLK_H) specular = !specular;
                else if (k == SDLK_U) ls.view.show_hud = !ls.view.show_hud;
                else if (k == SDLK_Y) ls.view.hud_wide = !ls.view.hud_wide;
                else if (k == SDLK_J) ls.view.hud_sharp = !ls.view.hud_sharp;
                else if (k == SDLK_K) ls.view.hud_reproject = !ls.view.hud_reproject;
                else if (k == SDLK_M) ls.view.show_movies = !ls.view.show_movies;   // movie pictures / placeholder
                else if (k == SDLK_R) ls.view.show_room = !ls.view.show_room;      // fe2: the showroom / the car on black
                else if (k == SDLK_LEFTBRACKET) delay = std::max(1.0, delay - 0.5);   // (latency smooth; low: its fallback)
                else if (k == SDLK_RIGHTBRACKET) delay = std::min(30.0, delay + 0.5);
            }
        }
        npad.poll_gamepads();
        if (const std::uint64_t pe = npad.take_port_pad()) {   // the shortcuts' gamepad bindings
            using b3native::input::PortAction;
            if (pe >> int(PortAction::Screenshot) & 1) shot_pending = true;
            if (pe >> int(PortAction::BugReport) & 1) report_pending = true;
            if (pe >> int(PortAction::Fullscreen) & 1) SDL_SetWindowFullscreen(win, !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN));
            if (pe >> int(PortAction::HdTextures) & 1) notice.show(hd_key(*dev, pc_page.settings(), pc_page.ui_language(), "gamepad"), 1.5f);   // hdkey
        }
        for (const std::uint32_t p : npad.take_hd_presses())   // a script's key (native_play --keys)
            notice.show(hd_key(*dev, pc_page.settings(), pc_page.ui_language(), "script, poll " + std::to_string(p)), 1.5f);
        // the prompts follow the device in use (or BUTTON PROMPTS' choice)
        ls.view.prompt_device = prompt_resolve(prompts_setting, npad.device());
        ls.view.prompt_keys = npad.prompt_keys(ls.view.prompt_device);   // the keyboard's caps; remap1: a pad's moved buttons
        pc_page.set_prompts(ls.view.prompt_device, ls.view.prompt_keys);
        loop_in_scope.end();
        if (loop_stage == 0 && !boot_hold.held) sl.enter("first feed drain");
        // the ticket of "a tick came" before the drain: the waits below for something new end at once when one came
        // after it (the feed decoder's queue, or the in-process records without the decoder thread)
        b3live::Event& tick_event = ls.feed.worker_on() ? b3live::wakes().ticks : b3live::wakes().records;
        const std::uint32_t tick_seen = event_wake ? tick_event.ticket() : 0u;
        {
            B3PERF_SCOPE(kFeedDrain);
            b3live::SyncTag stag("feed drain");
            const std::uint64_t lf0 = lf_split ? b3live::now_ns() : 0;
            const b3live::LoopStallMark stall0 = b3live::loop_stall_mark();
            ls.feed.drain();
            b3live::loop_stall_end("feed drain", "ls.feed.drain: the decode worker's queue (lock: its own line)", stall0);
            if (lf_split) b3live::loop_phase_add(b3live::kLpFeed, b3live::now_ns() - lf0);
        }
        if (static_ahead && ls.view.value_armed()) {   // the armed part's job done before the settings / page / update
            const std::uint64_t wns = ls.view.arm_wait();
            t60pt.awt_ns += wns;
            ++sta.waits;
            sta.wait_ns += wns;
            sta.wait_max = std::max(sta.wait_max, wns);
        }
        b3perf::Scope loop_mid_scope(b3perf::kLoopMid);   // r9B step 1: from the drain to the draw list
        rm_loop.to(b3rmark::kLoopMid);
        if (ahead.state != 0) {   // the frame made ahead kept only while nothing it was made from changed
            bool keep = ahead.state == 1 && !close_deadline && !shot_pending && !report_pending && !pc_page.active() &&
                        ls.feed.state() == LiveFeed::State::kSynced && !ls.feed.empty() && ls.feed.first() == ahead.first &&
                        ls.feed.last() == ahead.last && ls.feed.segment().id == ahead.seg;
            if (keep)
                if (const auto& hs = ls.feed.at(ls.feed.last()).host_settings; hs && hs->serial != settings_serial) keep = false;
            if (keep) ahead.state = 2;
            else {
                ls.view.arm_settle();
                ahead.state = 0;
                ++ahead.dropped_drain;
            }
        }
        lat_log.drained(ls.feed, b3live::now_ns());
        // the title's Start glyph needs the game's font records (b4e95443 set them only in the offscreen loop above, so
        // a window kept the plain text)
        if (!ls.feed.empty()) ls.view.hud_fonts = ls.feed.at(ls.feed.last()).host_fonts;
        if (!ls.feed.empty()) {   // a new HSET record applies at once (the latest tick's: settings are not timed)
            const auto& hs = ls.feed.at(ls.feed.last()).host_settings;
            if (hs && hs->serial != settings_serial) {
                settings_serial = hs->serial;
                std::vector<std::string> warn;
                const b3settings::Settings s = b3settings::from_ini(hs->text, &warn);
                apply_settings(s);
                std::printf("[b3settings] record %u: preset %s, fov %d, msaa %d (now %d)%s\n", hs->serial,
                            b3settings::preset_name(b3settings::matching_preset(s)), s.fov, s.msaa, dev->msaa(), warn.empty() ? "" : " (warnings)");
                std::fflush(stdout);
            }
        }
        if (o.native_pad) {   // the PC SETTINGS page, on the window's pad (the game sees neutral meanwhile)
            const std::uint64_t t = b3live::now_ns();
            const float dt = pc_page_ns ? float(double(t - pc_page_ns) * 1e-9) : 1.0f / 60.0f;
            pc_page_ns = t;
            const MenuMouse::PagePointer mp = MenuMouse::instance().page_pointer();   // the pointer on the page
            pc_page.set_context(!ls.feed.empty() && race_tick(ls.feed.at(ls.feed.last())), o.replay_playback);   // nextstart
            const std::uint64_t pc_t0 = b3live::now_ns();
#if defined(__vita__)
            if (pc_page.active() && b3vita_page_pad_peek) b3vita_page_pad_peek();   // OWN-C2.1: the page's input read now
#endif
            if (pc_page.frame(npad.last(), dt, o.settings_path, &mp, float(w) / float(h > 0 ? h : 1))) apply_settings(pc_page.settings());
            pass_clock.page_ns += b3live::now_ns() - pc_t0;
            TuneConsole::instance().set_enabled(pc_page.settings().developer_mods != 0);   // F9 while DEVELOPER MODS is on
            if (!pc_page.active()) TuneConsole::instance().pad(npad.last());
            CarLookPanel::instance().set_enabled(pc_page.settings().developer_mods != 0);
            if (!pc_page.active()) CarLookPanel::instance().pad(npad.last());
        }
        if (loop_stage == 0 && !boot_hold.held) sl.enter("first scene update");
        if (ahead.state != 2) {   // (not between an arm and its draw_list)
            B3PERF_SCOPE(kSceneUpdate);
            b3live::SyncTag stag("scene update");
            const std::uint64_t lf0 = lf_split ? b3live::now_ns() : 0;
            const b3live::LoopStallMark stall0 = b3live::loop_stall_mark();
            ls.update(*dev);
            b3live::loop_stall_end("scene update", "ls.update: preload, prefetch_cars (its own line), routes", stall0);
            if (lf_split) b3live::loop_phase_add(b3live::kLpScene, b3live::now_ns() - lf0);
        }
        if (static_ahead && ls.view.value_armed() &&   // what the armed part was made from changed since
            (settings_applies != sta.settings0 || pc_page.active() || ls.loads != sta.loads0 || ls.view.route != sta.route0)) {
            ls.view.value_arm_drop();
            ++sta.dropped_pass;
        }
        scene_epoch().fetch_add(1, std::memory_order_release);   // a pass with the feed drained (fastforward.h)
        ls.publish_picture();   // fastforward.h: native_play's lag bound
        if (event_wake) b3live::wakes().pass.notify();   // native_play's lag / scene waits
        if (p1.on) {   // the display clock, the new ticks, the flips (the line), the cadence
            const std::uint64_t t = b3live::now_ns();
            p1.updated(t);
            p1.pass(*dev, ls.feed, t, reproj_on);
        }
        if (m0.on) {   // the frames' device numbers and the flips since the last pass
            if (render_pipe) {
                render_pipe->take_motion(m0_map, m0_flips);
            } else {
                m0_map.clear();
                m0_flips.clear();
                if (!(p1.on && p1.device)) {   // (its copy below)
                    b3gfx::Device::FlipInfo mfl[32];
                    for (std::size_t n; (n = dev->take_flips(mfl, 32)) > 0;) {
                        m0_flips.insert(m0_flips.end(), mfl, mfl + n);
                        if (n < 32) break;
                    }
                }
            }
            for (const auto& m : m0_map) m0.mapped(m.first, m.second);
            if (!m0_tee.empty()) {
                m0_flips.insert(m0_flips.end(), m0_tee.begin(), m0_tee.end());
                m0_tee.clear();
            }
            for (const auto& fi : m0_flips) m0.flip(fi.frame, fi.vcount);
            if (m0.race_flips >= m0_report + 3600) {
                m0_report = m0.race_flips;
                std::printf("%s\n", m0.summary("window", mstats).c_str());
                std::fflush(stdout);
            }
        }
        ls.probe_traffic();   // traffic-popin (B3_TRAFFIC_PROBE=1)
        ls.ghosts();
        ls.chase_trace();   // camfixes (B3_CHASE_TRACE=1)
        ls.speedrun_ticks(PcPage::instance().settings().speedrun_timer);
        if (npad.enabled()) {   // pad1: ADAPTIVE TRIGGERS' view of the game
            b3native::pad::TriggerGame tg[2];
            if (!ls.feed.empty() && !close_deadline && !pc_page.active() && !photo.active()) {
                const Tick& t = ls.feed.at(ls.feed.last());
                const bool race = race_tick(t);
                const auto of = [race](const RadialBlurIn& b, bool view) {
                    b3native::pad::TriggerGame g;
                    g.active = race && view;
                    g.boost = b.valid && b.on ? std::clamp(b.amount, 0.0f, 1.0f) : 0.0f;
                    g.crashed = b.valid && b.crashed;
                    return g;
                };
                tg[0] = of(t.blur, true);
                tg[1] = of(t.view2.blur, t.split);   // player 2: the 2-player split screen's second view
            }
            npad.set_trigger_game(0, tg[0]);
            npad.set_trigger_game(1, tg[1]);
        }
        if (present_new && !(present60 && last_race_view) && loop_stage != 0 && !close_deadline && ls.feed.state() == LiveFeed::State::kSynced &&
            !ls.feed.empty()) {
            const std::uint64_t t = b3live::now_ns();
            if (ls.feed.last() == presented_tick && t - presented_ns < 100000000ull && !shot_pending && !report_pending && !pc_page.active() &&
                !(npad.enabled() && photo.active())) {
                B3PERF_SCOPE(kLimiter);   // (the perf log's frame: the passes up to the next drawn frame)
                if (event_wake) tick_event.wait(tick_seen, 1000);   // a new tick, 1 ms at most (as the delay)
                else SDL_Delay(1);
                const std::uint64_t waited = b3live::now_ns() - t;
                p1.waited(waited);
                if (lwm.mode) lwm.wait(0, waited);   // headroom A3
                continue;
            }
            presented_tick = ls.feed.last();
            presented_ns = t;
        }
        // pace1.h: a paced race frame's display VBlank and x; a wait (as WP-R2's below) while x is past the newest tick
        // and the frame's deadline has not come
        p1_race = false;
        if (p1.race_on() && !frc.cad45 && pace && last_race_view && loop_stage != 0 && !close_deadline && ls.ready() && !ls.feed.empty() && !shot_pending &&
            ls.feed.state() == LiveFeed::State::kSynced && !report_pending && !pc_page.active() && !(npad.enabled() && photo.active())) {
            const std::uint64_t t = b3live::now_ns();
            if (p1.race_plan(ls.feed, t, display_x(clock, ls.feed, o, delay, t))) {
                B3PERF_SCOPE(kLimiter);
                if (event_wake) tick_event.wait(tick_seen, p1.wait_us(t));
                else SDL_Delay(1);
                const std::uint64_t waited = b3live::now_ns() - t;
                p1.waited(waited);
                if (lwm.mode) lwm.wait(1, waited);   // headroom A3
                continue;
            }
            p1_race = true;
            p1_commit = t;
        } else p1.plan_drop();   // (a frame planned before, not drawn on the race path: planned afresh next time)
        if (!p1_race && pace && (full_pace ? rpp.prev : rpl.prev) == 2 && last_race_view && loop_stage != 0 && !close_deadline && ls.ready() && !ls.feed.empty() &&
            !shot_pending && !report_pending && !pc_page.active() && !(npad.enabled() && photo.active())) {   // nothing new for a tick frame yet
            const std::uint64_t t = b3live::now_ns();
            const double xc = std::min(display_x(clock, ls.feed, o, delay, t), double(ls.feed.last()) - 0.5);
            if (xc <= rpp.x_last + 0.05 && (!rpp.wait_from || t - rpp.wait_from < 100000000ull)) {
                if (!rpp.wait_from) {
                    rpp.wait_from = t;
                    ++rpp.waits;
                }
                B3PERF_SCOPE(kLimiter);
                if (event_wake) tick_event.wait(tick_seen, 1000);   // a new tick, 1 ms at most (as the delay)
                else SDL_Delay(1);
                const std::uint64_t waited = b3live::now_ns() - t;
                p1.waited(waited);
                if (lwm.mode) lwm.wait(2, waited);   // headroom A3
                continue;
            }
            if (rpp.wait_from) rpp.wait_ns += t - rpp.wait_from;
            rpp.wait_from = 0;
        }
        if (loop_stage == 0 && !boot_hold.held) sl.enter("first frame draw");
        const std::uint64_t now = b3live::now_ns();
        if (lwm.mode) lwm.frame(now);   // a pass that goes on to draw ends the frame's waits
        loop_mid_scope.end();
        b3perf::Scope drawlist_scope(b3perf::kDrawList);   // to the draw_frame call below
        rm_loop.to(b3rmark::kLoopDrawlist);
        if (ls.feed.state() == LiveFeed::State::kEnded) {
            // a game that stopped on a missing function keeps its window (the message) until it is closed
            const std::string stopped = npad.enabled() ? game_stopped() : std::string();
            if (!ended_at) {
                ended_at = now;
                // the session's end: the sound's silence from here (the window's last 3 s) is on purpose, not the game
                // late (the output queue's count)
                if (o.native_audio) NativeAudio::instance().set_quiet(true);
                if (!stopped.empty()) std::printf("[b3live] the game stopped (%s): the window stays until it is closed\n", stopped.c_str());
            }
            else if ((now - ended_at > 3000000000ull && stopped.empty()) || close_deadline) running = false;   // the session closed: the viewer follows
            if (!stopped.empty() && !close_deadline && !notice.visible() && !report_job.valid()) {
                std::string fn = stopped;
                for (char& ch : fn) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                if (fn.size() > 56) fn = fn.substr(0, 53) + "...";
                notice.show({"THE GAME STOPPED", "THIS BUILD HAS NO NATIVE CODE FOR", fn, "THIS IS A BUG IN THE PORT",
                             npad.port_key_text(b3native::input::PortAction::BugReport) + ": MAKE A BUG REPORT", "THEN CLOSE THE WINDOW"}, 1.0e6f);
                notice_ns = 0;
            }
        }
        if (close_deadline && now > close_deadline) {
            std::printf("[b3input] the game has not ended 15 s after the window closed; the window goes\n");
            running = false;
        }
        if (close_deadline) { SDL_Delay(5); continue; }   // hidden: only the feed until the session ends
        b3gfx::FrameParams fp;
        ls.view.list_done(items);   // view.h list_handback: the kept static part back from the last list
        items.clear();
        if (ahead.state == 2) fslot ^= 1;   // the frame made ahead (its slot)
        Frame& f = fslots[fslot];
        if (ahead.state != 2) {
            const std::uint64_t fr0 = b3live::frameat_bins() ? b3live::now_ns() : 0;   // CRASH60-D E (the Frame reset)
            ls.slot_reset(f, fslot);   // (f = Frame{}; DT-CUT2 #4 / #1: the last frame parked for the build)
            if (fr0) b3live::loop_phase_add(b3live::kLpFaReset, b3live::now_ns() - fr0);
        }
        const std::vector<b3gfx::DrawItem>* head = nullptr;   // the race list's static part (view.h list_head)
        bool drawn = false, photo_drawn = false;
        int sixty_kind = -1;   // 0 a tick frame, 1 an in-between frame, -1 neither
        int rp_kind = 0;       // 1 a kept tick frame, 2 a reprojected in-between frame
        bool hyb_whole = false;   // an in-between frame (WP-R2's plan 2) drawn whole (hybrid.h)
        double rp_x = -1;      // the race frame's x
        const bool photo_on = npad.enabled() && photo.active();
        if (photo_on != photo_was) {   // photo mode: the mouse looks around (relative mode) while it is on
            SDL_SetWindowRelativeMouseMode(win, photo_on);
            photo_was = photo_on;
        }
        const float photo_dt = photo_ns ? float(double(now - photo_ns) * 1e-9) : 0.0f;
        photo_ns = now;
        if (ls.ready()) {
            const bool even45 = frc.cad45 && !photo_on;   // FRAME RATE 45: x on an even grid, never back
            double x = display_x(clock, ls.feed, o, delay, even45 ? frc.x_time45(now, clock.last_ns) : now);
            if (even45 && last_race_view && !ls.feed.empty() && rpp.x_last >= double(ls.feed.first()) && rpp.x_last <= double(ls.feed.last()))
                x = std::max(x, rpp.x_last);
            rpp.plan = 0;
            if (p1_race && photo_on) p1_race = false;
            if (p1_race) {   // the frame's x from its VBlank (pace1.h)
                x = p1.plan_x;
                if (full_pace) rpp.plan = rpp.x_last >= 0 && std::floor(x) == std::floor(rpp.x_last) ? 1 : 2;
                else rpp.plan = p1.reproj_plan(dev->reproj_ready(), rpl.prev, rpp.x_t);
            } else if (pace && !crash30_on && !frc.cad45 && !(clock.sched_on && clock.spans_now && !pace_spans) && !ls.feed.empty() && !photo_on &&
                       (full_pace || hybrid_on || dev->reproj_ready())) {   // (CRASH30, 45: the clock's x; records of 2-4
                // steps, clock.h spans: the clock's x) // WP-R2
                // full_pace, the full-render pair: plan 1 the in-between frame at L - 0.5, plan 2 the tick frame at L)
                const double newest = double(ls.feed.last()), lo = double(ls.feed.first());
                const bool prev_ok = last_race_view && rpp.x_last >= lo;
                // with spans the newest record covers span_last units: half a unit is 0.5 / span_last ticks
                const bool spans_paced = pace_spans && clock.sched_on && clock.spans_now;
                const double unit_x = spans_paced ? 1.0 / double(std::max(clock.span_last, 1)) : 1.0;
                if (spans_paced) {
                    ++pace_spans_frames;
                    if (clock.span_last > 1) ++pace_spans_wide;
                }
                if (prev_ok && (full_pace ? rpp.prev : rpl.prev) == 1) {
                    rpp.plan = 2;
                    double pair_step = 0.5;
                    // B3NATIVE_PAIR_TIME=1, default 0: the pair's second frame half a tick per VBlank since the first
                    // one was planned (whole VBlanks, 1..4), not always half a tick
                    if (pair_time && full_pace && sched_prev_ns && now > sched_prev_ns) {
                        const double nv = std::floor(double(now - sched_prev_ns) / DisplayClock::kVblankNs + 0.5);
                        const int n = int(std::clamp(nv, 1.0, 4.0));
                        pair_step = 0.5 * double(n);
                        if (n > 1) { ++pair_time_n; pair_time_extra += pair_step - 0.5; }
                        ++pair_time_frames;
                    }
                    pair_step *= unit_x;
                    x = std::max(rpp.x_last, std::min(rpp.x_t + pair_step, newest));
                } else {
                    rpp.plan = 1;
                    if (sched_gridx && full_pace && clock.sched_on) {   // x at a VBlank of the stamp grid
                        const std::uint64_t s0 = clock.vstamp(ls.feed, ls.feed.last());
                        if (s0 && now > s0) {
                            const double per = DisplayClock::kVblankNs, d = double(now - s0) / per;
                            const double nv = sched_gridx == 2 ? std::ceil(d) : std::floor(d + 0.5);
                            x = display_x(clock, ls.feed, o, delay, s0 + std::uint64_t(nv * per));
                            ++sched_gridx_n;
                        }
                    }
                    const double xc = std::min(x, newest - 0.5);
                    if (xc < x) ++rpp.cap;
                    x = std::max(prev_ok ? rpp.x_last : lo, std::max(xc, lo));
                    // CMLAT: the step's base from the time since the previous race frame (at least half a tick)
                    const double jump_base = sched_jump_time && sched_prev_ns && now > sched_prev_ns
                                                 ? std::max(0.5, double(now - sched_prev_ns) * 1e-9 * std::clamp(clock.rate, 15.0, 120.0))
                                                 : 0.5 * unit_x;   // (half a unit with spans)
                    // CMLAT (the time base alone still left 20-35 ticks behind in the pile-up): past the base step, J
                    // or a quarter of the deficit, whichever is more
                    const double jump_extra = sched_jump_time ? std::max(sched_jump, 0.25 * (x - rpp.x_last - jump_base)) : sched_jump;
                    if (sched_jump > 0 && full_pace && prev_ok && x > rpp.x_last + jump_base + jump_extra) {   // the step limited
                        sched_jump_cut_sum += x - (rpp.x_last + jump_base + jump_extra);
                        ++sched_jump_cut;
                        x = rpp.x_last + jump_base + jump_extra;
                    }
                }
                if (prev_ok && x <= rpp.x_last + 0.01) ++rpp.dup;
                sched_prev_ns = now;   // CMLAT
            }
            hyb_whole = false;   // the in-between frame whole or reprojected (hybrid.h)
            if (hybrid_on && rpp.plan == 2 && !photo_on) {
                std::uint64_t ft = 0, fo = 0, fv = 0;
                render_pipe->flips(ft, fo, fv);
                hyb_whole = hyb.whole(ft, fv, dev->reproj_ready());
            }
            rp_x = x;
            ls.feed.note_shown(x);
            const std::uint64_t lf_fa0 = lf_split || t60pt.on ? b3live::now_ns() : 0;   // frame_at (the interpolation and the blend)
            const b3live::LoopStallMark stall_fa = b3live::loop_stall_mark();
            {
                b3live::SyncTag stag("frame_at");
                b3perf::Scope interp_scope(b3perf::kDlInterp);
                b3rmark::M rm_interp(b3rmark::kInterpFrame);   // dl_interp's parts
                // B3NATIVE_REPROJ_LIGHT, default 1: a paced reprojected frame (WP-R2's plan 2: no draw list)
                // interpolates only what it reads (frame_at's motion_only)
                const bool light = reproj_light && reproj_on && rpp.plan == 2 && !hyb_whole;   // (a whole in-between frame: interpolated in full)
                const std::uint64_t fi0 = reproj_on ? b3live::now_ns() : 0;
                // the frame made ahead is this one (the same x as paced; made by the same call, the feed unchanged)
                const bool take = ahead.state == 2 && full_pace && rpp.plan == 2 && x == ahead.x && !photo_on;
                if (ahead.state == 2 && !take) {
                    ls.view.arm_settle();
                    ahead.state = 0;
                    ++ahead.dropped_frame;
                    ls.slot_reset(f, fslot);   // (f = Frame{}; DT-CUT2 #4 / #1: parked, after arm_settle)
                }
                if (take) {
                    drawn = true;
                    ++ahead.taken;
                } else {
                    const std::uint64_t lsf0 = b3live::frameat_bins() ? b3live::now_ns() : 0;   // CRASH60-D E (ls.frame alone)
                    // (ls.frame; DT-CUT2 #4 / #1: the slot's build, `ok` the reuse key's motion blend off and no photo
                    // mode)
                    drawn = ls.race_frame(x, interpolate && lat_mode != Latency::kNewest, f, fslot, light, blend.ms <= 0 && !photo_on);
                    if (light && drawn && f.split) drawn = ls.frame(x, interpolate && lat_mode != Latency::kNewest, f);
                    if (lsf0) b3live::loop_phase_add(b3live::kLpFaLsFrame, b3live::now_ns() - lsf0);
                }
                if (present60 && !reproj_on && drawn && !f.split && !photo_on)   // the kind from the frame's tick (as at loop_params)
                    b3rmark::g_kind = std::uint8_t(ls.view.static_cache.valid && ls.view.static_cache.tick == f.tick ? 2 : 1);
                if (reproj_on && drawn) {   // the interpolation's time by kind (the motion-only frames, the others)
                    const std::uint64_t dt = b3live::now_ns() - fi0;
                    if (light && !f.split) { ++rph.light; rph.light_ns += dt; }
                    else { ++rph.full; rph.full_ns += dt; }
                }
                // WP-M B3NATIVE_REPROJ_LIGHT_CHECK=<n> (default 0): every n-th motion-only frame made again in full and
                // what the reprojected frame reads compared byte for byte
                if (reproj_light_check > 0 && light && drawn && !f.split && rph.light % std::uint64_t(reproj_light_check) == 0) {
                    Frame g;
                    const bool gd = ls.frame(x, interpolate && lat_mode != Latency::kNewest, g);
                    bool same = gd && g.vehicles.size() == f.vehicles.size() && g.tick == f.tick && std::memcmp(&g.alpha, &f.alpha, sizeof g.alpha) == 0 &&
                                g.hud == f.hud && g.cam.valid == f.cam.valid && std::memcmp(&g.cam.m, &f.cam.m, sizeof g.cam.m) == 0 &&
                                std::memcmp(&g.cam.half_w, &f.cam.half_w, sizeof(float) * 5) == 0 && std::memcmp(g.cam.screen, f.cam.screen, sizeof g.cam.screen) == 0;
                    for (std::size_t k = 0; same && k < f.vehicles.size(); ++k) {
                        const Vehicle& a = f.vehicles[k];
                        const Vehicle& b = g.vehicles[k];
                        same = a.id == b.id && a.data == b.data && a.kind == b.kind && std::memcmp(&a.main, &b.main, sizeof a.main) == 0 &&
                               std::memcmp(&a.body, &b.body, sizeof a.body) == 0 && std::memcmp(&a.radius, &b.radius, sizeof a.radius) == 0 &&
                               std::memcmp(&a.speed, &b.speed, sizeof a.speed) == 0;
                    }
                    ++rph.checked;
                    if (!same) ++rph.bad;
                    if (!same || rph.checked % 100 == 1) {
                        std::printf("[b3live] WP-M motion-only frame check (B3NATIVE_REPROJ_LIGHT_CHECK %d): %llu compared, %llu differ%s\n", reproj_light_check,
                                    (unsigned long long)rph.checked, (unsigned long long)rph.bad, same ? "" : ": DIFFERS");
                        std::fflush(stdout);
                    }
                }
                rm_interp.to(b3rmark::kInterpBlend);
                if (drawn) {
                    const std::uint64_t bl0 = b3live::frameat_bins() ? b3live::now_ns() : 0;   // CRASH60-D E (blend.apply alone)
                    blend.apply(ls, x, interpolate && lat_mode != Latency::kNewest, f, now);
                    if (bl0) b3live::loop_phase_add(b3live::kLpFaBlend, b3live::now_ns() - bl0);
                }
            }
            if (lf_split) b3live::loop_phase_add(b3live::kLpFrameAt, b3live::now_ns() - lf_fa0);
            if (t60pt.on) t60pt.fa_ns += b3live::now_ns() - lf_fa0;
            b3live::loop_stall_end("frame_at", "ls.frame: the interpolation and the blend", stall_fa);
            // the shown game time against the wall clock (race frames; a fast load's frames start it afresh), and each
            // new tick's latch stamp interval.
            if (drawn && !clock.ff_hold && ls.feed.state() != LiveFeed::State::kEnded) mstats.frame(now, x, clock.rate);
            else mstats.reset_run();
            if (!ls.feed.empty()) mstats.ticks(ls.feed);
            Camera pcam;
            if (photo_on && drawn) photo.set_mirror(f.mirror);   // its horizontal input reversed
            if (photo_on && drawn && !f.split && f.cam.valid) photo.advance(photo_dt, f.cam);
            if (photo_on && drawn && !f.split && photo.camera(f.cam, pcam)) {   // photo mode: the scene from the free camera
                b3rmark::g_kind = 0;
                ls.photo_frame(*dev, f, pcam, float(w) / float(h > 0 ? h : 1), fog, specular, fp, items);
                photo.dof(pcam, ls.player_car(f), fp.view_proj, fp.dof);   // the depth of field (off unless turned on)
                photo.motion(pcam, f.vehicles, fp.motion);   // the motion blur (off unless turned on)
                photo_drawn = true;
            } else if (drawn && f.split) {   // the 2-player split screen, two views
                b3rmark::g_kind = 0;
                const float a = float(w) / float(h > 0 ? h : 1);
                ls.view.split_frame(*dev, f, ls.feed.models().heads, ls.feed.models().hud.textures, game_cull, fog, specular, w, h, 2.0f * a, a,
                                    views, sfp, items);
            } else if (drawn) {
                {
                    b3rmark::M rm_part(b3rmark::kLoopParams);   // the loop's steps outside the view's marks
                    ls.params(f, float(w) / float(h > 0 ? h : 1), fog, specular, fp);
                    fp.player_crashed = f.blur.crashed;   // the GXM device's B3NATIVE_DYNRES_CRASH
                    ls.view.render_aspect = float(w) / float(h > 0 ? h : 1);
                    if (reproj_on) {
                        rp_kind = rpp.plan ? (hyb_whole ? 0 : rpp.plan) : rpl.prev != 0 && rpl.tick == f.tick && last_race_view && dev->reproj_ready() ? 2 : 1;
                        rpl.tick = f.tick;
                        reproj_fill(f, fp, rp_kind);
                        if (rp_kind == 2) sixty_kind = 1;
                    }
                    // the frame's kind for the render-thread sampler (B3VITA_RPROF's "rprof kind" lines)
                    b3rmark::g_kind = std::uint8_t(!present60 ? 0 : rp_kind == 2 ? 3
                                                   : ls.view.static_cache.valid && ls.view.static_cache.tick == f.tick ? 2 : 1);
                }
                // B3NATIVE_SIXTY_REPLAY: an in-between frame of the recorded tick: its list the effects alone (view.h
                // replay_fx_only), its 3D world the device's record of the tick frame (FrameParams::replay kind 2)
                if (replay_on) rps.t_pre = b3live::now_ns();
                const bool rpl1 = replay_on && rp_kind == 0 && ahead.state != 2 && ls.view.static_cache.valid && ls.view.static_cache.tick == f.tick &&
                                  replay_try(f, fp);
                ls.view.replay_fx_only = rpl1;
                if (ls.view.hud_tex_race) ls.view.hud_tex_race_pass(true);   // this pass's HUD textures the race's way
                if (rp_kind != 2) {
                    b3perf::Scope world_scope(b3perf::kDlWorld);
                    ls.view.cull_view_proj = kTrackCull ? fp.view_proj : nullptr;   // natfps R4
                    ls.view.static_reuse = present60;   // sixty R5
                    if (replay_on && !rpl1)   // the static part also against the camera half a tick on
                        ls.view.cull_vp2_on = rps.prev_frame == frames - 1 && replay_predict(fp.view_proj, rps.prev_vp, ls.view.cull_vp2);
                    // B3NATIVE_STATIC_LATE_JOIN: f's static part started now, with every setting draw_list's match
                    // reads already set (above); not an in-between frame of a kept part (static_arm refuses the rest)
                    bool slj_armed = false;
                    const std::uint64_t slj_taken0 = ls.view.arm_stats.stat_taken;
                    if (static_late_join && !rpl1 && ls.view.arm_idle() &&
                        !(ls.view.static_cache.valid && ls.view.static_cache.tick == f.tick)) {
                        ++slj.tries;
                        slj_armed = ls.view.static_arm(*dev, f, game_cull, fp.eye);
                        ++(slj_armed ? slj.armed : slj.refused);
                        if (slj.tries % 3600 == 0) slj.line(false);
                    }
                    const std::uint64_t reused0 = ls.view.static_reused, l0 = present60 ? b3live::now_ns() : 0;
                    // B3NATIVE_POPCORN_KICK_EARLY: f's own popcorn build started now (only here, where the draw_list
                    // below is f's: the kick matches by address, so a Frame not listed next must not hold it)
                    if (pop_kick_early) ls.view.popcorn_kick_early(f);
                    // r9B step 2 (view.h hud_prep): the HUD built on the tick-prep worker during draw_list, joined by
                    // hud_list below
                    {
                        b3rmark::M rm_arm(b3rmark::kLoopHudArm);
                        const float ar = float(w) / float(h > 0 ? h : 1);
                        t60_l0 = l0;
                        // an in-between frame whose HUD is built skips the arm (it would only wait for and drop the
                        // next tick's HUD built ahead) and starts that build now, for the whole frame
                        if (sixty_hud_arm && f.hud && ls.view.static_cache.valid && ls.view.static_cache.tick == f.tick && !ls.view.hud_stale(f.hud, ar, h, w, false)) {
                            ++arm.skipped;
                            const std::size_t nt = ls.view.hud_ahead_target(f.tick);
                            const std::uint64_t j0 = ls.view.prep_stats.ahead_jobs;
                            if (!ls.feed.empty() && nt >= ls.feed.first() && nt <= ls.feed.last())
                                ls.view.hud_prefetch(*dev, ls.feed.at(nt).hud, ls.feed.models().hud.textures, ar, h, w);
                            arm.started += ls.view.prep_stats.ahead_jobs - j0;
                        } else {
                            ls.view.hud_prep_arm(f.hud, ls.feed.models().hud.textures, ar, h, w);
                            ++arm.armed;
                        }
                    }
                    if (t60_stages || lf_split || t60pt.on) t60_arm = b3live::now_ns();
                    ls.view.list_handback = true;   // this list comes back through list_done
                    ls.view.list_split = present60;   // the static part left in place, drawn as the first span
                    ls.view.effects.p60_plan = full_pace && !p1_race ? rpp.plan : 0;   // the frames to come (effects.h p60_shown_only; not known)
                    ls.view.draw_list(*dev, f, ls.feed.models().heads, game_cull, fp.eye, items);
                    if (slj_armed && ls.view.arm_stats.stat_taken != slj_taken0) ++slj.taken;
                    ls.view.effects.p60_plan = 0;
                    ls.view.list_split = false;
                    ls.view.list_handback = false;
                    if (!ls.view.list_head().empty()) head = &ls.view.list_head();
                    ls.view.static_reuse = false;
                    ls.view.cull_view_proj = nullptr;
                    if (present60) {
                        sixty_kind = ls.view.static_reused != reused0 ? 1 : 0;
                        t60_dl = b3live::now_ns();
                        sixty.list_ns[sixty_kind] += t60_dl - l0;
                        lfl_list = t60_dl - l0;   // B3VITA_LONGFLIP
                        b3rmark::g_kind = std::uint8_t(sixty_kind + 1);
                    }
                    const std::uint64_t lf_w0 = lf_split ? b3live::now_ns() : 0;   // WP-WIRE / static_ahead
                    // the in-between frame drawn as tick L arrived starts L's tick frame's static part and popcorn
                    // build now (its own popcorn taken by the draw_list above)
                    if (sixty_arm && full_pace && !p1_race && rpp.plan == 1 && sixty_kind == 1 && ahead.state == 0 && !photo_on && !f.split &&
                        blend.ms <= 0 && !shot_pending && !report_pending && !pc_page.active()) {
                        const double x2 = std::max(x, std::min(x + 0.5, double(ls.feed.last())));
                        Frame& af = fslots[fslot ^ 1];
                        ls.slot_reset(af, fslot ^ 1);   // (af = Frame{}; DT-CUT2 #4 / #1: the slot's own build, as ls.frame)
                        if (ls.race_frame(x2, interpolate && lat_mode != Latency::kNewest, af, fslot ^ 1, false, blend.ms <= 0 && !photo_on) && !af.split) {
                            b3gfx::FrameParams afp;
                            ls.params(af, float(w) / float(h > 0 ? h : 1), fog, specular, afp);
                            ls.view.cull_view_proj = kTrackCull ? afp.view_proj : nullptr;   // (as the draw_list above)
                            ls.view.cull_vp2_on = replay_on && replay_predict(afp.view_proj, fp.view_proj, ls.view.cull_vp2);
                            ls.view.static_reuse = true;
                            if (!ls.view.static_arm(*dev, af, game_cull, afp.eye)) ++ahead.refused;   // (L's part kept already, or no worker)
                            ls.view.cull_vp2_on = false;
                            ls.view.static_reuse = false;
                            ls.view.cull_view_proj = nullptr;
                            ls.view.popcorn_arm(af);
                            ahead.state = 1;
                            ahead.x = x2;
                            ahead.first = ls.feed.first();
                            ahead.last = ls.feed.last();
                            ahead.seg = ls.feed.segment().id;
                            ++ahead.armed;
                        }
                    }
                    const std::uint64_t lf_w1 = lf_split ? b3live::now_ns() : 0;
                    if (lf_split) b3live::loop_phase_add(b3live::kLpPostWire, lf_w1 - lf_w0);
                    // L60 WP-1 (1) (static_ahead): only the static part of L's tick frame started now
                    if (static_ahead && full_pace && !p1_race && rpp.plan == 1 && sixty_kind == 1 && !photo_on && !f.split && !replay_on &&
                        blend.ms <= 0 && !shot_pending && !report_pending && !pc_page.active() && ls.view.arm_idle()) {
                        const std::uint64_t a0 = b3live::now_ns();
                        ++sta.tries;
                        const double x2 = std::max(x, std::min(x + 0.5, double(ls.feed.last())));
                        const double cc = ls.view.chase_clock;   // (ls.frame steps the camera's easing: put back)
                        const View::ChaseEase ce = ls.view.chase_ease;
                        const bool made = ls.frame(x2, interpolate && lat_mode != Latency::kNewest, sta.f, ~std::size_t(0), true);
                        ls.view.chase_clock = cc;
                        ls.view.chase_ease = ce;
                        if (!made || sta.f.split) ++sta.no_frame;
                        else if (sta.f.tick == f.tick) ++sta.same_tick;   // (no newer tick: its part is the kept one)
                        else {
                            game_view_proj(sta.f.cam, float(w) / float(h > 0 ? h : 1), sta.vp);   // (as ls.params)
                            for (int a = 0; a < 3; ++a) sta.eye[a] = sta.f.cam.m.r[3][a];
                            ls.view.cull_view_proj = kTrackCull ? sta.vp : nullptr;
                            ls.view.cull_vp2_on = false;
                            ls.view.static_reuse = true;   // (as the tick frame's draw_list)
                            if (ls.view.static_arm_ahead(*dev, sta.f, game_cull, sta.eye)) {
                                ++sta.made;
                                sta.settings0 = settings_applies;
                                sta.loads0 = ls.loads;
                                sta.route0 = ls.view.route;
                            }
                            ls.view.static_reuse = false;
                            ls.view.cull_view_proj = nullptr;
                        }
                        sta.arm_ns += b3live::now_ns() - a0;
                    }
                    if (lf_split) b3live::loop_phase_add(b3live::kLpPostStaAhead, b3live::now_ns() - lf_w1);
                }
                if (replay_on) {   // a tick frame recorded (its vehicles and camera kept)
                    rps.t_post = b3live::now_ns();
                    ls.view.replay_fx_only = false;
                    ls.view.cull_vp2_on = false;
                    if (rpl1) {
                        if (replay_diff > 0 && rps.replayed % std::uint64_t(replay_diff) == 0) replay_diff_check(f, fp, items);
                    } else if (sixty_kind == 0 && rp_kind == 0 && !replay_rec_all && !p1_race && ls.feed.last() > f.tick + 1) {   // (x from the VBlank, recorded)
                        ++rps.rec_skip;   // (behind: no in-between frame of this tick; nothing recorded)
                        rps.tick_ok = false;
                    } else if (sixty_kind == 0 && rp_kind == 0) {
                        ++rps.rec_n;
                        fp.replay.kind = 1;
                        fp.replay.tick = f.tick;
                        rps.tick_ok = true;
                        rps.tick = f.tick;
                        rps.cam = f.cam;
                        rps.vehicles.resize(f.vehicles.size());
                        for (std::size_t k = 0; k < f.vehicles.size(); ++k)
                            rps.vehicles[k] = ReplayVehicle{f.vehicles[k].id, f.vehicles[k].data, f.vehicles[k].body};
                    }
                    std::memcpy(rps.prev_vp, fp.view_proj, sizeof rps.prev_vp);
                    rps.prev_frame = frames;
                }
                if (present_log && !f.vehicles.empty()) {   // sixty R5
                    const float* pc = LiveScene::player_car(f);
                    if (!pc) pc = f.vehicles.front().body.r[3];
                    std::fprintf(present_log, "%llu %.4f %zu %.4f %.4f %.4f %.4f %.4f %.4f %.4f %d\n", (unsigned long long)now, x, f.tick, double(f.alpha),
                                 double(f.cam.m.r[3][0]), double(f.cam.m.r[3][1]), double(f.cam.m.r[3][2]), double(pc[0]), double(pc[1]), double(pc[2]),
                                 sixty_kind);
                }
                if (present_cars.on() && !f.split)   // the drawn race cars within 60 m (log only)
                    present_cars.frame(std::uint64_t(frames), now, x, f.tick, sixty_kind, f.vehicles, f.cam.m, fp.view_proj, w, h);
                HudProjection hp;
                std::memcpy(hp.view_proj, fp.view_proj, sizeof hp.view_proj);
                hp.vehicles = &f.vehicles;
                const std::uint64_t h0 = vsplit.on ? b3live::now_ns() : 0;
                const std::size_t nworld = items.size();
                b3perf::Scope hud_scope(b3perf::kDlHud);
                const std::uint64_t lf_h0 = lf_split ? b3live::now_ns() : 0;   // labels, HUD join, HUD ahead
                driver_labels_list(ls, driver_labels, *dev, f, fp.view_proj, float(w) / float(h > 0 ? h : 1), items, h, w);
                const std::uint64_t lf_h1 = lf_split ? b3live::now_ns() : 0;
                if (lf_split) b3live::loop_phase_add(b3live::kLpPostLabels, lf_h1 - lf_h0);
                ls.view.hud_carousel = f.carousel; ls.view.hud_tick = f.tick;
                if (rp_kind == 2) {   // the reprojected frame's HUD (B3NATIVE_REPROJ_HUD_ADOPT)
                    const std::uint64_t a0 = ls.view.prep_stats.ahead_adopted, b0 = ls.view.prep_stats.rt_hud_builds, t0 = b3live::now_ns();
                    if (reproj_hud_adopt && ls.view.hud_ahead_of(f.hud) &&
                        ls.view.hud_stale(f.hud, float(w) / float(h > 0 ? h : 1), h, w, false)) {   // (only the build made for this HUD: never one kept for the next tick frame)
                        b3rmark::M rm_arm(b3rmark::kLoopHudArm);
                        ls.view.hud_prep_arm(f.hud, ls.feed.models().hud.textures, float(w) / float(h > 0 ? h : 1), h, w);
                    }
                    {
                        b3rmark::M rm_join(b3rmark::kLoopHudJoin);
                        b3live::SyncTag stag("HUD");
                        ls.view.hud_list(*dev, f.hud, ls.feed.models().hud.textures, float(w) / float(h > 0 ? h : 1), items, h, w, &hp);
                    }
                    ++rph.frames;
                    rph.adopted += ls.view.prep_stats.ahead_adopted - a0;
                    rph.built += ls.view.prep_stats.rt_hud_builds - b0;
                    rph.ns += b3live::now_ns() - t0;
                    if (rph.frames % 600 == 0) {
                        std::printf("[b3live] WP-L reprojected frames' HUD (B3NATIVE_REPROJ_HUD_ADOPT %d): %llu frames: %llu adopted the worker's build, "
                                    "%llu built here; HUD %.3f ms a frame (arm + list); WP-M frame interpolation (B3NATIVE_REPROJ_LIGHT %d): %llu "
                                    "motion-only %.3f ms a frame, %llu full %.3f ms a frame\n", reproj_hud_adopt ? 1 : 0, (unsigned long long)rph.frames,
                                    (unsigned long long)rph.adopted, (unsigned long long)rph.built, double(rph.ns) * 1e-6 / double(rph.frames),
                                    reproj_light ? 1 : 0, (unsigned long long)rph.light, rph.light ? double(rph.light_ns) * 1e-6 / double(rph.light) : 0.0,
                                    (unsigned long long)rph.full, rph.full ? double(rph.full_ns) * 1e-6 / double(rph.full) : 0.0);
                        std::fflush(stdout);
                    }
                } else {
                    b3rmark::M rm_join(b3rmark::kLoopHudJoin);
                    b3live::SyncTag stag("HUD");
                    ls.view.hud_list(*dev, f.hud, ls.feed.models().hud.textures, float(w) / float(h > 0 ? h : 1), items, h, w, &hp);
                }
                hud_scope.end();
                const std::uint64_t lf_h2 = lf_split ? b3live::now_ns() : 0;
                if (lf_split) b3live::loop_phase_add(b3live::kLpHudJoin, lf_h2 - lf_h1);
                {   // view.h hud_ahead: the next tick frame's HUD built on the worker meanwhile
                    const std::size_t nt = ls.view.hud_ahead_target(f.tick);
                    b3rmark::M rm_next(b3rmark::kLoopHudNext);
                    b3live::SyncTag stag("HUD ahead");
                    // view.h hud_tex_race: the texture map's new keys to the worker's CPU half first (after this
                    // frame's static part and HUD; nothing unless the map grew)
                    if (ls.view.hud_tex_race && !ls.feed.empty()) ls.view.hud_tex_prep_scan(*dev, ls.feed.models().hud.textures);
                    if (!ls.feed.empty() && nt >= ls.feed.first() && nt <= ls.feed.last())
                        ls.view.hud_prefetch(*dev, ls.feed.at(nt).hud, ls.feed.models().hud.textures, float(w) / float(h > 0 ? h : 1), h, w);
                }
                if (lf_split) b3live::loop_phase_add(b3live::kLpHudAhead, b3live::now_ns() - lf_h2);
                vsplit.frame(ls.view, vsplit.on ? b3live::now_ns() - h0 : 0, items, nworld, rp_kind == 2 ? -1 : sixty_kind,
                             head ? head->size() : 0);   // natfps R4
            }
        }
        if (ahead.state == 2) {   // the frame made ahead was this pass's (taken by its draw_list) or not drawn
            ls.view.arm_settle();
            ahead.state = 0;
            if (!drawn) f = Frame{};
        }
        rm_loop.to(b3rmark::kLoopTail);   // the list's end (front end, overlays, banners) to draw_frame
        if (lf_split || t60pt.on) lf_tail0 = b3live::now_ns();   // RACE-60 crash windows (the row's ovl)
        if (!drawn) b3rmark::g_kind = 0;
        {   // first-use work landing in race passes. A HUD texture burst (View::hud_textures grew by 20 or more over a
            // run of race passes with no gap of 15 passes without growth: one line at the run's end) and each spark
            struct FirstUse {
                std::uint64_t prev_ns = 0, grows = 0, max_ns = 0, lines = 0;
                std::size_t hud = 0, burst = 0, passes = 0, quiet = 0, tick0 = 0;
                // the decode timer and the view's creates at the burst's start (the line's own share)
                std::uint64_t dec0 = 0, dns0 = 0, mk0 = 0, mkns0 = 0, mksync0 = 0;
            };
            static FirstUse fu;
            const std::uint64_t fu_now = b3live::now_ns();
            const std::uint64_t pass_ns = fu.prev_ns && fu_now > fu.prev_ns ? fu_now - fu.prev_ns : 0;
            const std::size_t hud_n = ls.view.hud_textures.size();
            const std::uint64_t grows = ls.view.effects.spark_grows();
            const std::size_t fu_tick = ls.feed.empty() ? 0 : ls.feed.last();
            if (drawn && fu.prev_ns) {
                if (hud_n > fu.hud) {
                    if (fu.burst == 0) {
                        fu.tick0 = fu_tick; fu.max_ns = 0; fu.passes = 0;
                        const b3live::hud_prewarm::Timer& tm = b3live::hud_prewarm::timer();
                        fu.dec0 = tm.decoded.load(std::memory_order_relaxed);
                        fu.dns0 = tm.ns.load(std::memory_order_relaxed);
                        fu.mk0 = ls.view.hud_make_stats.n;
                        fu.mkns0 = ls.view.hud_make_stats.ns;
                        fu.mksync0 = ls.view.hud_make_stats.sync_ns;
                    }
                    fu.burst += hud_n - fu.hud;
                    fu.quiet = 0;
                }
                if (fu.burst) {
                    ++fu.passes;
                    fu.max_ns = std::max(fu.max_ns, pass_ns);
                    if (hud_n <= fu.hud && ++fu.quiet >= 15) {
                        if (fu.burst >= 20 && fu.lines < 40) {
                            ++fu.lines;
                            const b3live::hud_prewarm::Timer& tm = b3live::hud_prewarm::timer();
                            std::printf("[b3live] FIRST-USE: HUD texture burst: %zu new HUD textures over %zu race passes from tick %zu to %zu (now %zu), "
                                        "longest pass interval %.1f ms; %llu decoded new (%.1f ms on the feed's decoding thread), %llu made on the "
                                        "view (%.1f ms, %.1f ms pipe sync waits)\n", fu.burst, fu.passes, fu.tick0, fu_tick, hud_n, double(fu.max_ns) / 1e6,
                                        static_cast<unsigned long long>(tm.decoded.load(std::memory_order_relaxed) - fu.dec0),
                                        double(tm.ns.load(std::memory_order_relaxed) - fu.dns0) / 1e6,
                                        static_cast<unsigned long long>(ls.view.hud_make_stats.n - fu.mk0), double(ls.view.hud_make_stats.ns - fu.mkns0) / 1e6,
                                        double(ls.view.hud_make_stats.sync_ns - fu.mksync0) / 1e6);
                            std::fflush(stdout);
                            ls.fu_keys_burst = true;   // B3NATIVE_HUD_KEYS_SAVE: the file merged now
                        }
                        fu.burst = 0;
                        fu.quiet = 0;
                    }
                }
                if (grows > fu.grows && fu.lines < 40) {
                    ++fu.lines;
                    std::printf("[b3live] FIRST-USE: spark buffer grow in a race pass (tick %zu; %llu grows since the start), pass interval %.1f ms\n",
                                fu_tick, static_cast<unsigned long long>(grows), double(pass_ns) / 1e6);
                    std::fflush(stdout);
                }
            } else if (!drawn) {
                fu.burst = 0;   // (a load / the menus: a new race's textures count from its first pass)
            }
            fu.hud = hud_n;
            fu.grows = grows;
            fu.prev_ns = fu_now;
        }
        {   // FIRST-USE F1 / F2 (b3live/hud_prewarm.h; B3NATIVE_HUD_WARM_LOAD / B3NATIVE_HUD_KEYS_CACHE, default 0:
            // nothing here).
            namespace hp = b3live::hud_prewarm;
            struct FuKeys {
                std::unordered_set<std::uint64_t> race;
                std::unordered_set<std::uint64_t> other;   // keys made outside race passes since the last View::clear
                std::size_t saved = 0, view_n = 0;
                bool loaded = false, was_drawn = false;
                std::uint64_t made = 0, ns = 0, sync_ns = 0, passes = 0, busy = 0;
                std::uint64_t race_passes = 0, low_mem = 0;   // race passes (KEYS_SAVE's every 600), warm passes skipped low
                std::atomic<bool> writing{false};             // a keys write on its thread
                bool end_pending = false;                     // a race end's merge waiting for that write
            };
            static FuKeys fk;
            const bool keys = hp::keys_on(), warm = hp::warm_load();
            if ((keys || warm) && !fk.loaded) {
                fk.loaded = true;
                if (keys) {
                    std::vector<hp::Entry> v = hp::load_file(hp::keys_path());
                    for (const hp::Entry& e : v) fk.race.insert(e.key);
                    hp::State& st = hp::state();
                    {
                        std::lock_guard<std::mutex> l(st.mu);
                        st.guest = std::move(v);
                        st.n_file.store(std::uint32_t(st.guest.size()), std::memory_order_relaxed);
                    }
                    fk.saved = fk.race.size();
                    std::printf("[b3live] FIRST-USE F2 HUD keys file (B3NATIVE_HUD_KEYS_CACHE 1): %u textures from %s; their rasters grabbed and "
                                "decoded while no race is drawn (the front end, loading screens)\n", st.n_file.load(),
                                hp::keys_path().empty() ? "(no file: B3NATIVE_HUD_KEYS_FILE unset)" : hp::keys_path().c_str());
                    std::fflush(stdout);
                }
            }
            if (keys) hp::state().armed.store(!drawn, std::memory_order_relaxed);
            if (keys || warm) {
                // race keys: those first made in a race pass; keys made in other passes (front end, loading screen)
                // kept apart so a later race pass does not take them in (the map holds both until View::clear)
                const std::size_t hn = ls.view.hud_textures.size();
                if (hn < fk.view_n) fk.other.clear();   // View::clear ran (a route load)
                if (hn != fk.view_n)
                    for (const auto& kv : ls.view.hud_textures) {
                        if (drawn) { if (!fk.other.count(kv.first)) fk.race.insert(kv.first); }
                        else if (!fk.race.count(kv.first)) fk.other.insert(kv.first);
                    }
                fk.view_n = hn;
                // B3NATIVE_HUD_KEYS_SAVE=1: also merged mid-race (a burst line printed, or every 600 race passes) while
                // the race keys grew
                const bool ksave = keys && hp::keys_save();
                bool mid = false;
                if (ksave && drawn) {
                    ++fk.race_passes;
                    mid = ls.fu_keys_burst || fk.race_passes % 600 == 0;
                }
                ls.fu_keys_burst = false;
                // (a race's end that found a write still running: retried each pass until it goes)
                if (ksave && fk.was_drawn && !drawn && fk.writing.load(std::memory_order_acquire)) fk.end_pending = true;
                if (keys && ((fk.was_drawn && !drawn) || mid || fk.end_pending) && fk.race.size() != fk.saved &&
                    !(ksave && fk.writing.load(std::memory_order_acquire))) {   // a race's passes ended (or R5's mid-race point)
                    std::vector<hp::Entry> have;
                    const auto& m = ls.feed.models().hud.textures;
                    for (const std::uint64_t k : fk.race) {
                        const auto it = m.find(k);
                        if (it == m.end() || !it->second || !it->second->ok || it->second->content == 0) continue;
                        hp::Entry e;
                        e.key = k;
                        e.content = it->second->content;
                        e.raster = it->second->raster;
                        e.palette = it->second->palette;
                        have.push_back(e);
                    }
                    if (ksave) {   // the write (28-73 ms on the Vita) on its own thread
                        fk.saved = fk.race.size();
                        fk.end_pending = false;
                        fk.writing.store(true, std::memory_order_release);
                        const std::size_t known = fk.race.size();
                        const bool at_mid = mid;
                        std::thread([have = std::move(have), known, at_mid] {
                            const std::uint64_t w0 = b3live::now_ns();
                            const std::size_t n = hp::save_file(hp::keys_path(), have, true);
                            hp::State& st = hp::state();
                            std::printf("[b3live] DRIVE-DIPS R5 HUD keys save (B3NATIVE_HUD_KEYS_SAVE 1, %s): %zu race textures known, %zu written "
                                        "to the file (%s, %.1f ms on its own thread; 0: no new one); since the start %u grabbed by the game thread, "
                                        "%u decoded ahead, %u dropped\n", at_mid ? "mid-race" : "the race's end", known, n, hp::keys_path().c_str(),
                                        double(b3live::now_ns() - w0) / 1e6, st.n_grabbed.load(), st.n_decoded.load(), st.n_dropped.load());
                            std::fflush(stdout);
                            fk.writing.store(false, std::memory_order_release);
                        }).detach();
                        have.clear();
                    }
                    if (!ksave) {
                    const std::uint64_t w0 = b3live::now_ns();
                    const std::size_t n = hp::save_file(hp::keys_path(), have);
                    fk.saved = fk.race.size();
                    hp::State& st = hp::state();
                    std::printf("[b3live] FIRST-USE F2 HUD keys: %zu race textures known, %zu written to the file (%s, %.1f ms; 0: no new one); "
                                "since the start %u grabbed by the game thread (%.1f ms), %u decoded ahead (%.1f ms), %u dropped\n", fk.race.size(), n,
                                hp::keys_path().c_str(), double(b3live::now_ns() - w0) / 1e6, st.n_grabbed.load(), double(st.grab_ns.load()) / 1e6,
                                st.n_decoded.load(), double(st.prewarm_ns.load()) / 1e6, st.n_dropped.load());
                    std::fflush(stdout);
                    }
                }
                if (warm && ls.fu_hud_warm) {
                    if (drawn) {   // the race's first pass: the warm's line
                        std::size_t miss = 0;
                        const auto& m = ls.feed.models().hud.textures;
                        for (const std::uint64_t k : fk.race) {
                            const auto it = m.find(k);
                            if (it != m.end() && it->second && it->second->ok && ls.view.hud_textures.find(k) == ls.view.hud_textures.end()) ++miss;
                        }
                        std::printf("[b3live] FIRST-USE F1 HUD warm at the load (B3NATIVE_HUD_WARM_LOAD 1): %llu textures made on the loading screen "
                                    "over %llu passes (%.1f ms, %.1f ms pipe sync waits; %llu passes a HUD build was on the worker); %zu race keys known, "
                                    "%zu decoded and not made yet at the race's first pass\n", static_cast<unsigned long long>(fk.made),
                                    static_cast<unsigned long long>(fk.passes), double(fk.ns) / 1e6, double(fk.sync_ns) / 1e6,
                                    static_cast<unsigned long long>(fk.busy), fk.race.size(), miss);
                        std::fflush(stdout);
                        ls.fu_hud_warm = false;
                        fk.made = fk.ns = fk.sync_ns = fk.passes = fk.busy = 0;
                    } else if (!fk.race.empty() && (hp::warm_n() == 0 && !hp::warm_early() ? true : [] {
                                   // B3NATIVE_HUD_WARM_LOAD_N / _EARLY: none made under B3NATIVE_HUD_WARM_FREE_MB free
#if defined(__vita__)
                                   SceKernelFreeMemorySizeInfo gm{};
                                   gm.size = sizeof gm;
                                   if (sceKernelGetFreeMemorySize(&gm) >= 0 &&
                                       static_cast<long long>(gm.size_user) < (static_cast<long long>(hp::warm_free_mb()) << 20)) {
                                       if (fk.low_mem++ < 20)
                                           std::printf("[b3live] DRIVE-DIPS R5 HUD warm: user memory free %lld KB under %d MB: none made this pass\n",
                                                       static_cast<long long>(gm.size_user) / 1024, hp::warm_free_mb());
                                       return false;
                                   }
#endif
                                   (void)fk;
                                   return true;
                               }())) {
                        const View::HudMakeStats m0 = ls.view.hud_make_stats;
                        const int r = ls.view.hud_warm_keys(*dev, ls.feed.models().hud.textures, fk.race, hp::warm_n() > 0 ? hp::warm_n() : 8);
                        ++fk.passes;
                        if (r < 0) ++fk.busy;
                        else fk.made += std::uint64_t(r);
                        fk.ns += ls.view.hud_make_stats.ns - m0.ns;
                        fk.sync_ns += ls.view.hud_make_stats.sync_ns - m0.sync_ns;
                        fk.view_n = ls.view.hud_textures.size();   // (made here: not a race pass's)
                    }
                }
            }
            fk.was_drawn = drawn;
        }
        b3live::fe_cores::note(!drawn);   // b3live/fe_cores.h: the workers' front-end cores
        if (npad.enabled()) photo.set_scene(drawn && !f.split && f.cam.valid && !pc_page.active());   // photo mode: a race picture
        GarageCam::instance().set_blocked(pc_page.active() || photo.active());   // the stick is the page's / photo mode's then
        OrbitCam::instance().set_blocked(pc_page.active() || photo.active());
        bool frontend = false;
        if (!drawn && ls.feed.state() == LiveFeed::State::kSynced && !ls.feed.empty()) {
            // front end, loading screens, results after the race view: the 2D of the tick the display clock is at (the
            // same delay as a race)
            double x = display_x(clock, ls.feed, o, delay, now);
            if (const long hold = ls.hold_before_race(); hold >= 0) x = std::min(x, double(hold));
            const std::size_t fe_clock_tick =
                std::size_t(std::floor(std::clamp(x, double(ls.feed.first()), double(ls.feed.last()))));
            if (fe_adopt.on) x = fe_adopt.pick(ls, x, fe_clock_tick);   // the tick the worker built, not the render thread
            ls.feed.note_shown(x);
            frontend = ls.frontend_frame(x, f);
            // the page covers the front end's whole picture: its 2D not built (the pass stays a front-end pass)
            const bool fe_hidden = frontend && page_hide_fe && f.fe_car == 0 && pc_page.opaque();
            if (fe_hidden != fe_hidden_was) {
                fe_hidden_was = fe_hidden;
                if (fe_hidden) ++fe_hidden_runs;
                if (fe_hidden_runs <= 20)
                    std::printf("[b3live] SET-30 F2 PAGE_HIDE_FE: %s (run %llu, %llu passes hidden in all)\n",
                                fe_hidden ? "the front end hidden under the page" : "the front end drawn again", (unsigned long long)fe_hidden_runs,
                                (unsigned long long)fe_hidden_passes);
            }
            if (fe_hidden) {
                ++fe_hidden_passes;
                frontend_params(fp);   // (View::frontend_frame's frame model for a page without a car)
                fp.sun_sprites.clear();
                fp.blur = b3gfx::FrameParams::RadialBlur{};
            } else if (frontend) {
                const float fa = float(w) / float(h > 0 ? h : 1);
                b3live::fe_cores::note_globe(f.hud && !f.hud->globes.empty());   // MENU-30 G5 (B3NATIVE_FE_PREP_AWAY; off: nothing)
                if (ls.fe_entry_due && !b3live::route_hint::state().loading.load(std::memory_order_relaxed)) {
                    ls.fe_entry_due = false;
                    ls.census_mark("FE entry ", ls.view.route);
                    ls.mret_fe_entry();
                }
                ls.view.hud_upload_late_begin();   // MENU-30 U1
                fe_prep_arm(ls, f, fa, h, w);   // this tick's 2D taken from the worker's build made ahead
                ls.view.frontend_frame(*dev, f, ls.feed.models().heads, ls.feed.models().hud.textures, fa, w, h, fp, items);
                fe_prep_next(ls, *dev, f, fa, h, w, fe_adopt.on ? fe_adopt.target(f.tick, fe_clock_tick) : ~std::size_t{0});
                ls.view.hud_upload_late_end(*dev);   // the 2D's copy, the next build already on the worker
                if (room_ahead && !ls.route_pending()) {   // B3NATIVE_ROOM_AHEAD: the car pages' showroom read and decoded on a worker beforehand
                    const Tick& rt = ls.feed.at(std::min<std::size_t>(f.tick, ls.feed.last()));
                    // (the front end's static track: not the race route loaded, whose results pages show its
                    // fingerprint)
                    const bool cleared_race = rt.route_size == ls.f2_cleared_size && rt.route_units == ls.f2_cleared_units;   // MEMSOAK
                    if (rt.route_size != 0 && rt.route_units > 0 && !(rt.route_size == ls.view.route_size && rt.route_units == ls.view.route_units)) {
                        if (!cleared_race) {
                            ls.view.room_prefetch(dev.get(), rt.route_size, rt.route_units);
                        } else if (ls.f2_room_skipped++ == 0) {
                            std::printf("[b3live] MEMSOAK F2: no showroom prefetch of the cleared race track (fingerprint %u / %d): the "
                                        "loading screen's and results pages' fingerprint, not the front end's\n",
                                        unsigned(rt.route_size), rt.route_units);
                            std::fflush(stdout);
                        }
                    }
                }
            }
        }
        if (!frontend) b3live::fe_cores::note_globe(false);   // no front-end frame, no globes
        if (o.native_pad) {   // menumouse.h: the mouse against the frame on screen; the cursor; typed text
            MenuMouse& mm = MenuMouse::instance();
            const double now_s = double(SDL_GetTicks()) / 1000.0;
            if (mm.pending()) {
                MenuTargets mt;
                if ((drawn || frontend) && f.hud && ls.view.hud_pieces_frame == f.hud && !ls.feed.empty()) {
                    const auto& rec = ls.feed.at(std::min<std::size_t>(f.tick, ls.feed.last())).menu;
                    mt = menu_targets_of(*f.hud, ls.view.hud_draw_pieces, rec.get(), ls.feed.models().hud.textures);
                    mt.car = frontend && f.fe_car != 0 && GarageCam::instance().enabled();   // a drag turns the view
                }
                mm.frame(mt, pc_page.active(), now_s);
            }
            const bool cursor = !photo_on && mm.cursor_wanted(now_s);   // (photo mode: none, the mouse looks)
            if (cursor != cursor_shown) {
                if (cursor) SDL_ShowCursor();
                else SDL_HideCursor();
                cursor_shown = cursor;
            }
            npad.sync_text_input(win);
        }
        race_log.frame(ls, drawn, drawn ? ls.feed.at(f.tick).poll : 0u);
        if (boot_hold.on) {   // the boot hold (above the loop)
            const std::uint64_t t = b3live::now_ns();
            if (!boot_hold.t0) boot_hold.t0 = t;
            const std::uint64_t band0 = b3live::boot_screen::band_from().load(std::memory_order_acquire);
            const std::uint64_t vb = ls.feed.empty() ? 0
                                   : ls.feed.at(drawn || frontend ? std::min<std::size_t>(f.tick, ls.feed.last()) : ls.feed.last()).vblank;
            // (vb is the shown tick's only with 2D; else the newest tick's, which runs ahead of the shown one: that
            // alone releases only after 2 s, a safety valve, so the empty grey frame never comes before the band)
            if (!(band0 && vb >= band0) || drawn || frontend) boot_hold.past_ns = 0;
            else if (!boot_hold.past_ns) boot_hold.past_ns = t;
            const char* why = band0 && vb >= band0 && (drawn || frontend) ? "the game's LOADING band drawn"
                            : boot_hold.past_ns && t - boot_hold.past_ns > 2000000000ull ? "the game 2 s past its LOADING band's start with no 2D"
                            : drawn ? "a race frame"
                            : ls.feed.state() == LiveFeed::State::kEnded ? "the feed ended"
                            : close_deadline || !running ? "the window closing"
                            : pc_page.active() ? "the PC SETTINGS page"
                            : shot_pending || report_pending ? "a shot / report"
                            : t - boot_hold.t0 > 30000000000ull ? "30 s without the band"
                            : nullptr;
            if (why) {
                boot_hold.on = false;
                std::printf("[b3live] BOOT-3 boot hold released: %s (tick VBlank %llu, the band from VBlank %llu; %llu passes not shown in %.0f ms)\n",
                            why, static_cast<unsigned long long>(vb), static_cast<unsigned long long>(band0),
                            static_cast<unsigned long long>(boot_hold.passes), double(t - boot_hold.t0) * 1e-6);
                std::fflush(stdout);
                if (boot_hold.held && loop_stage == 0) sl.enter("first frame draw");
            } else {
                if (!boot_hold.held) {
                    boot_hold.held = true;
                    if (loop_stage == 0) sl.enter("boot hold (BOOT-3: the splash until the game's LOADING band)");
                }
                ++boot_hold.passes;
                if (event_wake) tick_event.wait(tick_seen, 1000);   // a new tick, 1 ms at most (as the other waits)
                else SDL_Delay(1);
                continue;
            }
        }
        if (!drawn && !frontend) {   // no feed yet, or no 2D: an empty frame
            b3gfx::mat4_identity(fp.view_proj);
            fp.clear[0] = fp.clear[1] = fp.clear[2] = 0.02f;
        }
        if (fps_view != fps_logged) {
            std::printf("[b3live] FPS counter %s\n", fps_view == FpsView::kOff ? "off" : fps_view == FpsView::kMinimal ? "minimal" : fps_view == FpsView::kStandard ? "standard" : "detailed");
            std::fflush(stdout);
            fps_logged = fps_view;
        }
        const bool fps_on = fps_view != FpsView::kOff;
        if (fps_on) {   // the latency line; the render size and MSAA; the limit is the graph's target
            fps_info.latency_ms = lat_ema >= 0 ? float(lat_ema) : -1.0f;
            fps_info.width = w;
            fps_info.height = h;
            fps_info.msaa = dev->msaa();
            fps_info.target_fps = max_fps > 0 ? float(max_fps) : 60.0f;
        }
        // the code mods' 2D of the tick on screen, after the game's HUD, under the page (not in photo mode)
        if (!photo_drawn && !ls.feed.empty()) {
            const std::size_t ti = drawn || frontend ? std::min<std::size_t>(f.tick, ls.feed.last()) : ls.feed.last();
            if (const auto& mo = ls.feed.at(ti).mod_overlay) ModOverlay::instance().draw_list(*dev, w, h, *mo, items);
        }
        if (pc_page.active() && !ls.feed.empty()) {   // the page over everything (the 640 x 448 box, as the 2D)
            const std::uint64_t ui_t0 = b3live::now_ns();
            ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
            ls.view.host_ui_list(*dev, pc_page.ui(ls.feed.at(ls.feed.last()).host_fonts, ls.feed.models().hud.textures),
                                 float(w) / float(h > 0 ? h : 1), items, h, w);
            // B3NATIVE_PCPAGE_PULSE_SPLIT: the focus bar and the quads after it, in order (null: not split)
            ls.view.host_ui_list(*dev, pc_page.ui_part(1), float(w) / float(h > 0 ? h : 1), items, h, w, 2);
            ls.view.host_ui_list(*dev, pc_page.ui_part(2), float(w) / float(h > 0 ? h : 1), items, h, w, 3);
            pass_clock.ui_ns += b3live::now_ns() - ui_t0;
        }
        // racetime.h: the track page's DAY / NIGHT label of the tick on screen
        if (!pc_page.active() && !photo_drawn && !ls.feed.empty()) {
            const std::size_t ti = drawn || frontend ? std::min<std::size_t>(f.tick, ls.feed.last()) : ls.feed.last();
            if (const HostRaceTime& rt = ls.feed.at(ti).race_time; rt.label_opacity) {
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, race_time_ui(race_label, ls, pc_page, rt), float(w) / float(h > 0 ? h : 1), items, h, w);
            }
        }
        // racetime.h: the REPLAY prompt on a results page of the tick on screen
        if (!pc_page.active() && !photo_drawn && !ls.feed.empty()) {
            const std::size_t ti = drawn || frontend ? std::min<std::size_t>(f.tick, ls.feed.last()) : ls.feed.last();
            if (ls.feed.at(ti).replay == 1) {
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, replay_prompt_ui(replay_prompt, ls, pc_page, true), float(w) / float(h > 0 ? h : 1), items, h, w);
            }
        }
        // paintsel.h: the PAINT prompt on SELECT CAR of the tick on screen
        if (!pc_page.active() && !photo_drawn && !ls.feed.empty()) {
            const std::size_t ti = drawn || frontend ? std::min<std::size_t>(f.tick, ls.feed.last()) : ls.feed.last();
            if (const HostPaintSel& ps = ls.feed.at(ti).paint_sel; ps.opacity) {
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, paint_sel_ui(paint_prompt, ls, pc_page, ps), float(w) / float(h > 0 ? h : 1), items, h, w);
            }
        }
        // racetime.h: TIMED ELIMINATION's countdown of the tick on screen
        if (!pc_page.active() && !photo_drawn && !ls.feed.empty()) {
            const std::size_t ti = drawn || frontend ? std::min<std::size_t>(f.tick, ls.feed.last()) : ls.feed.last();
            if (const int sec = ls.feed.at(ti).elim_timer.seconds; sec >= 0) {
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, elim_countdown.ui(ls.feed.at(ls.feed.last()).host_fonts, ls.feed.models().hud.textures,
                                                             ls.feed.at(ti).elim_timer, pc_page.ui_language()),
                                     float(w) / float(h > 0 ? h : 1), items, h, w);
            }
        }
        // racetime.h: the manual gearbox's gear of the tick on screen
        if (!pc_page.active() && !photo_drawn && !ls.feed.empty()) {
            const std::size_t ti = drawn || frontend ? std::min<std::size_t>(f.tick, ls.feed.last()) : ls.feed.last();
            if (const HostGear& gt = ls.feed.at(ti).gear; gt.gear >= -1) {
                ls.view.host_ui_hud_textures = &ls.feed.models().hud.textures;
                ls.view.host_ui_list(*dev, gear_indicator.ui(ls.feed.at(ls.feed.last()).host_fonts, ls.feed.models().hud.textures, gt,
                                                             pc_page.ui_language()),
                                     float(w) / float(h > 0 ? h : 1), items, h, w);
            }
        }
        // the video skip hint of the tick on screen (its opacity from the game), with the device in use
        if (skip_hint_setting && !pc_page.active() && !photo_drawn && !ls.feed.empty()) {
            const std::size_t ti = drawn || frontend ? std::min<std::size_t>(f.tick, ls.feed.last()) : ls.feed.last();
            if (const std::uint8_t op = ls.feed.at(ti).skip_hint) skip_hint.draw_list(*dev, w, h, float(op) / 255.0f, ls.view.prompt_device, items);
        }
        // the speedrun timer of the race tick on screen (not over the page, photo mode or split screen)
        if (drawn && !f.split && !photo_drawn && !pc_page.active() && !ls.feed.empty()) {
            const std::vector<speedrun::Row> rows = ls.speedrun_rows(pc_page.settings().speedrun_timer, std::min<std::size_t>(f.tick, ls.feed.last()));
            speedrun_panel.draw_list(*dev, w, h, rows, items);
        }
        auto banners = [&] {
            if (const std::uint32_t rs = ReplayCams::instance().label_serial(); rs != replay_bubble_serial) {   // replaycams
                replay_bubble_serial = rs;
                if (const std::string l = ReplayCams::instance().label(); !l.empty()) replay_bubble.show_bubble({l}, Notice::Tone::kNeutral, 3.0f);
            }
            if (replay_bubble.visible() && !PhotoMode::instance().active()) {
                const float rdt = replay_bubble_ns ? float(double(now - replay_bubble_ns) * 1e-9) : 0.0f;
                replay_bubble_ns = now;
                replay_bubble.draw_list(*dev, w, h, rdt, items);
            } else replay_bubble_ns = 0;
            if (notice.visible()) {   // safe mode's banner
                const float ndt = notice_ns ? float(double(now - notice_ns) * 1e-9) : 0.0f;
                notice_ns = now;
                notice.draw_list(*dev, w, h, ndt, items);
            }
            if (save_bubble.visible()) {   // the save notices' bubble
                const float bdt = save_bubble_ns ? float(double(now - save_bubble_ns) * 1e-9) : 0.0f;
                save_bubble_ns = now;
                save_bubble.draw_list(*dev, w, h, bdt, items);
            }
            if (!pc_page.active()) TuneConsole::instance().draw_list(*dev, w, h, items);   // the F9 overlay
            if (!pc_page.active()) CarLookPanel::instance().draw_list(*dev, w, h, items);
        };
        if (!photo_drawn) banners();   // (photo mode: after the F12 shot below, which takes the scene alone)
        if (!drawn) { B3PERF_SCOPE(kLimiter); SDL_Delay(frontend ? 1 : 5); }
        if (report_after >= 0 && double(b3live::now_ns() - report_t0) * 1e-9 >= report_after) {
            report_after = -1;
            report_pending = true;
        }
        if (report_pending) {   // test builds: F10
            report_pending = false;
            if (!report_job.valid()) {
                b3port::BugReportInput in;
                in.pref = b3io::user_dir();   // portable mode: b3port/user_dir.h
                const char* desk = SDL_GetUserFolder(SDL_FOLDER_DESKTOP);
                const char* docs = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
                in.out_dir = b3port::report_folder({desk ? std::filesystem::path(desk) : std::filesystem::path(),
                                                    docs ? std::filesystem::path(docs) : std::filesystem::path(), in.pref});
                in.system_info = b3port::system_info(gpu_desc, false);
                in.origin = "the game (F10)";
                std::printf("[b3live] F10: a bug report into %s\n", in.out_dir.string().c_str());
                std::fflush(stdout);
                report_job = std::async(std::launch::async, [in] { return b3port::make_bug_report(in); });
                notice.show({"MAKING A BUG REPORT"}, 5.0f);
                notice_ns = 0;
            }
        }
        if (report_job.valid() && report_job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            const b3port::BugReportResult r = report_job.get();
            const std::string where = r.zip.parent_path().filename().string();
            std::printf("[b3live] bug report %s %s\n", r.ok ? "saved to" : "NOT written:", r.ok ? r.zip.string().c_str() : r.error.c_str());
            std::fflush(stdout);
            if (r.ok) notice.show({"BUG REPORT SAVED", r.zip.filename().string(), "IN " + where, "SEND IT WITH A FEW WORDS ON WHAT HAPPENED"}, 8.0f);
            else notice.show({"BUG REPORT FAILED", r.error}, 8.0f);
            notice_ns = 0;
        }
        if (const std::string alert = pc_page.save_alert(); !alert.empty()) {   // a save that could not be written
            std::printf("[b3live] notice: %s\n", alert.c_str());
            std::fflush(stdout);
            show_save_bubble(save_bubble, alert, pc_page.ui_language());   // a small bubble in the corner
            save_bubble_ns = 0;
        } else if (pc_page.save_busy() && !save_bubble.visible()) {   // the card being written (B3NATIVE_SAVE_BUBBLE_BUSY)
            show_save_bubble(save_bubble, "SAVING", pc_page.ui_language());
            save_bubble_ns = 0;
        }
        // window shots (for an unattended test runner): B3_WINDOW_SHOTS=<poll>,<poll>,... takes F12's shot once the
        // shown tick reaches each poll (scripted keys never reach the window's own keys); unset: nothing
        static const std::vector<std::uint64_t> auto_shots = [] {
            std::vector<std::uint64_t> v;
            if (const char* e = std::getenv("B3_WINDOW_SHOTS"))
                for (const char* q = e; *q;) {
                    char* end = nullptr;
                    const unsigned long long x = std::strtoull(q, &end, 10);
                    if (end == q) break;
                    v.push_back(x);
                    q = *end == ',' ? end + 1 : end;
                }
            std::sort(v.begin(), v.end());
            return v;
        }();
        static std::size_t auto_shot_next = 0;
        if (auto_shot_next < auto_shots.size() && drawn && std::uint64_t(f.tick) >= auto_shots[auto_shot_next]) {
            shot_pending = true;
            while (auto_shot_next < auto_shots.size() && std::uint64_t(f.tick) >= auto_shots[auto_shot_next]) ++auto_shot_next;
            // (with the frame's conditions, so run-all-tests' night / rain runs can expect them)
            std::printf("[b3live] window shot at tick %llu (B3_WINDOW_SHOTS)%s%s\n", static_cast<unsigned long long>(f.tick),
                        ls.view.night_on(f) ? ", drawn at night" : "", ls.view.rain_on(f) ? ", drawn in the rain" : "");
        }
        // the boot frame (B3VITA_BOOT_FRAME, above the loop): the band's third drawn frame, offscreen as F12's
        if (boot_frame.on && frontend && !drawn && !photo_drawn && !pc_page.active() && !shot_pending && !notice.visible() &&
            !save_bubble.visible() && w > 0 && h > 0 && !ls.feed.empty() &&
            b3live::boot_screen::band_at(ls.feed.at(std::min<std::size_t>(f.tick, ls.feed.last())).vblank) && ++boot_frame.seen >= 3) {
            boot_frame.on = false;
            const std::uint64_t bt0 = b3live::now_ns();
            std::vector<std::uint8_t> px;
            dev->screenshot_begin();
            bool ok;
            if (head) {
                std::vector<b3gfx::DrawItem> joined;
                joined.reserve(head->size() + items.size());
                joined.insert(joined.end(), head->begin(), head->end());
                joined.insert(joined.end(), items.begin(), items.end());
                ok = dev->draw_offscreen(w, h, fp, joined, px);
            } else {
                ok = dev->draw_offscreen(w, h, fp, items, px);
            }
            dev->screenshot_end();
            const double draw_ms = double(b3live::now_ns() - bt0) * 1e-6;
            const std::size_t want = std::size_t(w) * std::size_t(h) * 4;
            if (!ok || px.size() != want) {
                std::printf("[b3live] BOOT-3 boot frame: NOT drawn offscreen (%s; %.0f ms): the kept one (if any) stays\n",
                            ok ? "a wrong size" : "the device refused", draw_ms);
                std::fflush(stdout);
            } else {
#if defined(__vita__)
                const std::string bdir = "ux0:data/burnout3/cache";
#else
                const std::string bdir = b3io::user_dir_slash().empty() ? std::string() : b3io::user_dir_slash() + "cache";
#endif
                const std::uint64_t vb = ls.feed.at(std::min<std::size_t>(f.tick, ls.feed.last())).vblank;
                const int bw = w, bh = h;
                shot_writers.emplace_back([bdir, bw, bh, vb, draw_ms, px = std::move(px)] {
                    namespace bs = b3live::boot_screen;
                    const std::uint64_t sum = bs::frame_fnv(px.data(), px.size());
                    const std::uint32_t hd[6] = {bs::kFrameMagic, bs::kFrameVersion, std::uint32_t(bw), std::uint32_t(bh), std::uint32_t(sum),
                                                 std::uint32_t(sum >> 32)};
                    const std::string path = bdir + "/" + bs::kFrameFile, tmp = path + ".tmp";
                    const char* what = nullptr;
                    if (bdir.empty()) {
                        what = "NOT written (no user folder)";
                    } else {
                        std::uint32_t old[6] = {};
                        if (std::FILE* fh = std::fopen(path.c_str(), "rb")) {
                            if (std::fread(old, 1, sizeof old, fh) != sizeof old) old[0] = 0;
                            std::fclose(fh);
                        }
                        if (std::memcmp(old, hd, sizeof hd) == 0) {
                            what = "the same as the kept one (not written)";
                        } else {
                            std::error_code ec;
                            std::filesystem::create_directories(bdir, ec);
                            bool wrote = false;
                            if (std::FILE* fh = std::fopen(tmp.c_str(), "wb")) {
                                wrote = std::fwrite(hd, 1, sizeof hd, fh) == sizeof hd && std::fwrite(px.data(), 1, px.size(), fh) == px.size();
                                wrote = std::fclose(fh) == 0 && wrote;
                            }
                            if (wrote) {
                                std::remove(path.c_str());   // (a rename does not replace a file on the Vita)
                                wrote = std::rename(tmp.c_str(), path.c_str()) == 0;
                            }
                            if (!wrote) std::remove(tmp.c_str());
                            what = wrote ? "written (the next start's B3VITA_SPLASH=2 shows it)" : "NOT written (a write failed)";
                        }
                    }
                    std::printf("[b3live] BOOT-3 boot frame: the band's frame at VBlank %llu, %dx%d, drawn offscreen in %.0f ms, FNV %016llx: %s %s\n",
                                static_cast<unsigned long long>(vb), bw, bh, draw_ms, static_cast<unsigned long long>(sum), path.c_str(), what);
                    std::fflush(stdout);
                });
            }
        }
        if (shot_pending && w > 0 && h > 0) {   // F12, the frame as shown at the window's size, written on a thread
            shot_pending = false;
            std::vector<std::uint8_t> px;
            dev->screenshot_begin();   // the shot's kept bloom from the window's; its targets released after
            bool ok;
            if (head) {   // the offscreen draw takes one list (the head in front: the frame's joined list)
                std::vector<b3gfx::DrawItem> joined;
                joined.reserve(head->size() + items.size());
                joined.insert(joined.end(), head->begin(), head->end());
                joined.insert(joined.end(), items.begin(), items.end());
                ok = dev->draw_offscreen(w, h, fp, joined, px);
            } else
                ok = drawn && f.split ? dev->draw_views_offscreen(w, h, views, sfp, items, px) : dev->draw_offscreen(w, h, fp, items, px);
            dev->screenshot_end();
            std::string dir;
            if (const std::string pref = b3io::user_dir_slash(); !pref.empty()) dir = pref + "screenshots";   // portable mode
            if (ok && !dir.empty()) {
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                const std::time_t t = std::time(nullptr);
                char stamp[32] = "shot";
                if (const std::tm* tm = std::localtime(&t)) std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", tm);
                std::string path = dir + "/Burnout3-" + stamp + ".png";
                const auto taken = [&](const std::string& p) {
                    return std::filesystem::exists(p, ec) || std::find(shot_names.begin(), shot_names.end(), p) != shot_names.end();
                };
                for (int n = 2; taken(path) && n < 1000; ++n) path = dir + "/Burnout3-" + stamp + "-" + std::to_string(n) + ".png";
                shot_names.push_back(path);
                if (shot_names.size() > 64) shot_names.erase(shot_names.begin());   // older ones are on disk by now
                const int sw = w, sh = h;
                auto res = std::make_shared<ShotResult>();
                res->name = std::filesystem::path(path).filename().string();
                shot_results.push_back(res);
                shot_writers.emplace_back([path, sw, sh, res, px = std::move(px)] {
                    const bool wrote = b3asset::write_png_rgba(path, sw, sh, px.data());
                    std::printf("[b3live] screenshot %s %s\n", wrote ? "saved to" : "NOT written:", path.c_str());
                    std::fflush(stdout);
                    res->state.store(wrote ? 1 : 2);
                });
            } else {
                notice.show({"SCREENSHOT FAILED"}, 1.5f);
                notice_ns = 0;
            }
        }
        for (auto it = shot_results.begin(); it != shot_results.end();) {   // F12's writes that finished
            const int st = (*it)->state.load();
            if (st == 0) { ++it; continue; }
            notice.show({st == 1 ? "SCREENSHOT SAVED" : "SCREENSHOT FAILED", (*it)->name}, 1.5f);
            notice_ns = 0;
            it = shot_results.erase(it);
        }
        if (photo_drawn) {   // photo mode: the banners and the help box over the picture, never in a screenshot
            banners();
            photo.draw_help(*dev, w, h, photo_dt, ls.view.prompt_device, ls.view.hud_size, items);
        }
        if (fps_on) {   // after the F12 shot, which never holds it
            FpsPanel::Rect nbox, *avoid = nullptr;
            float nb[4];
            if (notice.visible() && notice.box(w, h, nb)) { nbox = {nb[0], nb[1], nb[2], nb[3]}; avoid = &nbox; }
            else if (save_bubble.visible() && save_bubble.box(w, h, nb)) { nbox = {nb[0], nb[1], nb[2], nb[3]}; avoid = &nbox; }   // saveflow
            const bool photo_ui = photo_drawn && photo.ui() != PhotoUi::kHidden;
            fps_panel.draw_list(*dev, w, h, now, fps_view, fps_corner_in_photo(fps_corner, photo_ui), ls.view.hud_size, fps_info, avoid, drawn && !frontend && !photo_drawn && !f.split, items);
        }
        drawlist_scope.end();
        rm_loop.to(b3rmark::kLoopDrawFrame);
        const std::uint64_t cpu_ns = b3live::now_ns();   // perf
        if (bisect.on() && !bisect.done() && drawn && !f.split && !frontend) {   // this step's passes off
            const int s = bisect.step();
            const bool all = s == b3replay::PerfBisect::kAllOff;
            if (all || s == b3replay::PerfBisect::kSunShadows) fp.sun_shadow.on = false;
            if (all || s == b3replay::PerfBisect::kSurface) fp.surface.relief = fp.surface.sheen = fp.surface.ao = 0;
            if (all || s == b3replay::PerfBisect::kBloom) fp.bloom.on = false;
            if (all || s == b3replay::PerfBisect::kBoostBlur) fp.blur.amount = fp.dblur.amount = 0;
            if (all || s == b3replay::PerfBisect::kSunCorona) { fp.sun_sprites.clear(); fp.sun_occlusion = false; }
            if (all || s == b3replay::PerfBisect::kPostGame) fp.post_game = true;
        }
        // the frame's display VBlank (a paced race frame's, the front end's steady cadence; else none)
        {   // clock.h spans; native B3NATIVE_CATCHUP: a line every 600 clock steps that saw records of 2-4 steps
            static std::uint64_t span_line_at = 0;
            if (clock.span_steps >= span_line_at + 600) {
                span_line_at = clock.span_steps;
                std::printf("[b3live] CATCHUP clock: %llu frames with records of 2-4 steps in the window (%llu at such a record), "
                            "step rate %.2f/s, record rate now %.2f/s, margin %.1f ms\n", (unsigned long long)clock.span_steps,
                            (unsigned long long)clock.span_records_shown, clock.step_rate, clock.rate, clock.margin_ms);
                std::fflush(stdout);
            }
        }
#if defined(__vita__)
        if (!frc.env_set && frames % 30 == 0 && PcPage::instance().loaded())   // the Vita's FRAME RATE row (live)
            frc.set_mode(b3replay::FrameRateCtl::from_setting(PcPage::instance().settings().vita_frame_rate), frames);
#endif
        if (crash30 > 0 || frc.used) {   // CRASH30 / FRAMERATE: this frame in the 30 hold
            const bool race_frame = drawn && !f.split && !photo_drawn;
            const bool c30 = crash30 > 0 && race_frame && f.crash.crash_mode == 1 &&
                             (crash30 == 1 || b3live::audio_scene::crash().load(std::memory_order_relaxed));
            if (crash30 > 0 && c30 != crash30_c30) {
                crash30_c30 = c30;
                if (++crash30_switches <= 40)
                    std::printf("[b3live] CRASH30 (B3NATIVE_CRASH30 %d): %s at frame %llu (%llu frames held so far)\n", crash30,
                                c30 ? "on: 2-VBlank hold, the clock's x" : "off: the 60 mode", (unsigned long long)frames,
                                (unsigned long long)crash30_frames);
            }
            double gpu_p90 = 0;   // FRAMERATE Auto: the GPU's busy p90 (the pipe's copy while it is active: no sync)
            std::uint64_t pft = 0, pfo = 0, pfv = 0;
            if (race_frame && frc.mode == b3replay::FrameRateCtl::kAuto) {
                if (render_pipe && render_pipe->active()) gpu_p90 = render_pipe->gpu_p90_ms();
                else if (b3gfx::Device::DisplayInfo gdi; dev->display_info(gdi)) gpu_p90 = gdi.gpu_p90_ms;
                if (render_pipe) render_pipe->flips(pft, pfo, pfv);
            }
            double frc_own_ms = 0, frc_game_ms = 0;   // B3NATIVE_FRAMERATE_LOAD: the loop's own ms a pass
            if (frc.load > 0 && race_frame && frc.mode == b3replay::FrameRateCtl::kAuto) {
                frc_own_ms = double(pass_clock.last_own_ns) * 1e-6;
                frc_game_ms = b3replay::FrameRateCtl::game_load_ms(now);
            }
            crash30_on = frc.frame(race_frame, now, frames, c30, clock.sched_on && clock.spans_now, gpu_p90, pft, pfo, frc_own_ms, frc_game_ms,
                                   race_frame && f.crash.crash_mode == 1);   // Crash Mode keeps _LATE
            if (crash30_on) ++crash30_frames;
            if (frc.cad45 != cad45_set) dev->set_cadence45(cad45_set = frc.cad45);
        }
        frc.summary(frames);
        if (fe_hold > 1 || crash30 > 0 || frc.used) {   // B3NATIVE_FE_HOLD: the front end's hold on
            const int want = std::max(fe_hold > 1 && frontend && !drawn ? fe_hold : 0, crash30_on ? 2 : 0);
            if (want != fe_hold_set) {
                dev->set_front_hold(want);
                fe_hold_set = want;
                if (++fe_hold_switches <= 20)
                    std::printf("[b3live] PLAY-3 FE_HOLD: %s (hold %d VBlanks; switch %llu)\n", want ? "front end" : "race / no frame", want,
                                (unsigned long long)fe_hold_switches);
            }
        }
        const bool p1_frame = p1_race && drawn && !f.split && !photo_drawn;
        std::uint64_t p1_queue0 = 0;
        if (p1.on && p1.device) {
            b3gfx::Device::DisplayInfo pdi;
            if (dev->display_info(pdi)) p1_queue0 = pdi.queue_wait_ns;
            const std::uint64_t tv = p1.frame_target(p1_frame, frontend && !drawn, cpu_ns, *dev);
            // B3NATIVE_RENDER_PIPE_DEPTH 2; renderpipe.h: with B3NATIVE_RENDER_PIPE_PACE 1 the target rides in this
            // frame's own slot (pt_vc per slot) and is set right before its draw_frame on the submitter
            dev->display_target(tv, p1.pending_min);
        }
        if (drawn && !f.split) ls.view.resb_census(*dev, fp);   // a census pair drawn offscreen, compared
        if (flick.on && drawn && !f.split && !photo_drawn && present60 && rp_kind == 0)   // the race list's flicker census
            flick.frame(head ? head->data() : nullptr, head ? head->size() : 0, items.data(), items.size(), frames);
        // the own list lent to the pipe (swapped, not copied) unless the kept static part is in it (list_done)
        if (render_pipe && !ls.view.static_cache.in_list) render_pipe->lend_items(&items);
        // B3NATIVE_PIPE_HEAD_LEND, view.h head_lend: the kept static part lent by pointer (its pool entry)
        if (render_pipe && head && ls.view.head_lend)
            if (const auto* lh = ls.view.lent_head(); lh && (*lh)->data() == head->data()) render_pipe->lend_head(lh, ls.view.lent_gen());
        std::uint64_t m0_tag = 0;   // this frame's motion tag (0: not a race frame)
        if (m0.on) {
            if (drawn && !f.split && !photo_drawn && rp_x >= 0 && !clock.ff_hold && ls.feed.state() != LiveFeed::State::kEnded && !ls.feed.empty()) {
                m0_tag = ++m0_seq;
                m0.record(m0_tag, rp_x, clock.rate, now, ls.feed.last(), p1_race ? 3 : rpp.plan, f.blur.crashed);
            }
            if (render_pipe) render_pipe->motion_tag(m0_tag);
        }
        // SIXTY-OPT FEED_KICK (live.h fx_feed_kick; B3NATIVE_SPARKS_FEED_KICK, default 0: nothing)
        if (drawn && !f.split && f.fx.ticks_ahead == 0) ls.feed.fx_feed_kick(ls.view.effects);
        // view.h static_arm_idle: the next tick's armed static part, still queued behind the HUD-ahead build
        if (static_ahead && ls.view.static_arm_idle > 0 && drawn && !f.split && sixty_kind == 1 && ls.view.value_armed()) {
            ++aidl.tried;
            if (!ls.view.static_queued()) ++aidl.not_queued;
            else if (ls.view.static_arm_idle < 2 && !(render_pipe && render_pipe->handoff_waits())) ++aidl.no_wait;
            else if (ls.view.static_arm_idle < 2 && ls.view.arm_idle_min_ns && render_pipe->rec_left_ns(b3live::now_ns()) < ls.view.arm_idle_min_ns) ++aidl.gated;
            else if (ls.view.static_claim_run(1)) ++aidl.runs;
            else ++aidl.not_queued;
            if (aidl.tried % 3600 == 0) aidl.line(ls.view.static_arm_idle, double(ls.view.arm_idle_min_ns) / 1e6, false);
        }
        const std::uint64_t df_t0 = b3live::now_ns();
        const bool shown = drawn && f.split ? dev->draw_views(views, sfp, items, &w, &h)   // `items` holds the 2D
                         : head ? dev->draw_frame_spans(fp, head->data(), head->size(), items.data(), items.size(), &w, &h)   // WP-LIST / WP-GPU step 6
                                : dev->draw_frame(fp, items, &w, &h);
        pass_clock.end(df_t0, b3live::now_ns(), pc_page.active(), drawn, frontend, items.size(), ls.feed.empty() ? 0 : ls.feed.last());
        if (m0.on && !render_pipe) {   // the frame's device number (no pipe: drawn on this thread)
            b3gfx::Device::DisplayInfo mdi;
            if (dev->display_info(mdi)) m0.mapped(mdi.queued, m0_tag);
        }
        if (shown) {
            window_away().store(false, std::memory_order_relaxed);   // scenewait
            if (no_frame_n > 0) std::printf("[b3live] frames shown again (after %llu not shown)\n", static_cast<unsigned long long>(no_frame_n));
            no_frame_n = 0;
            no_frame_told = false;
        } else {
            // no swapchain texture (a minimised, hidden or covered window) or a failed submit: the loop must not spin
            // flat out (the game itself runs on its own thread).
            const std::uint64_t t = b3live::now_ns();
            ++no_frame_n;
            const SDL_WindowFlags wf = SDL_GetWindowFlags(win);
            const bool away = (wf & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_OCCLUDED)) != 0;
            window_away().store(away, std::memory_order_relaxed);   // fastforward.h: no extension then
            if (away || !(wf & SDL_WINDOW_INPUT_FOCUS)) no_frame_since = t;   // the 10 s count only in front, focused
            else if (no_frame_n == 1) no_frame_since = t;
            if (away) {
                SDL_Delay(16);
            } else {
                if (no_frame_n == 1 || no_frame_n % 256 == 0) {
                    std::printf("[b3live] no frame shown (%llu in a row): %s\n", static_cast<unsigned long long>(no_frame_n),
                                SDL_GetError()[0] ? SDL_GetError() : "no swapchain image");
                    std::fflush(stdout);
                }
                SDL_Delay(std::uint32_t(1) << std::min<std::uint64_t>(no_frame_n - 1, 6));
                if (!no_frame_told && t - no_frame_since > 10000000000ull) {
                    no_frame_told = true;
                    std::printf("[b3live] the graphics device has shown no frame for 10 s with the window in front: the notice is up\n");
                    std::fflush(stdout);
                    notice.show({"THE GRAPHICS DEVICE STOPPED SHOWING FRAMES", "IF THE PICTURE STAYS BAD, RESTART THE GAME",
                                 "PROGRESS UP TO THE LAST SAVE IS KEPT"}, 12.0f);
                    notice_ns = 0;
                }
            }
        }
        const std::uint64_t done_ns = b3live::now_ns();
        if (p1.on && p1.device)   // the frame's record (its waits, busy time, x, tick)
            p1.queued(*dev, ls.feed, p1_frame, drawn && !f.split && !photo_drawn, rp_kind == 2 || sixty_kind == 1 ? 1 : 0, rp_x,
                      p1_frame ? p1_commit : now, cpu_ns, done_ns, p1_queue0);
        b3perf::Scope loop_out_scope(b3perf::kLoopOut);   // r9B step 1: after draw_frame, to frame_end
        rm_loop.to(b3rmark::kLoopOut);
        if (hud_up_ahead && sixty_kind == 1 && rp_kind != 2 && drawn && !f.split && !photo_drawn)   // the next tick's HUD uploaded now
            ls.view.hud_ahead_upload(*dev);
        last_race_view = drawn && !f.split && !photo_drawn;   // sixty R5
        // DT-CUT2 #2 (B3NATIVE_MEMLOG_QUIET): a race on screen for both memory logs = last_race_view (not split, not
        // photo mode)
        if (b3live::memlog_quiet::mode() != 0) b3live::memlog_quiet::set_race_on(last_race_view);
        float lap_lag = -1.0f;   // this frame's PLAY-2 lag (ms; -1: none), for the LAP lines
        if (last_race_view && present60 && rp_x >= 0 && !ls.feed.empty()) {   // the picture's lag behind the game
            const std::size_t i0 = std::size_t(std::floor(rp_x));
            if (i0 >= ls.feed.first() && i0 <= ls.feed.last()) {
                const double fr = rp_x - double(i0);
                const std::uint64_t a0 = ls.feed.arrival_ns(i0), a1 = i0 < ls.feed.last() ? ls.feed.arrival_ns(i0 + 1) : a0;
                const double handed = double(a0) + fr * (double(a1) - double(a0));
                lap_lag = float((double(done_ns) - handed) / 1e6);
                if (plag.age.size() < 600) plag.age.push_back(lap_lag);
                if (plag.ahead.size() < 600) plag.ahead.push_back(float(double(ls.feed.last()) - rp_x));
            }
            if (fp.player_crashed) ++plag.crashed;
            if (plag.age.size() >= 600) {
                auto pct = [](std::vector<float> v, int p) -> double {
                    if (v.empty()) return 0.0;
                    const std::size_t k = std::min(v.size() - 1, v.size() * std::size_t(p) / 100);
                    std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(k), v.end());
                    return double(v[k]);
                };
                std::printf("[b3live] PLAY-2 lag: %zu race frames show the game's state of p50 %.1f p90 %.1f p99 %.1f max %.1f ms before (from the "
                            "game handing the ticks over to draw_frame's return); the feed's newest tick ahead of the frame's x p50 %.2f p90 %.2f "
                            "max %.2f ticks; %llu frames with the player crashed; the reprojection's own-box cars %llu (B3NATIVE_SIXTY_REPROJ_TIGHT %d)\n",
                            plag.age.size(), pct(plag.age, 50), pct(plag.age, 90), pct(plag.age, 99), pct(plag.age, 100), pct(plag.ahead, 50),
                            pct(plag.ahead, 90), pct(plag.ahead, 100), (unsigned long long)plag.crashed, (unsigned long long)rp_tight_n, reproj_tight);
                std::fflush(stdout);
                plag.age.clear();
                plag.ahead.clear();
                plag.crashed = 0;
                rp_tight_n = 0;
            }
        }
        if (firstuse_log) {   // B3NATIVE_FIRSTUSE_LOG=1, default 0; log only: a line per lap / Crash Mode attempt A
            // race's lap: the shown tick's ScoreState lap while it races (state 2)
            // passes with crash_mode 1 from the first after 15 or more passes without the race view (a loading screen,
            // the results) or a new feed segment.
            //   "[b3live] LAP n: VBlank V-W, ..." / "[b3live] CRASH attempt n: VBlank V-W, ..."
            auto shown_now = [&]() -> std::uint64_t {
                if (p1.on && p1.device) return p1.di.shown;
                if (render_pipe && render_pipe->active()) return render_pipe->shown_count();
                b3gfx::Device::DisplayInfo d;
                return dev->display_info(d) ? d.shown : 0;
            };
            const bool rv = last_race_view && !ls.feed.empty();
            const Tick* st = rv ? &ls.feed.at(std::min<std::size_t>(f.tick, ls.feed.last())) : nullptr;
            const bool crash = rv && f.crash.crash_mode == 1;
            const int lap = st && st->score.valid && st->score.state == 2 ? st->score.lap : -1;
            const std::uint64_t sid = ls.feed.segment().id;
            lapl.away = rv ? 0 : lapl.away + 1;
            const b3live::hud_prewarm::Timer& tm = b3live::hud_prewarm::timer();
            const bool cut = lapl.in && (lapl.away >= 15 || (rv && (sid != lapl.seg || crash != lapl.crash || (!crash && lap != lapl.lap))));
            if (cut) {
                auto pct = [](std::vector<float> v, int p) -> double {
                    if (v.empty()) return -1.0;
                    const std::size_t k = std::min(v.size() - 1, v.size() * std::size_t(p) / 100);
                    std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(k), v.end());
                    return double(v[k]);
                };
                const double sec = lapl.prev_done > lapl.t0 ? double(lapl.prev_done - lapl.t0) / 1e9 : 0.0;
                const std::uint64_t sh = shown_now();
                auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
                std::printf("[b3live] %s %llu: VBlank %u-%u, %llu race frames in %.2f s (%.1f a second), delivered %.1f fps, PLAY-2 lag p50 %.1f p90 %.1f "
                            "p99 %.1f max %.1f ms, passes over 33 ms %llu (longest %.1f ms); first use in it: %llu HUD textures decoded new (%.1f ms), "
                            "%llu made on the view (%.1f ms, %.1f ms pipe sync waits), %llu spark buffer grows\n",
                            lapl.crash ? "CRASH attempt" : "LAP", u(lapl.crash ? lapl.attempts : std::uint64_t(lapl.lap + 1)), lapl.vb0, lapl.vb,
                            u(lapl.n), sec, sec > 0 ? double(lapl.n) / sec : 0.0, sec > 0 && sh > lapl.shown0 ? double(sh - lapl.shown0) / sec : 0.0,
                            pct(lapl.lag, 50), pct(lapl.lag, 90), pct(lapl.lag, 99), pct(lapl.lag, 100), u(lapl.over33), double(lapl.max_ns) / 1e6,
                            u(tm.decoded.load(std::memory_order_relaxed) - lapl.dec0), double(tm.ns.load(std::memory_order_relaxed) - lapl.dns0) / 1e6,
                            u(ls.view.hud_make_stats.n - lapl.mk0), double(ls.view.hud_make_stats.ns - lapl.mkns0) / 1e6,
                            double(ls.view.hud_make_stats.sync_ns - lapl.mksync0) / 1e6, u(ls.view.effects.spark_grows() - lapl.grows0));
                std::fflush(stdout);
                lapl.in = false;
            }
            if (rv && !lapl.in && (crash || lap >= 0)) {
                const std::uint64_t attempts = lapl.attempts + (crash ? 1 : 0);
                lapl = LapLog{};
                lapl.in = true;
                lapl.crash = crash;
                lapl.lap = lap;
                lapl.seg = sid;
                lapl.attempts = attempts;
                lapl.t0 = lapl.prev_done = done_ns;
                lapl.shown0 = shown_now();
                lapl.vb0 = lapl.vb = st ? st->vblank : 0;
                lapl.dec0 = tm.decoded.load(std::memory_order_relaxed);
                lapl.dns0 = tm.ns.load(std::memory_order_relaxed);
                lapl.mk0 = ls.view.hud_make_stats.n;
                lapl.mkns0 = ls.view.hud_make_stats.ns;
                lapl.mksync0 = ls.view.hud_make_stats.sync_ns;
                lapl.grows0 = ls.view.effects.spark_grows();
                lapl.lag.reserve(8192);
            } else if (rv && lapl.in) {
                const std::uint64_t dt = done_ns - lapl.prev_done;
                ++lapl.n;
                if (dt > 33400000ull) ++lapl.over33;
                lapl.max_ns = std::max(lapl.max_ns, dt);
                if (lap_lag >= 0 && lapl.lag.size() < 65536) lapl.lag.push_back(lap_lag);
                lapl.prev_done = done_ns;
            }
            if (st && lapl.in) lapl.vb = st->vblank;
        }
        if (reproj_diff > 0 && shown && last_race_view && rp_kind == 2 && ++rdd.seen % std::uint64_t(reproj_diff) == 0)
            reproj_diff_check(f, fp);   // the warp against the frame drawn whole
        rpl.prev = last_race_view ? (hyb_whole ? 2 : rp_kind) : 0;
        if (hybrid_on) hyb.frame_done(last_race_view, rp_kind == 1);   // the share of race frames fully rendered, the hybrid's line
        rpp.prev = last_race_view ? rpp.plan : 0;
        if (present60 && !reproj_on) {   // the full-render race frames' x (paced or not), every 600 race frames
            if (last_race_view && sixty_kind >= 0) {
                const double fr = rp_x - std::floor(rp_x);
                ++fpace.frames;
                ++fpace.kinds[sixty_kind];
                ++fpace.alpha[fr < 0.01 || fr > 0.99 ? 0 : fr < 0.35 ? 1 : fr < 0.65 ? 2 : 3];
                if (fpace.x_last >= 0) {
                    const double d = rp_x - fpace.x_last;
                    ++fpace.steps[d < 0.05 ? 0 : d < 0.35 ? 1 : d < 0.65 ? 2 : d < 0.9 ? 3 : 4];
                    if (d < 0.01 && d > -0.01) {
                        ++fpace.repeats;
                        if (sixty_kind == 1) ++fpace.between_repeats;
                    }
                }
                fpace.x_last = rp_x;
                if (full_pace) {
                    rpp.x_last = rp_x;
                    if (rpp.plan == 1) rpp.x_t = rp_x;
                }
            } else {
                fpace.x_last = rpp.x_last = rpp.x_t = -1;
            }
            if (fpace.frames >= 600) {
                auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
                std::printf("[b3live] WP-SCHED pace (B3NATIVE_SIXTY_PACE %d): %llu race frames (%llu tick, %llu in-between); alpha 0 %llu, < 0.35 %llu, "
                            "0.35-0.65 %llu, more %llu; x steps < 0.05 %llu, < 0.35 %llu, 0.35-0.65 %llu, < 0.9 %llu, more %llu; repeats %llu (in-between "
                            "frames repeating their tick frame %llu); waits %llu (%.2f ms each), first frames held half a tick before the newest %llu\n",
                            full_pace ? 1 : 0, u(fpace.frames), u(fpace.kinds[0]), u(fpace.kinds[1]), u(fpace.alpha[0]), u(fpace.alpha[1]), u(fpace.alpha[2]),
                            u(fpace.alpha[3]), u(fpace.steps[0]), u(fpace.steps[1]), u(fpace.steps[2]), u(fpace.steps[3]), u(fpace.steps[4]), u(fpace.repeats),
                            u(fpace.between_repeats), u(rpp.waits), rpp.waits ? double(rpp.wait_ns) / double(rpp.waits) / 1e6 : 0.0, u(rpp.cap));
                if (pace_spans)
                    std::printf("[b3live] SIXTY_PACE_SPANS (B3NATIVE_SIXTY_PACE_SPANS 1): %llu paced race frames with spans in the clock's window, "
                                "%llu of them with the newest record over 1 unit\n", u(pace_spans_frames), u(pace_spans_wide));
                if (pair_time)   // RACE-HITCH H2 (the end line has the same)
                    std::printf("[b3live] RACE-HITCH H2 pair time (B3NATIVE_PAIR_TIME 1): %llu second frames planned, %llu more than half a tick\n",
                                u(pair_time_frames), u(pair_time_n));
                if (fpace.kinds[0] + fpace.kinds[1] > 0 && (arm.skipped + arm.armed) > 0) {   // WP-SCHED step 4 (the same window)
                    const auto& ps = ls.view.prep_stats;
                    std::printf("[b3live] WP-SCHED arm (B3NATIVE_SIXTY_HUD_ARM %d): %llu in-between frames skipped the arm, the next tick's HUD started at "
                                "their top %llu times; %llu frames armed; HUD ahead: %llu jobs, %llu adopted; waits %.3f ms a tick frame (the HUD's "
                                "join %.3f, the ahead build %.3f)\n", sixty_hud_arm ? 1 : 0, u(arm.skipped), u(arm.started), u(arm.armed),
                                u(ps.ahead_jobs - arm.jobs0), u(ps.ahead_adopted - arm.adopted0),
                                fpace.kinds[0] ? double(ps.wait_hud_ns + ps.wait_ahead_ns - arm.wait0 - arm.waitahead0) / double(fpace.kinds[0]) / 1e6 : 0.0,
                                fpace.kinds[0] ? double(ps.wait_hud_ns - arm.wait0) / double(fpace.kinds[0]) / 1e6 : 0.0,
                                fpace.kinds[0] ? double(ps.wait_ahead_ns - arm.waitahead0) / double(fpace.kinds[0]) / 1e6 : 0.0);
                    arm = ArmStats{};
                    arm.adopted0 = ps.ahead_adopted;
                    arm.jobs0 = ps.ahead_jobs;
                    arm.wait0 = ps.wait_hud_ns;
                    arm.waitahead0 = ps.wait_ahead_ns;
                }
                if (static_ahead) {   // L60 WP-1 (cumulative)
                    const auto& vs = ls.view.varm_stats;
                    std::printf("[b3live] WP-1 static arm (B3NATIVE_STATIC_ARM 1): %llu in-between frames tried, %llu parts started ahead (%.3f ms "
                                "an attempt on the render thread), %llu taken by their tick frame, dropped %llu (inputs differ) + %llu (another frame "
                                "/ settle) + %llu (settings / page / route), %llu refused, %llu no frame, %llu same tick, materials put back %llu; "
                                "job waited for after the drain %llu times, %.3f ms mean, %.3f max\n",
                                u(sta.tries), u(vs.armed), sta.tries ? double(sta.arm_ns) / double(sta.tries) / 1e6 : 0.0, u(vs.taken), u(vs.dropped_key),
                                u(vs.dropped_other), u(sta.dropped_pass), u(vs.refused), u(sta.no_frame), u(sta.same_tick), u(vs.restored), u(sta.waits),
                                sta.waits ? double(sta.wait_ns) / double(sta.waits) / 1e6 : 0.0, double(sta.wait_max) / 1e6);
                }
                if (ahead.armed + ahead.dropped_drain + ahead.dropped_frame > 0) {
                    const auto& as = ls.view.arm_stats;
                    std::printf("[b3live] WP-WIRE ahead (B3NATIVE_SIXTY_ARM %d): %llu tick frames made at their in-between frame, %llu taken; "
                                "dropped %llu at the drain (feed / settings / page / shot), %llu at the frame (another x or plan); static part refused "
                                "%llu; view: popcorn kicks %llu, static parts started ahead %llu: %llu taken, %llu dropped\n", sixty_arm ? 1 : 0,
                                u(ahead.armed), u(ahead.taken), u(ahead.dropped_drain), u(ahead.dropped_frame), u(ahead.refused), u(as.pop),
                                u(as.stat), u(as.stat_taken), u(as.stat_dropped));
                }
                std::fflush(stdout);
                const double xl = fpace.x_last;
                fpace = FullPace{};
                fpace.x_last = xl;
                rpp.waits = rpp.wait_ns = rpp.cap = rpp.dup = 0;
            }
        }
        if (reproj_on) {   // the race frames' x steps by kind (paced or not), every 600 race frames
            if (last_race_view && rp_kind) {
                if (rpp.x_last >= 0) {
                    const double d = rp_x - rpp.x_last;
                    ++rpp.step_n[rp_kind];
                    rpp.step_sum[rp_kind] += d;
                    ++rpp.step_bin[rp_kind][d < 0.05 ? 0 : d < 0.35 ? 1 : d < 0.65 ? 2 : d < 0.9 ? 3 : 4];
                }
                rpp.x_last = rp_x;
                if (rp_kind == 1) rpp.x_t = rp_x;
            } else {
                rpp.x_last = rpp.x_t = -1;
            }
            if (rpp.step_n[1] + rpp.step_n[2] >= 600) {
                std::printf("[b3live] WP-R2 pace (%s): x steps (ticks) a frame:", reproj_pace ? "on" : "off");
                for (int k = 1; k <= 2; ++k) {
                    const auto& b = rpp.step_bin[k];
                    std::printf(" %s %llu: %.3f (< 0.05 %llu, < 0.35 %llu, 0.35-0.65 %llu, < 0.9 %llu, more %llu);", k == 1 ? "tick frames" : "reprojected",
                                (unsigned long long)rpp.step_n[k], rpp.step_n[k] ? rpp.step_sum[k] / double(rpp.step_n[k]) : 0.0, (unsigned long long)b[0],
                                (unsigned long long)b[1], (unsigned long long)b[2], (unsigned long long)b[3], (unsigned long long)b[4]);
                }
                std::printf(" waits %llu (%.2f ms each), tick frames held half a tick before the newest %llu, x repeated %llu\n", (unsigned long long)rpp.waits,
                            rpp.waits ? double(rpp.wait_ns) / double(rpp.waits) / 1e6 : 0.0, (unsigned long long)rpp.cap, (unsigned long long)rpp.dup);
                std::fflush(stdout);
                for (int k = 0; k < 3; ++k) {
                    rpp.step_n[k] = 0;
                    rpp.step_sum[k] = 0;
                    for (auto& v : rpp.step_bin[k]) v = 0;
                }
                rpp.waits = rpp.wait_ns = rpp.cap = rpp.dup = 0;
            }
        }
        if (rp_kind) {   // each kind's render-thread time (the loop's top to draw_frame's return), every 600 frames
            ++rpl.n[rp_kind];
            rpl.list_ns[rp_kind] += cpu_ns - loop_ns;
            rpl.cmd_ns[rp_kind] += done_ns - cpu_ns;
            if (rpl.n[1] + rpl.n[2] >= 600) {
                auto ms = [](std::uint64_t ns, std::uint64_t n) { return n ? double(ns) / double(n) / 1e6 : 0.0; };
                std::printf("[b3live] WP-R reproj: %llu tick frames (render thread %.2f ms: to draw_frame %.2f, draw_frame %.2f), %llu reprojected "
                            "in-between frames (render thread %.2f ms: to draw_frame %.2f, draw_frame %.2f)\n",
                            (unsigned long long)rpl.n[1], ms(rpl.list_ns[1] + rpl.cmd_ns[1], rpl.n[1]), ms(rpl.list_ns[1], rpl.n[1]), ms(rpl.cmd_ns[1], rpl.n[1]),
                            (unsigned long long)rpl.n[2], ms(rpl.list_ns[2] + rpl.cmd_ns[2], rpl.n[2]), ms(rpl.list_ns[2], rpl.n[2]), ms(rpl.cmd_ns[2], rpl.n[2]));
                std::fflush(stdout);
                for (int k = 0; k < 3; ++k) rpl.n[k] = rpl.list_ns[k] = rpl.cmd_ns[k] = 0;
            }
        }
        if (replay_on && sixty_kind >= 0) {   // each kind's render-thread time (the loop's top to draw_frame's return)
            const int k = fp.replay.kind == 2 ? 1 : sixty_kind == 1 ? 2 : 0;   // 0 tick frames, 1 replayed, 2 in-between drawn whole
            ++rps.n[k];
            rps.loop_ns[k] += cpu_ns - loop_ns;
            rps.cmd_ns[k] += done_ns - cpu_ns;
            if (rps.t_pre >= loop_ns && rps.t_post >= rps.t_pre && cpu_ns >= rps.t_post) {
                rps.part_ns[k][0] += rps.t_pre - loop_ns;
                rps.part_ns[k][1] += rps.t_post - rps.t_pre;
                rps.part_ns[k][2] += cpu_ns - rps.t_post;
            }
            rps.t_pre = rps.t_post = 0;
            if (rps.n[0] + rps.n[1] + rps.n[2] >= 600) {
                auto ms = [](std::uint64_t ns, std::uint64_t n) { return n ? double(ns) / double(n) / 1e6 : 0.0; };
                std::printf("[b3live] WP-R1 replay parts (to draw_frame: the loop's top to the list / the list / the list's end to "
                            "draw_frame, ms): tick frames %.2f / %.2f / %.2f, replayed %.2f / %.2f / %.2f, drawn whole %.2f / %.2f / %.2f; "
                            "tick frames recorded %llu, not recorded (behind the feed) %llu\n",
                            ms(rps.part_ns[0][0], rps.n[0]), ms(rps.part_ns[0][1], rps.n[0]), ms(rps.part_ns[0][2], rps.n[0]),
                            ms(rps.part_ns[1][0], rps.n[1]), ms(rps.part_ns[1][1], rps.n[1]), ms(rps.part_ns[1][2], rps.n[1]),
                            ms(rps.part_ns[2][0], rps.n[2]), ms(rps.part_ns[2][1], rps.n[2]), ms(rps.part_ns[2][2], rps.n[2]),
                            (unsigned long long)rps.rec_n, (unsigned long long)rps.rec_skip);
                for (auto& row : rps.part_ns) for (auto& v : row) v = 0;
                rps.rec_n = rps.rec_skip = 0;
                std::printf("[b3live] WP-R1 replay (B3NATIVE_SIXTY_REPLAY 1): %llu tick frames (render thread %.2f ms: to draw_frame %.2f, "
                            "draw_frame %.2f), %llu replayed in-between frames (%.2f ms: %.2f, %.2f), %llu in-between frames drawn whole (%.2f ms: "
                            "%.2f, %.2f); not replayed: %llu no tick record, %llu no device record, %llu camera cut; %.1f vehicles moved a "
                            "replayed frame\n",
                            (unsigned long long)rps.n[0], ms(rps.loop_ns[0] + rps.cmd_ns[0], rps.n[0]), ms(rps.loop_ns[0], rps.n[0]),
                            ms(rps.cmd_ns[0], rps.n[0]), (unsigned long long)rps.n[1], ms(rps.loop_ns[1] + rps.cmd_ns[1], rps.n[1]),
                            ms(rps.loop_ns[1], rps.n[1]), ms(rps.cmd_ns[1], rps.n[1]), (unsigned long long)rps.n[2],
                            ms(rps.loop_ns[2] + rps.cmd_ns[2], rps.n[2]), ms(rps.loop_ns[2], rps.n[2]), ms(rps.cmd_ns[2], rps.n[2]),
                            (unsigned long long)rps.no_tick, (unsigned long long)rps.no_record, (unsigned long long)rps.cut,
                            rps.n[1] ? double(rps.moved) / double(rps.n[1]) : 0.0);
                std::fflush(stdout);
                for (int j = 0; j < 3; ++j) rps.n[j] = rps.loop_ns[j] = rps.cmd_ns[j] = 0;
                rps.no_tick = rps.no_record = rps.cut = rps.moved = 0;
            }
        }
        bool pass_rec = false;   // this pass left a LoopPassRec (else the split's base moves past its parts)
        if ((lf_split || lfl_on) && (drawn || frontend)) ++pass_seq;
        if (sixty_kind >= 0) {   // the two kinds' CPU (draw list; draw_frame's command build), every 600 frames
            ++sixty.frames[sixty_kind];
            sixty.cmd_ns[sixty_kind] += done_ns - cpu_ns;
            if (sixty_kind == 1 && ls.view.static_arm_idle > 0) {   // draw_frame (the hand-off) on idle-run passes and the rest
                const bool ran = (ls.view.t60p.flags & View::kPtIdleRunHere) != 0;
                ++(ran ? aidl.n_run : aidl.n_other);
                (ran ? aidl.draw_run : aidl.draw_other) += done_ns >= cpu_ns ? done_ns - cpu_ns : 0;
            }
            if ((t60_stages || lf_split || t60pt.on) && t60_dl > t60_l0 && t60_l0 > loop_ns && t60_arm >= t60_l0 && t60_dl >= t60_arm && cpu_ns >= t60_dl) {
                if (t60pt.on && drawn && !f.split) {   // this pass's row
                    const View::T60Pass& q = ls.view.t60p;
                    const int kind = sixty_kind == 1 ? 1 : t60pt.prev_kind == 0 ? 2 : 0;
                    t60pt.prev_kind = sixty_kind;
                    auto us = [](std::uint64_t ns) { return (unsigned long long)(ns / 1000u); };
                    char row[512];
                    const int n = std::snprintf(row, sizeof row, "%zu %u %llu %d %u %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu "
                                                "%llu %llu %llu %llu %llu %llu %llu %d %d %d %d %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu "
                                                "%llu\n", f.tick, unsigned(f.fx.tick_vblank),
                                                (unsigned long long)(lf_split || lfl_on ? pass_seq : ++t60pt.seq), kind, unsigned(q.flags), us(done_ns - top_ns), us(loop_ns - top_ns),
                                                us(t60_l0 - loop_ns), us(t60_arm - t60_l0), us(t60_dl - t60_arm), us(cpu_ns - t60_dl),
                                                us(done_ns >= cpu_ns ? done_ns - cpu_ns : 0), us(t60pt.awt_ns), us(q.join_ns), us(q.wait_ns), us(q.emit_ns),
                                                us(q.emit_cpu_ns), us(q.steal_ns), us(q.queue_ns), us(q.run_ns), us(q.run_cpu_ns), us(q.own_ns),
                                                us(q.spec_ns), us(q.claim_ns), us(q.pull_left_ns), us(q.pull_left_cpu_ns), q.st_core0, q.st_core1,
                                                q.sp_core0, q.sp_core1, us(q.part_ns[0]), us(q.part_ns[1]), us(q.part_ns[2]), us(q.part_ns[3]),
                                                us(q.part_ns[4]), us(q.part_ns[5]), us(q.part_ns[6]), us(q.part_ns[7]), us(q.part_ns[8]), us(q.part_ns[9]),
                                                us(q.dl_cpu_ns), us(t60pt.fa_ns), us(lf_tail0 >= t60_dl && cpu_ns >= lf_tail0 ? cpu_ns - lf_tail0 : 0));
                    if (n > 0 && n < int(sizeof row)) t60pt.buf.append(row, std::size_t(n));
                    if (++t60pt.rows % 1200 == 0) t60pt.flush();
                }
                if (t60_stages) {
                    const int k = sixty_kind;
                    ++t60s.n[k];
                    t60s.sw[k] += loop_ns - top_ns;
                    t60s.pre[k] += t60_l0 - loop_ns;
                    t60s.arm[k] += t60_arm - t60_l0;
                    t60s.dl[k] += t60_dl - t60_arm;
                    t60s.post[k] += cpu_ns - t60_dl;
                    t60s.draw[k] += done_ns - cpu_ns;
                }
                if (lf_split) {   // the same stages, summed for the LONG-1 window (b3live/longframe.h)
                    b3live::loop_phase_add(b3live::kLpStages, 1);
                    b3live::loop_phase_add(b3live::kLpSwap, loop_ns - top_ns);
                    b3live::loop_phase_add(b3live::kLpPre, t60_l0 - loop_ns);
                    b3live::loop_phase_add(b3live::kLpArm, t60_arm - t60_l0);
                    b3live::loop_phase_add(b3live::kLpList, t60_dl - t60_arm);
                    b3live::loop_phase_add(b3live::kLpPost, cpu_ns - t60_dl);
                    b3live::loop_phase_add(b3live::kLpDraw, done_ns >= cpu_ns ? done_ns - cpu_ns : 0);
                    // the loop tail's overlays (front end, banners, FPS panel) to the CPU end
                    if (lf_tail0 >= t60_dl && cpu_ns >= lf_tail0) b3live::loop_phase_add(b3live::kLpPostOverlays, cpu_ns - lf_tail0);
                    // B3VITA_LOOP_BINS=1: this pass's phases into its crash / kind bin
                    if (b3live::loop_bins_on())
                        b3live::loop_bins_pass(b3live::audio_scene::crash().load(std::memory_order_relaxed), sixty_kind);
                    // this pass's own record (its parts and the stages just added, one seq)
                    if (drawn || frontend) {
                        b3live::loop_pass_push(pass_seq, sixty_kind, done_ns);
                        pass_rec = true;
                    }
                }
            }
            t60_l0 = t60_arm = t60_dl = 0;
            lf_tail0 = 0;
            if (sixty.frames[0] + sixty.frames[1] >= 600) {
                auto ms = [](std::uint64_t ns, std::uint64_t n) { return n ? double(ns) / double(n) / 1e6 : 0.0; };
                std::printf("[b3live] 60 mode (sixty R5): %llu tick frames (list %.2f ms, draw_frame %.2f ms), %llu in-between (list %.2f ms, "
                            "draw_frame %.2f ms)\n",
                            (unsigned long long)sixty.frames[0], ms(sixty.list_ns[0], sixty.frames[0]), ms(sixty.cmd_ns[0], sixty.frames[0]),
                            (unsigned long long)sixty.frames[1], ms(sixty.list_ns[1], sixty.frames[1]), ms(sixty.cmd_ns[1], sixty.frames[1]));
                std::fflush(stdout);
                ls.view.sixty_log();
                sixty = SixtyStats{};
                if (t60_stages) {
                    for (int k = 0; k < 2; ++k)
                        std::printf("[b3live] TICK-60 stages, %s frames (%llu): swapchain %.2f, to the list %.2f (events, feed drain, scene update, "
                                    "the hand-over), HUD arm %.2f, draw_list %.2f, after the list %.2f, draw_frame %.2f ms\n",
                                    k == 0 ? "tick" : "in-between", (unsigned long long)t60s.n[k], ms(t60s.sw[k], t60s.n[k]), ms(t60s.pre[k], t60s.n[k]),
                                    ms(t60s.arm[k], t60s.n[k]), ms(t60s.dl[k], t60s.n[k]), ms(t60s.post[k], t60s.n[k]), ms(t60s.draw[k], t60s.n[k]));
                    ls.view.tick60_log();
                    t60s = T60Stages{};
                }
            }
        }
        if (drawn || frontend) wstats.add(drawn ? 0 : 1, top_ns, loop_ns, cpu_ns, done_ns, rp_kind == 2 ? -1 : sixty_kind);
        if (lf_split && (drawn || frontend) && !pass_rec) b3live::loop_pass_base();   // DT-RG 0b (no record: its parts not the next pass's)
        ls.view.t60p = View::T60Pass{};   // the next pass's fields
        t60pt.awt_ns = 0;
        t60pt.fa_ns = 0;
        if (lfl_on && (drawn || frontend)) {   // B3VITA_LONGFLIP: the pass's stages (the stamps above; no clock read)
            b3live::LongflipPass lp;
            lp.end_ns = done_ns;
            lp.pass_ns = done_ns - top_ns;
            lp.swap_ns = loop_ns - top_ns;
            lp.list_ns = lfl_list;
            lp.draw_ns = done_ns >= cpu_ns ? done_ns - cpu_ns : 0;
            lp.kind = frontend ? 3 : sixty_kind >= 0 ? sixty_kind : 2;
            lp.seq = pass_seq;
            b3live::longflip_passes().push(lp);
        }
        lfl_list = 0;
        fps_panel.frame(done_ns);
        if (drawn || frontend) {   // latch -> submitted frame, plus half a tick of the input's own wait for the latch
            lat_log.frame(ls.feed, f, clock, loop_ns, now, done_ns);
            const double age = clock.latch_age_ms(ls.feed, double(std::min(f.tick, ls.feed.last())) + double(f.alpha), done_ns);
            if (age >= 0 && age < 1000) lat_ema = lat_ema < 0 ? age + 8.3 : lat_ema + 0.02 * (age + 8.3 - lat_ema);
        }
        if (loop_stage == 0) { sl.enter("running"); sl.finish(); loop_stage = 1; }
        ++frames;
        if (cur_settings.battery_saver && now - battery_checked_ns >= 2000000000ull) {   // the power state changed?
            battery_checked_ns = now;
            const bool on_batt = on_battery_power();
            if (on_batt != battery_now) {   // only the battery-dependent values
                battery_now = on_batt;
                const b3settings::Settings s = on_batt ? b3settings::on_battery(cur_settings) : cur_settings;
                for (Effects* e : {&ls.view.effects, &ls.view.view2_state.effects}) {   // player 2's view too
                    e->sparks = s.sparks;
                    e->popcorn = s.popcorn;
                    e->settings_written();   // SIXTY-OPT FX_CRASH_LEVELS
                }
                max_fps = frame_cap_in_effect(s.frame_cap) > 0 ? double(frame_cap_in_effect(s.frame_cap)) : o.max_fps;
                fps_info.target_fps = max_fps > 0 ? float(max_fps) : 60.0f;
                if (on_batt) std::printf("[b3settings] on battery: BATTERY SAVER holds the frame rate to 60 and the effects to Medium at most\n");
                else std::printf("[b3settings] on mains power: the settings as chosen\n");
            }
        }
        // game_behind.h: while the game is behind real time, no faster than the game (else the player's limit)
        const double limit_fps = behind_limit(max_fps, game_behind().load(std::memory_order_relaxed));
        if (limit_fps > 0) {   // --max-fps / FRAME RATE LIMIT 1.1: on a fixed schedule (each frame's deadline one
            // period after the last one's), so the average is the
            // limit exactly; a frame that ran late starts a new schedule instead of rushing to catch up.
            std::uint64_t& next_ns = pace_next_ns;
            if (refresh_hz < 0.0f) {   // read again after a display change (the events above)
                const SDL_DisplayMode* dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
                refresh_hz = dm && dm->refresh_rate > 0.0f ? dm->refresh_rate : 0.0f;
            }
            const bool vsync_paces = std::strcmp(dev->present_mode_name(), "vsync") == 0 && refresh_hz > 0.0f && limit_fps >= double(refresh_hz) - 1.0;
            const std::uint64_t period = std::uint64_t(1e9 / limit_fps), t_end = b3live::now_ns();
            if (vsync_paces) next_ns = 0;
            else {
                next_ns = next_ns == 0 || t_end > next_ns + period ? t_end + (t_end - now < period ? period - (t_end - now) : 0) : next_ns + period;
                if (next_ns > t_end) { B3PERF_SCOPE(kLimiter); SDL_DelayPrecise(next_ns - t_end); }
            }
        }
        loop_out_scope.end();
        b3perf::frame_end(w, h);
        {   // FRAMES IN FLIGHT Auto, from this frame's time and its GPU waits against the target
            const double all_wait_ms = double(dev->take_wait_ns()) * 1e-6, acq_ms = double(dev->take_acquire_ns()) * 1e-6;
            const double gpu_ms = dev->take_gpu_ms();
            const double wait_ms = fif_all_waits ? all_wait_ms : std::max(0.0, all_wait_ms - acq_ms);   // the GPU's
            if (drawn || frontend) wstats.add_waits(drawn ? 0 : 1, acq_ms, gpu_ms);
            if (bisect.on() && !bisect.done()) {   // the step's frame (the race in one view)
                std::string line;
                if (drawn && !f.split && !frontend) {
                    if (bisect.frame(double(b3live::now_ns() - top_ns) * 1e-6, wait_ms, acq_ms, gpu_ms, line)) {
                        std::printf("[perfbisect] %s\n", line.c_str());
                        if (bisect.done()) {
                            std::printf("[perfbisect] done (%s, MSAA %dx, present %s, %d frames in flight%s):\n", dev->driver_name(), dev->msaa(),
                                        dev->present_mode_name(), dev->frames_in_flight(), fif_auto ? " (auto)" : "");
                            for (const std::string& l : bisect.lines()) std::printf("[perfbisect]   %s\n", l.c_str());
                        }
                        std::fflush(stdout);
                    }
                } else {
                    bisect.pause();
                }
                const int s = bisect.step();   // the reflections' track pass is the view's
                ls.view.car_env_world = env_world_set && !(s == b3replay::PerfBisect::kEnvTrack || s == b3replay::PerfBisect::kAllOff);
                dev->set_bloom_lean(s == b3replay::PerfBisect::kBloomLean ? 1 : -1);
            }
            if (fif_auto && (drawn || frontend) && !close_deadline) {
                float& refresh = fif_refresh;   // (read again when the window moves to another display)
                if (refresh < 0.0f) {
                    const SDL_DisplayMode* dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
                    refresh = dm && dm->refresh_rate > 0.0f ? dm->refresh_rate : 60.0f;
                }
                const bool vsync = std::strcmp(dev->present_mode_name(), "vsync") == 0;
                const double cap_ms = max_fps > 0 ? 1000.0 / max_fps : 0.0, refresh_ms = 1000.0 / double(refresh);
                const double target_ms = vsync ? std::max(cap_ms, refresh_ms) : cap_ms > 0 ? cap_ms : refresh_ms;
                b3gfx::FramesAuto::Change c;
                if (fif.frame(double(b3live::now_ns() - top_ns) * 1e-6, wait_ms, target_ms, c)) {
                    const int was = dev->frames_in_flight();
                    const bool ok = dev->set_frames_in_flight(c.to);
                    fif.set_current(dev->frames_in_flight());
                    std::printf("[b3live] frames in flight %d -> %d%s (auto: %.1f fps, target %.1f, GPU waits %.0f%% of the frame: %s)\n", was, c.to,
                                ok ? "" : " refused", c.fps, c.target_fps, 100.0 * c.wait_share, c.why);
                    std::fflush(stdout);
                    dev->take_wait_ns();
                }
            }
        }
        if (now - title_at >= 500000000ull) {
            const double secs = double(now - title_at) * 1e-9;
            const auto& fd = ls.feed;
            const std::string route = ls.view.route.empty() ? "no route" : std::filesystem::path(ls.view.route).filename().string();
            char title[400];
            char lat[96];   // the latency mode and its input -> screen estimate (latch age at submit + half a tick)
            int n = std::snprintf(lat, sizeof lat, "latency %s", o.latency.c_str());
            if (lat_ema >= 0) n += std::snprintf(lat + n, sizeof lat - std::size_t(n), " ~%.0f ms", lat_ema);
            if (clock.sched_on) std::snprintf(lat + n, sizeof lat - std::size_t(n), " (margin %.1f ms)", clock.margin_ms);
            else if (lat_mode != Latency::kNewest) std::snprintf(lat + n, sizeof lat - std::size_t(n), " (delay %.1f ticks)", delay);
            std::snprintf(title, sizeof title, "%s%s %s - %s%s - poll %u +%.2f - %s - %s - interp %s - %.0f fps (%.2f ms) - %dx%d - %s x%d - resyncs %llu",
                          o.safe_mode ? "SAFE MODE - " : "", title_name.c_str(), o.name.c_str(), state_name(fd.state()), fd.state() == LiveFeed::State::kSynced && !drawn ? (frontend ? " (front end)" : " (no race on screen)") : "",
                          drawn || frontend ? fd.at(f.tick).poll : 0u, drawn ? double(f.alpha) : 0.0, lat, route.c_str(), interpolate ? "on" : "off",
                          frames / secs, 1000.0 * secs / frames, w, h, dev->present_mode_name(), dev->frames_in_flight(), static_cast<unsigned long long>(fd.resyncs));
            SDL_SetWindowTitle(win, title);
            frames = 0;
            title_at = now;
        }
    }
    for (std::thread& t : shot_writers) t.join();   // the screenshots still being written
    ls.view.prep_log(true);   // r9B: the tick prep totals of the run
    if (b3live::memlog_quiet::mode() != 0) ls.memq.line(true);
    if (ls.fr2.into || ls.fr2.inplace) ls.frame_reuse_log(true);   // DT-CUT2 #4 / #1 at exit
    if (slj.tries) slj.line(true);
    if (aidl.tried) aidl.line(ls.view.static_arm_idle, double(ls.view.arm_idle_min_ns) / 1e6, true);
    if (t60pt.on) {   // the rows left
        t60pt.flush();
        std::printf("[b3live] DT-SJ per-pass records (B3NATIVE_TICK60_PERTICK) at exit: %llu rows in %s\n", (unsigned long long)t60pt.rows, t60pt.path.c_str());
        std::fflush(stdout);
    }
    lat_log.write(o, dev->present_mode_name(), dev->frames_in_flight());
    wstats.print();   // perf
    if (p1.on && p1.device) p1.line(true, b3live::now_ns());
    if (mstats.frames) { std::printf("%s\n", mstats.summary("window").c_str()); std::fflush(stdout); }   // stutter
    if (m0.on) {
        m0.drain(true);
        std::printf("%s\n", m0.summary("window", mstats).c_str());
        std::fflush(stdout);
    }
    if (sched_jump > 0 || sched_gridx) {
        std::printf("[b3live] motion F2 / F3 (end; B3NATIVE_SCHED_JUMP %.3f, B3NATIVE_SCHED_GRIDX %d): %llu first frames limited (%.3f ticks held back "
                    "each), %llu first frames at a stamp-grid VBlank\n", sched_jump, sched_gridx, (unsigned long long)sched_jump_cut,
                    sched_jump_cut ? sched_jump_cut_sum / double(sched_jump_cut) : 0.0, (unsigned long long)sched_gridx_n);
        std::fflush(stdout);
    }
    if (pair_time) {
        std::printf("[b3live] RACE-HITCH H2 pair time (end; B3NATIVE_PAIR_TIME 1): %llu second frames planned, %llu of them more than half a "
                    "tick (%.3f ticks more each)\n", (unsigned long long)pair_time_frames, (unsigned long long)pair_time_n,
                    pair_time_n ? pair_time_extra / double(pair_time_n) : 0.0);
        std::fflush(stdout);
    }
    WindowStats::print_decode(ls.feed);
    if (o.native_audio) NativeAudio::instance().close();
    npad.release_pads();   // pad1: the DualSense's triggers free, the gyro sensors off
    warm_end(*dev, warm_file);
    dev.reset();
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}

}  // namespace b3replay
