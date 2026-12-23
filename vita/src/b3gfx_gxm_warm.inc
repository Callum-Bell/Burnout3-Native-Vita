// Shader warm-up (B3VITA_GXM_WARMUP, default 1): a shader change otherwise compiles ~100 variants mid-race. Included inside
// GxmDevice (b3gfx_gxm.cpp, beside request / compile_worker / adopt_compiled).
//  1. the shipped list (wpe_builtin): every variant a race asks for in the 60 mode, requested at start after the explicit
//     ones and before the learned list (cache_dir()/variants.txt); warm_allowed filters by this run's switches. They
//     compile on the worker during the intro movies / front end.
//  2. the hold (wpe_frame, once a frame): while the loading screen into a race is up and variants are still queued, the
//     render thread waits for them (the worker at B3VITA_GXM_WARM_HOLD_PRIO, default 96); the game is held by the lag bound,
//     so the race starts with every variant ready. B3VITA_GXM_WARM_HOLD_MAX_S (default 900) caps a hold.
//  3. in a race the worker takes no job: a variant first asked for there waits for the race's end (the uber shaders draw
//     it) and goes into the learned list; B3VITA_GXM_RACE_COMPILE=1 compiles it anyway.
//  4. the first start (wpe_first_build): with no built.txt of this eboot in the cache folder every variant is made before
//     the game goes on, "BUILDING CACHE" and its progress on screen (b3vita_shader_build_begin / _wait hold the game).
// The loading screen is read from guest RAM (fast_load.h kMenuCurrentPage / kLoadingKind); no guest RAM bound: no hold.
const bool wpe_on_ = [] { const char* e = std::getenv("B3VITA_GXM_WARMUP"); return !(e && *e == '0'); }();
const bool wpe_race_compile_ = [] { const char* e = std::getenv("B3VITA_GXM_RACE_COMPILE"); return e && *e == '1'; }();
const int wpe_hold_prio_ = [] { const char* e = std::getenv("B3VITA_GXM_WARM_HOLD_PRIO"); return e && *e ? std::atoi(e) : 96; }();
const double wpe_hold_max_s_ = [] { const char* e = std::getenv("B3VITA_GXM_WARM_HOLD_MAX_S"); return e && *e ? std::atof(e) : 900.0; }();
std::atomic<int> wpe_pending_{0};     // requested, not yet handed back by the worker (queued, compiling, or waiting for a race's end)
std::atomic<bool> wpe_race_{false};   // in a race (the render thread's view; the worker reads it)
std::atomic<int> wpe_worker_thid_{0}, wpe_worker_prio_{191};
int wpe_needed_ = 0, wpe_builtin_n_ = 0;
std::uint64_t wpe_t0_ = 0;
double wpe_boot_s_ = -1;   // the start's queue first empty (s after the worker began); -1: not yet
int wpe_boot_cache_ = 0, wpe_boot_compiled_ = 0;   // the start's jobs: read from the cache / compiled
int wpe_hold_cache_ = 0, wpe_hold_compiled_ = 0, wpe_holds_ = 0;
double wpe_hold_s_ = 0;
bool wpe_holding_ = false;
bool wpe_hold_capped_ = false;   // a capped hold: none again until this loading screen is gone
int wpe_races_ = 0, wpe_race_compiled_ = 0, wpe_race_asked_ = 0;   // this race's compiles / variants first asked for in it
int wpe_race_compiled_all_ = 0, wpe_race_asked_all_ = 0;
bool wpe_load_up_ = false;
unsigned wpe_load_kind_ = 0;
std::uint64_t wpe_race_frames_ = 0;

// the shipped list: the 60-mode races' run logs (every "variant ... ready" and "asked for at run time"), as
// (vertex, key) in request() / warm_load's keys
struct WpeKey { bool vertex; int key; };
static constexpr WpeKey kWpeList[] = {
    {true, 4}, {true, 5}, {true, 6}, {true, 7}, {true, 8}, {true, 36}, {true, 37}, {true, 38},
    {true, 40}, {true, 72}, {true, 97}, {true, 98}, {true, 99}, {true, 100}, {true, 16388}, {true, 16389},
    {true, 16390}, {true, 16420}, {true, 16421}, {true, 16422}, {true, 16456}, {true, 16484}, {true, 16896}, {true, 16897},
    {true, 16898}, {true, 16899}, {false, 16}, {false, 17}, {false, 19}, {false, 20}, {false, 21}, {false, 25},
    {false, 29}, {false, 33}, {false, 64}, {false, 68}, {false, 148}, {false, 149}, {false, 157}, {false, 196},
    {false, 257}, {false, 512}, {false, 513}, {false, 544}, {false, 545}, {false, 546}, {false, 547}, {false, 548},
    {false, 560}, {false, 562}, {false, 610}, {false, 611}, {false, 612}, {false, 626}, {false, 738}, {false, 739},
    {false, 740}, {false, 754}, {false, 3012}, {false, 3019}, {false, 3034}, {false, 3044}, {false, 3051}, {false, 3066},
    {false, 3555}, {false, 3570}, {false, 4034}, {false, 4035}, {false, 4036}, {false, 4043}, {false, 4050}, {false, 4058},
    {false, 4066}, {false, 4067}, {false, 4068}, {false, 4075}, {false, 4082}, {false, 4090}, {false, 4640}, {false, 4641},
    {false, 7140}, {false, 7147}, {false, 7162}, {false, 7651}, {false, 7666}, {false, 8162}, {false, 8163}, {false, 8164},
    {false, 8171}, {false, 8178}, {false, 8186}, {false, 16404}, {false, 16405}, {false, 16413},
    // the learned lists of the play and test installs with 1.0's settings (races, Road Rage, Crash Mode)
    {true, 17925}, {true, 17927}, {true, 17941}, {true, 17943}, {false, 3556}, {false, 7652},
    {false, 2104804}, {false, 2105314}, {false, 2105315}, {false, 2105316}, {false, 2105330}, {false, 16777761},
    {false, 16780771}, {false, 16781857}, {false, 16784867}, {false, 16785379}, {false, 18879203}, {false, 18882403},
    {false, 18882531}, {false, 20975090}, {false, 20976160}, {false, 20979186}, {false, 20979682}, {false, 20979698},
    {false, 23073506}, {false, 23073522}, {false, 23076706}, {false, 23076722}, {false, 23076834}, {false, 23076850},
    {false, 54529508}, {false, 54530592}, {false, 54533604}, {false, 54534116}, {false, 56627940}, {false, 56630756},
    {false, 56631140}, {false, 56631268}, {false, 134217753}, {false, 134234141},
};
void wpe_builtin() {
    if (!wpe_on_) return;
    for (const WpeKey& k : kWpeList) {
        if (!warm_allowed(k.vertex, k.key) || (k.vertex ? vvars_ : fvars_).count(k.key)) continue;
        request(k.vertex, k.key);
        ++wpe_builtin_n_;
    }
    std::printf("[b3gfx] shader warm-up (WP-E): %d more variants from the shipped list (%d listed; the others already requested "
                "or off by this run's switches); cache %s\n", wpe_builtin_n_, int(sizeof kWpeList / sizeof kWpeList[0]), cache_dir().c_str());
}
void wpe_begin() {
    wpe_needed_ = wpe_pending_.load();
    wpe_t0_ = now_ns();
}
// the worker's wait: no job in a race (unless B3VITA_GXM_RACE_COMPILE=1)
bool wpe_defer() const { return wpe_on_ && !wpe_race_compile_ && wpe_race_.load(); }
// warm_note's: a variant first asked for while racing
const char* wpe_race_asked() {
    if (!wpe_race_.load()) return "";
    ++wpe_race_asked_;
    ++wpe_race_asked_all_;
    return wpe_on_ && !wpe_race_compile_ ? " (WP-E: first asked for in a race: compiled after it)" : " (WP-E: first asked for in a race)";
}
// adopt_done's, a job at a time (the render thread)
void wpe_adopted(const Job& j) {
    if (j.race) {
        ++wpe_race_compiled_;
        ++wpe_race_compiled_all_;
        std::printf("[b3gfx] WP-E: %s %d %s in a race (%.1f ms)\n", j.vertex ? "vertex" : "fragment", j.key,
                    j.hit ? "read from the cache" : "COMPILED", j.ms);
    } else if (wpe_holding_) (j.hit ? wpe_hold_cache_ : wpe_hold_compiled_)++;
    else if (wpe_boot_s_ < 0) (j.hit ? wpe_boot_cache_ : wpe_boot_compiled_)++;
}
bool wpe_loading(unsigned* kind) const {
    const std::uint8_t* ram = b3host::detail::g_windows.ram_fast;
    if (!ram) return false;
    std::uint32_t page = 0, k = 0;
    std::memcpy(&page, ram + b3native::kMenuCurrentPage, 4);
    std::memcpy(&k, ram + b3native::kLoadingKind, 4);
    *kind = k;
    return b3native::loading_page_up(page);
}
void wpe_summary(const char* when) {
    std::printf("[b3gfx] shader warm-up (WP-E%s): %d variants needed, %d from the cache, %d compiled at boot in %.1f s; %d finished "
                "at loading screens (%d compiled, %d holds, %.1f s); %d compiled in the race%s, %d first asked for in it (%s)\n",
                wpe_on_ ? "" : ", B3VITA_GXM_WARMUP=0", wpe_needed_, wpe_boot_cache_, wpe_boot_compiled_,
                wpe_boot_s_ >= 0 ? wpe_boot_s_ : double(now_ns() - wpe_t0_) / 1e9, wpe_hold_cache_ + wpe_hold_compiled_,
                wpe_hold_compiled_, wpe_holds_, wpe_hold_s_, wpe_race_compiled_all_, wpe_races_ > 1 ? "s" : "", wpe_race_asked_all_, when);
    std::fflush(stdout);
}
void wpe_race_line(const char* when) {
    std::printf("[b3gfx] WP-E race %d: %d compiled in the race, %d first asked for in it (%llu frames; %s)\n", wpe_races_,
                wpe_race_compiled_, wpe_race_asked_, static_cast<unsigned long long>(wpe_race_frames_), when);
    std::fflush(stdout);
}
// the first start's build: at the end of the start's requests, on the thread that opens the device. The finished variants
// wait in done_ for the first frame (adopt_done). An app closed on the way keeps what it made and goes on the next start.
void wpe_first_build() {
    if (g_first_build.load() == 0) return;
    g_first_build.store(2);
    const std::uint64_t t0 = now_ns();
    const int n = wpe_pending_.load();
    int shown = -1;
    bool raised = false;
    std::uint64_t naps = 0;
    for (; wpe_pending_.load() > 0 && naps < 60000; ++naps) {   // (10 minutes at most)
        if (const int thid = wpe_worker_thid_.load(); !raised && thid > 0 && wpe_hold_prio_ >= 64 && wpe_hold_prio_ <= 191)
            raised = sceKernelChangeThreadPriority(thid, wpe_hold_prio_) >= 0;
        if (const int left = wpe_pending_.load(); left != shown && b3vita::draw_shader_wait(std::max(0, n - left), n)) shown = left;
        if (naps % 100 == 0) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);   // (no dimming, no sleep)
        sceKernelDelayThread(10000);
    }
    if (raised) sceKernelChangeThreadPriority(wpe_worker_thid_.load(), wpe_worker_prio_.load());
    const int left = wpe_pending_.load();
    if (left == 0) first_build_mark();
    std::printf("[b3gfx] BUILDING CACHE: %d of %d variants ready in %.1f s (%d read from the cache)%s\n", n - left, n,
                double(now_ns() - t0) / 1e9, g_cache_hits.load(), left ? "; the rest at the loading screens" : "; marked done");
    std::fflush(stdout);
    g_first_build.store(0);
}
// the render thread, once a frame (adopt_compiled)
void wpe_frame() {
    if (!worker_.joinable()) return;
    if (wpe_boot_s_ < 0 && wpe_pending_.load() == 0) {
        adopt_done();   // the last jobs' counts
        wpe_boot_s_ = double(now_ns() - wpe_t0_) / 1e9;
        wpe_summary("the start's queue done");
    }
    unsigned kind = 0;
    const bool up = wpe_loading(&kind);
    if (up && !wpe_load_up_) fpc_span_line(kind);   // the fragment programs made at draws since the last one
    if (up && !wpe_load_up_ && wpe_race_.load()) {   // a race's end
        wpe_race_line("its end");
        {
            std::lock_guard<std::mutex> lk(cmu_);
            wpe_race_.store(false);
        }
        ccv_.notify_one();   // the deferred jobs
    }
    if (!up && wpe_load_up_ && wpe_load_kind_ == 2) {   // a race's start
        ++wpe_races_;
        wpe_race_compiled_ = wpe_race_asked_ = 0;
        wpe_race_frames_ = 0;
        wpe_race_.store(true);
        char w[48];
        std::snprintf(w, sizeof w, "race %d starts", wpe_races_);
        wpe_summary(w);
    }
    if (up) wpe_load_kind_ = kind;
    else wpe_hold_capped_ = false;
    wpe_load_up_ = up;
    if (wpe_race_.load() && ++wpe_race_frames_ % 1800 == 0) wpe_race_line("so far");
    if (wpe_on_ && up && !wpe_hold_capped_ && (kind == 2 || kind == 3) && wpe_pending_.load() > 0) wpe_hold(kind);
}
// the loading screen into a race with variants missing: wait for them here (the game held by the lag bound)
void wpe_hold(unsigned kind) {
    const std::uint64_t t0 = now_ns();
    const int n0 = wpe_pending_.load();
    std::printf("[b3gfx] shader warm-up (WP-E): %d variants still missing at the loading screen (kind %u): finishing them here, "
                "the race waits\n", n0, kind);
    std::fflush(stdout);
    const int thid = wpe_worker_thid_.load();
    if (thid > 0 && wpe_hold_prio_ >= 64 && wpe_hold_prio_ <= 191) sceKernelChangeThreadPriority(thid, wpe_hold_prio_);
    wpe_holding_ = true;
    ++wpe_holds_;
    bool capped = false;
    int shown = -1;   // the count last drawn (draw_shader_wait)
    // also bounded by a count of its 10 ms naps (wpe_hold_max_s_ x 100 of them)
    for (std::uint64_t naps = 0, most = std::uint64_t(std::max(0.0, wpe_hold_max_s_) * 100.0) + 1u; wpe_pending_.load() > 0; ++naps) {
        if (double(now_ns() - t0) / 1e9 > wpe_hold_max_s_ || naps >= most) { capped = wpe_hold_capped_ = true; break; }
        sceKernelDelayThread(10000);
        adopt_done();
        // a hold past half a second says so on screen (the queued flips are done by then), again as each variant is ready
        if (const int left = wpe_pending_.load(); naps >= 50 && left != shown && b3vita::draw_shader_wait(std::max(0, n0 - left), n0)) shown = left;
    }
    adopt_done();
    wpe_holding_ = false;
    if (thid > 0) sceKernelChangeThreadPriority(thid, wpe_worker_prio_.load());
    const double s = double(now_ns() - t0) / 1e9;
    wpe_hold_s_ += s;
    std::printf("[b3gfx] shader warm-up (WP-E): the loading screen held %.1f s for %d variants%s\n", s, n0 - wpe_pending_.load(),
                capped ? " (B3VITA_GXM_WARM_HOLD_MAX_S reached: the rest compile on as before)" : "");
    std::fflush(stdout);
}
