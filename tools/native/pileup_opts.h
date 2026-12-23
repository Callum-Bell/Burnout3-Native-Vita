// pileup_opts.h -- PILEUP-OPT: three NON-EXACT options for Crash Mode pile-ups, each default 0 (off: no hook
// installed).
//   B3NATIVE_PILEUP_PARTCAP=<n> (1..64; try 12-16): at most n detached body parts simulated. The parts are
//     CB3PhysicsManager's pool of 64 CB3BodyPartPhysics (manager +0xD2900, 0x4E0 each, live bits at +0xE9218; their
//     active bodies are type 7 with the pool index at +2: func_001B86A0). At each CB3PhysicsManager::Update 0x1B8F00
//     the live awake parts (+0x216 != -1, +0x20E == 0: an asleep part's world collide returns at
//     once and costs ~nothing) are counted; above n, the slow ones first (speed |+0xBC| below
//     B3NATIVE_PILEUP_PARTCAP_FAST, default 4), then the oldest
//     order) are frozen until n remain. A frozen part: Update 0x334010 (vfunc_8) and its world collide func_00333740
//     (vfunc_18) return at once (no integration, no world triangles), and AllowCollision 0x1B4810 refuses every pair
//     with it (out of the pair loop: nothing hits it, it hits nothing). It is never deleted or moved: it still draws
//     where it lies, its matrix and state as they were.
//     reused
//     the step). A part whose StopCrashing flag (+0x4D0) is set runs its Update (it only clears the flag).
//     first use: the part vtable 0x4DE550 holds 0x334010 at +8 and 0x333740 at +0x18 (else PARTCAP off, one line).
//   B3NATIVE_PILEUP_PARTCAP_REST=<k> (1..60, try 8; default 0: PARTCAP as above; only with PARTCAP > 0)
//     B3NATIVE_PILEUP_PARTCAP_REST_V, default 0.3 m/s) for k consecutive crash steps
//     a freeze candidate; a moving part is never frozen, whatever the cap (the cap may then stay exceeded: counted).
//     run restarts when the slot's part changes (vehicle / slot at +0x2B0 / +0x2B8) or leaves the pool. =-k (dry): the
//     same count, nothing frozen (the line's "resting" average says what REST could freeze). Line part "| REST ...".
//   B3NATIVE_PILEUP_HALFHUD=1: CB3HUDManager::Render 0x1A0790 (HUDRender) on alternate steps only
//     its event list, batches and textures). HUD Update (0x1A0930) still runs every step: only the drawing halves (HUD
//     at 15 Hz, the whole 2D layer of a held frame is the previous one's).
//   B3NATIVE_PILEUP_HALFSOUND=1: CB3SoundGameModeManager::Update 0x289BF0
//     started a sound (CGtSoundVirtualVoice::Start 0x387A90 inside the update: starts come in bursts, so a quiet run
//     RWA tick func_0028B160 (RwaCoreUpdateStart 0x384FF0, CGtSoundManager::Update 0x385010, SetSpeakerConfig when
//     changed, RwaCoreUpdateFinish 0x384FD0: the whole call, Start and Finish together or not at all) is skipped too,
//     right after a skipped 0x289BF0 (func_00131F90 :62-63): a skip arms it, the next 0x28B160 call consumes the arm
//   B3NATIVE_PILEUP_SLEEP=<k> (1..60, try 6): settling crashed traffic wrecks rest-sleep sooner
//     sleep in CB3VehiclePhysics::Update 0x1CE470 (Update__17CB3VehiclePhysicsFf.cpp:241-274): speed +0xBC < 0.5,
//     is skipped, and CB3CollidingBody::Update zeroes its velocities every step. A post-hook on 0x1CE470 gives the same
//     to a vehicle that for k consecutive steps was: in the manager's traffic list
//     B3NATIVE_PILEUP_SLEEP_V (default 1.0 m/s), |+0xD0| below B3NATIVE_PILEUP_SLEEP_W (default 0.6)
//   B3NATIVE_PILEUP_GOV=<ms> : the crash steps' wall time
//     below <ms> - 2 held for 15 steps (0.5 s). While over: PARTCAP uses B3NATIVE_PILEUP_GOV_CAP (default: PARTCAP's own
//   B3NATIVE_PILEUP_RACE=<n> : HALFHUD / HALFSOUND (only those: PARTCAP / SLEEP stay Crash Mode's) also in any other
//     event while the player's car is crashed (0x64EC9A). 1: only while the governor is over budget (needs
//     B3NATIVE_PILEUP_GOV > 0, whose EMA then also runs in these crashes; never published to CRASH_SUBSTEP_GOV outside
//   B3NATIVE_PILEUP_RACE_HUDONLY=1 : with RACE, only HALFHUD acts in the race scope
#ifndef B3NATIVE_PILEUP_OPTS_H
#define B3NATIVE_PILEUP_OPTS_H

#include "b3live/crashbreaker.h"
#include "b3live/pileup_gov.h"    // the governor's state for B3NATIVE_CRASH_SUBSTEP_GOV
#include "b3host/call.h"
#include "hook_table.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

void b3hud_hold_frame();               // src/gameview/hud_capture.cpp: the next publish holds the last HUD frame
std::uint64_t b3hud_held_frames();     // ... frames held so far

namespace b3native {

class PileupOpts {
public:
    // guest addresses
    static constexpr b3host::gaddr kManagerUpdate = 0x001B8F00u;   // CB3PhysicsManager::Update(float)
    static constexpr b3host::gaddr kAllowCollision = 0x001B4810u;  // CB3PhysicsManager::AllowCollision(body&, body&)
    static constexpr b3host::gaddr kPartUpdate = 0x00334010u;      // CB3BodyPartPhysics::Update(float) (vfunc_8)
    static constexpr b3host::gaddr kPartCollide = 0x00333740u;     // func_00333740, the part's world collide (vfunc_18)
    static constexpr b3host::gaddr kPartVtable = 0x004DE550u;      // __vt__18CB3BodyPartPhysics
    static constexpr b3host::gaddr kHudRender = 0x001A0790u;       // CB3HUDManager::Render
    static constexpr b3host::gaddr kSoundUpdate = 0x00289BF0u;     // CB3SoundGameModeManager::Update
    static constexpr b3host::gaddr kVoiceStart = 0x00387A90u;      // CGtSoundVirtualVoice::Start
    static constexpr b3host::gaddr kRwaUpdate = 0x0028B160u;       // func_0028B160
    static constexpr b3host::gaddr kIsCrashMode = 0x00131E40u, kGame = 0x004EE040u;   // CB3Game::IsCrashMode(&D_004EE040)
    static constexpr b3host::gaddr kPlayerCrashing = 0x0064EC9Au;  // CB3RaceCar+0x18EA of the player's car
    // CB3PhysicsManager: the part pool
    static constexpr std::uint32_t kParts = 0xD2900u, kPartSize = 0x4E0u, kPartMask = 0xE9218u, kPool = 64u;
    // CB3SoundGameModeManager: the fade-in counter, the crash manager
    static constexpr std::uint32_t kFadeIn = 0x52CCu, kCrashMgr = 0xFD0u;
    // SLEEP: CB3VehiclePhysics::Update, the game clock, the guest's resting-steps limit; the manager's traffic list
    static constexpr b3host::gaddr kVehicleUpdate = 0x001CE470u;
    static constexpr b3host::gaddr kGameClock = 0x00522680u;     // D_00522680 (float)
    static constexpr b3host::gaddr kRestFrames = 0x004E1700u;    // D_004E1700 (s8)
    static constexpr std::uint32_t kTraffic = 0xE6100u, kTrafficN = 0xE620Cu, kTrafficMax = 64u;
    static constexpr std::uint64_t kSleepWindow = 30u;           // "within 1 s": 30 crash steps

    static int partcap_requested() { return env_int("B3NATIVE_PILEUP_PARTCAP", 0, 0, 64); }
    static int halfhud_requested() { return env_int("B3NATIVE_PILEUP_HALFHUD", 0, 0, 1); }
    static int halfsound_requested() { return env_int("B3NATIVE_PILEUP_HALFSOUND", 0, 0, 3); }
    static int sleep_requested() { return env_int("B3NATIVE_PILEUP_SLEEP", 0, -60, 60); }
    static int gov_requested() { return env_int("B3NATIVE_PILEUP_GOV", 0, 0, 100); }
    static int race_requested() { return env_int("B3NATIVE_PILEUP_RACE", 0, 0, 2); }
    static bool requested() {
        return partcap_requested() > 0 || halfhud_requested() > 0 || halfsound_requested() > 0 || sleep_requested() != 0 ||
               gov_requested() > 0;
    }

    bool install(HookTable& hooks) {
        s().cap = partcap_requested();
        s().hud = halfhud_requested();
        s().sound = halfsound_requested();
        s().sleep = sleep_requested();
        s().gov = gov_requested();
        s().gov_cap = env_int("B3NATIVE_PILEUP_GOV_CAP", s().cap, 0, 64);
        s().gov_half = env_int("B3NATIVE_PILEUP_GOV_HALF", 0, 0, 1);
        s().race = (s().hud > 0 || s().sound > 0) ? race_requested() : 0;
        s().race_hud_only = s().race > 0 ? env_int("B3NATIVE_PILEUP_RACE_HUDONLY", 0, 0, 1) : 0;
        if (const char* f = std::getenv("B3NATIVE_PILEUP_PARTCAP_FAST"); f && *f) s().fast = float(std::atof(f));
        s().rest = s().cap > 0 ? env_int("B3NATIVE_PILEUP_PARTCAP_REST", 0, -60, 60) : 0;
        if (const char* f = std::getenv("B3NATIVE_PILEUP_PARTCAP_REST_V"); f && *f) s().rest_v = float(std::atof(f));
        if (const char* f = std::getenv("B3NATIVE_PILEUP_SLEEP_V"); f && *f) s().sleep_v = float(std::atof(f));
        if (const char* f = std::getenv("B3NATIVE_PILEUP_SLEEP_W"); f && *f) s().sleep_w = float(std::atof(f));
        std::vector<Hook> set;
        auto add = [&](b3host::gaddr a, HookEntry fn, HookEntry* next) {
            if (!hooks.has_row(a)) {
                std::fprintf(stderr, "PILEUP-OPT: %08X has no native row: the options are off\n", unsigned(a));
                return false;
            }
            set.push_back({a, HookLayer::kPort, fn, next});
            return true;
        };
        bool ok = true;
        if (s().cap > 0 || s().sleep != 0 || s().gov > 0) ok = ok && add(kManagerUpdate, &on_manager_update, &s().next_manager);
        if (s().sleep != 0) ok = ok && add(kVehicleUpdate, &on_vehicle_update, &s().next_vehicle);
        if (s().cap > 0) {
            ok = ok && add(kAllowCollision, &on_allow_collision, &s().next_allow);
            ok = ok && add(kPartUpdate, &on_part_update, &s().next_part_update);
            ok = ok && add(kPartCollide, &on_part_collide, &s().next_part_collide);
        }
        if (s().hud > 0) ok = ok && add(kHudRender, &on_hud_render, &s().next_hud);
        if (s().sound > 0) {
            ok = ok && add(kSoundUpdate, &on_sound_update, &s().next_sound);
            ok = ok && add(kVoiceStart, &on_voice_start, &s().next_voice);
            if (s().sound == 3) ok = ok && add(kRwaUpdate, &on_rwa_update, &s().next_rwa);
        }
        if (!ok || set.empty()) return false;
        std::string error;
        if (!hooks.install("port:pileup_opts", set, &error)) {
            std::fprintf(stderr, "PILEUP-OPT: the hooks were refused: %s (the options are off)\n", error.c_str());
            return false;
        }
        installed_ = true;
        std::printf("PILEUP-OPT (non-exact; Crash Mode with the player crashed only): PARTCAP %d (slow below %.2f first), HALFHUD %d, "
                    "HALFSOUND %d, SLEEP %d%s (V %.2f, W %.2f)\n", s().cap, double(s().fast), s().hud, s().sound, s().sleep,
                    s().sleep < 0 ? " (dry: counters only)" : "", double(s().sleep_v), double(s().sleep_w));
        if (s().sound == 3)
            std::printf("PILEUP-OPT HALFSOUND 3 (CRASH60-B HALFRWA, non-exact): the RWA tick 0x%08X skipped right after a skipped "
                        "0x%08X (not after a voice start, not while fading in)\n", unsigned(kRwaUpdate), unsigned(kSoundUpdate));
        if (s().rest != 0)
            std::printf("PILEUP-OPT PARTCAP_REST %d (SIXTY-OPT, non-exact%s): only parts below %.2f m/s for %d crash steps are freeze candidates\n",
                        s().rest, s().rest < 0 ? "; dry: counted, nothing frozen" : "", double(s().rest_v), s().rest < 0 ? -s().rest : s().rest);
        if (s().race > 0)
            std::printf("PILEUP-OPT RACE %d (PERF-NEXT, non-exact): HALFHUD %d / HALFSOUND %d also in other events while the player is "
                        "crashed, %s\n", s().race, s().hud, s().sound,
                        s().race == 2 ? "every crash step" : s().gov > 0 ? "only while the governor is over" : "never (RACE 1 needs B3NATIVE_PILEUP_GOV)");
        if (s().race > 0 && s().race_hud_only)
            std::printf("PILEUP-OPT RACE_HUDONLY 1 (CRASH-CPU, non-exact): in other events only HALFHUD acts; the sound manager runs every "
                        "step there (Crash Mode's HALFSOUND %d as before)\n", s().sound);
        if (s().gov > 0)
            std::printf("PILEUP-OPT GOV (CRASH60): over budget above %d ms a crash step (EMA 1/8; back under %d ms for 15 steps): "
                        "PARTCAP %d while over (else %d); HALFHUD / HALFSOUND %s\n", s().gov, s().gov - 2, s().gov_cap, s().cap,
                        s().gov_half ? "only while over" : "as set (every other step)");
        std::fflush(stdout);
        return true;
    }

    // native_play's VBlank loop: the counters every 300 game VBlanks
    void vblank_line(std::uint64_t v) const {
        if (!installed_ || v % 300 != 0) return;
        const State& t = s();
        char part[320] = "", hud[96] = "", snd[256] = "", slp[320] = "", gov[192] = "", rst[256] = "", race[96] = "";
        if (t.race > 0)
            std::snprintf(race, sizeof race, " | RACE %d: crash steps %llu (governor over %llu)", t.race, ull(t.race_steps), ull(t.race_over_steps));
        if (t.rest != 0)
            std::snprintf(rst, sizeof rst, " | REST %d%s (V %.2f): awake parts %.2f (avg/step), resting %.2f (avg/step, max %u), steps over the cap "
                          "with too few resting %llu (parts left moving %llu)", t.rest, t.rest < 0 ? " dry" : "", double(t.rest_v),
                          t.rest_steps ? double(t.rest_live_sum) / double(t.rest_steps) : 0.0,
                          t.rest_steps ? double(t.rest_cand_sum) / double(t.rest_steps) : 0.0, t.rest_cand_max, ull(t.rest_short_steps),
                          ull(t.rest_short));
        if (t.gov > 0)
            std::snprintf(gov, sizeof gov, " | GOV %d ms (cap %d, half %d): over now %d, over steps %llu of %llu, EMA %.1f ms, max EMA %.1f ms, "
                          "entries %llu", t.gov, t.gov_cap, t.gov_half, t.gov_over ? 1 : 0, ull(t.gov_over_steps), ull(t.gov_steps),
                          t.gov_ema, t.gov_max, ull(t.gov_entries));
        if (t.cap > 0)
            std::snprintf(part, sizeof part, " | PARTCAP %d%s: frozen now %u (max %u), freezes %llu, unfreezes %llu, skipped updates %llu, world "
                          "collides %llu, pairs refused %llu", t.cap, t.cap_bad ? " (OFF: the part vtable differs)" : "", t.frozen_now,
                          t.frozen_max, ull(t.freezes), ull(t.unfreezes), ull(t.skip_update), ull(t.skip_collide), ull(t.refused));
        if (t.hud > 0)
            std::snprintf(hud, sizeof hud, " | HALFHUD: skipped %llu of %llu (frames held %llu)", ull(t.hud_skipped), ull(t.hud_calls),
                          ull(b3hud_held_frames()));
        if (t.sound > 0) {
            char rwa[96] = "";
            if (t.sound == 3)
                std::snprintf(rwa, sizeof rwa, ", RWA skipped %llu of %llu, guarded %llu", ull(t.rwa_skipped), ull(t.rwa_calls),
                              ull(t.rwa_guarded));
            std::snprintf(snd, sizeof snd, " | HALFSOUND %d: skipped %llu of %llu, guarded %llu, cooldowns caught up %llu (starts in runs %llu, "
                          "in runs after a skip %llu)%s", t.sound, ull(t.snd_skipped), ull(t.snd_calls), ull(t.snd_guarded),
                          ull(t.snd_caught_up), ull(t.snd_starts), ull(t.snd_starts_after_skip), rwa);
        }
        if (t.sleep != 0) {
            const double awake = t.sleep_steps ? double(t.awake_sum) / double(t.sleep_steps) : 0.0;
            const int limit = int(ld<std::int8_t>(kRestFrames));
            if (t.sleep > 0)
                std::snprintf(slp, sizeof slp, " | SLEEP %d (V %.2f W %.2f, guest limit %d): awake %.2f (avg/step), early sleeps %llu, woken %llu "
                              "(within 1 s %llu)", t.sleep, double(t.sleep_v), double(t.sleep_w), limit, awake, ull(t.early),
                              ull(t.woken), ull(t.woken_fast));
            else
                std::snprintf(slp, sizeof slp, " | SLEEP %d dry (V %.2f W %.2f, guest limit %d): awake %.2f (avg/step), would sleep %llu, the "
                              "guest slept them itself %llu (lead avg %.1f steps), disturbed within 1 s %llu, never %llu", t.sleep,
                              double(t.sleep_v), double(t.sleep_w), limit, awake, ull(t.early), ull(t.guest_slept),
                              t.guest_slept ? double(t.lead_sum) / double(t.guest_slept) : 0.0, ull(t.woken_fast), ull(t.never));
        }
        std::printf("native_play: VBlank %llu: PILEUP-OPT crash steps %llu%s%s%s%s%s%s%s\n", ull(v), ull(t.crash_steps), part, rst, hud, snd, slp, gov,
                    race);
        std::fflush(stdout);
    }

private:
    struct Frozen {
        bool on = false;
        float age = 0;              // +0x2B4 when frozen (Update adds dt: unchanged while frozen)
        std::uint32_t vehicle = 0;  // +0x2B0
        std::uint32_t slot = 0;     // +0x2B8 (s16) and +0x2BA (type)
    };
    struct SleepSlot {   // one traffic-list entry
        b3host::gaddr veh = 0;
        int run = 0;                    // consecutive steps passing the test
        bool slept = false;             // put to sleep by SLEEP (real) / would have been (dry)
        std::uint64_t at = 0;           // ... at this sleep step
    };
    struct State {
        int cap = 0, hud = 0, sound = 0, sleep = 0;
        float fast = 4.0f, sleep_v = 1.0f, sleep_w = 0.6f;
        HookEntry next_manager = nullptr, next_allow = nullptr, next_part_update = nullptr, next_part_collide = nullptr;
        HookEntry next_hud = nullptr, next_sound = nullptr, next_voice = nullptr, next_vehicle = nullptr;
        HookEntry next_rwa = nullptr;
        // the crash condition
        b3host::gaddr mode_obj = 0, mode_vt = 0;
        bool crash_mode = false;
        // PARTCAP
        int vt_checked = 0;   // 0 not yet, 1 good
        bool cap_bad = false;
        b3host::gaddr manager = 0;
        Frozen frozen[kPool];
        unsigned frozen_now = 0, frozen_max = 0;
        // SIXTY-OPT PARTCAP_REST: per pool slot, its part (vehicle, slot) and its slow steps in a row
        int rest = 0;
        float rest_v = 0.3f;
        std::uint32_t rest_veh[kPool] = {}, rest_slot[kPool] = {};
        int rest_run[kPool] = {};
        unsigned rest_cand_max = 0;
        std::uint64_t rest_steps = 0, rest_live_sum = 0, rest_cand_sum = 0, rest_short_steps = 0, rest_short = 0;
        std::uint64_t crash_steps = 0, freezes = 0, unfreezes = 0, skip_update = 0, skip_collide = 0, refused = 0;
        // HALFHUD
        std::uint64_t hud_calls = 0, hud_skipped = 0;
        bool hud_skipped_last = false;
        // HALFSOUND
        std::uint64_t snd_calls = 0, snd_skipped = 0, snd_guarded = 0, snd_caught_up = 0, snd_starts = 0, snd_starts_after_skip = 0;
        bool snd_skipped_last = false, in_sound = false;
        std::uint32_t starts_now = 0, starts_last_run = 0;
        // HALFSOUND=3: armed by a skipped 0x289BF0, consumed by the next 0x28B160 call
        bool rwa_arm = false;
        b3host::gaddr rwa_mgr = 0;            // the CB3SoundGameModeManager of the skipped update (its fade-in)
        std::uint32_t starts_since_rwa = 0;   // voice starts since the last RWA run (anywhere)
        std::uint64_t rwa_calls = 0, rwa_skipped = 0, rwa_guarded = 0;
        // SLEEP
        b3host::gaddr sleep_mgr = 0;
        bool sleep_on = false;          // a crash step (set at the manager's Update)
        SleepSlot slots[kTrafficMax];
        std::uint64_t sleep_steps = 0, awake_sum = 0, early = 0, woken = 0, woken_fast = 0, guest_slept = 0, lead_sum = 0, never = 0;
        // GOV
        int gov = 0, gov_cap = 0, gov_half = 0;
        bool gov_over = false;
        int gov_under = 0;   // consecutive steps under the exit level
        double gov_ema = 0, gov_max = 0;
        std::chrono::steady_clock::time_point gov_last{};
        bool gov_have = false;
        std::uint64_t gov_steps = 0, gov_over_steps = 0, gov_entries = 0;
        int race = 0;
        int race_hud_only = 0;   // B3NATIVE_PILEUP_RACE_HUDONLY
        std::uint64_t race_steps = 0, race_over_steps = 0;
    };
    static State& s() { static State st; return st; }
    static unsigned long long ull(std::uint64_t x) { return static_cast<unsigned long long>(x); }
    static int env_int(const char* name, int deflt, int lo, int hi) {
        const char* e = std::getenv(name);
        if (!e || !*e) return deflt;
        const int v = std::atoi(e);
        return v < lo ? lo : v > hi ? hi : v;
    }
    template <class T> static T ld(b3host::gaddr a) { return b3host::load<T>(a); }
    static b3host::gaddr arg(const b3host::CallArgs& a, unsigned i) { return a.gpr[i].w[0]; }
    static void ret_zero(b3host::CallResult& r) { r.v0.w[0] = 0; r.v0.w[1] = 0; }

    // Crash Mode (cached per game-mode object) and the player crashed
    static bool active() {
        State& t = s();
        const b3host::gaddr stage = ld<std::uint32_t>(kGame + 0x2DA48u);
        const b3host::gaddr obj = stage ? ld<std::uint32_t>(stage + 0x1B4u) : 0u;
        if (!obj) { t.mode_obj = 0; t.crash_mode = false; return false; }
        const b3host::gaddr vt = ld<std::uint32_t>(obj);
        if (obj != t.mode_obj || vt != t.mode_vt) {   // a new game mode: ask the game once
            t.mode_obj = obj;
            t.mode_vt = vt;
            t.crash_mode = (b3host::call_guest<int>(kIsCrashMode, kGame) & 0xFF) != 0;
        }
        const bool on = t.crash_mode && ld<std::uint8_t>(kPlayerCrashing) != 0;
        b3live::crashbreaker_set_window(on);   // b3live/crashbreaker.h
        return on;
    }
    // B3NATIVE_PILEUP_RACE: another event (not Crash Mode) with the player crashed; after active() (which refreshes
    // mode_obj / crash_mode)
    static bool race_scope() {
        const State& t = s();
        return t.race > 0 && t.mode_obj != 0 && !t.crash_mode && ld<std::uint8_t>(kPlayerCrashing) != 0;
    }
    static bool half_scope() { return active() || race_scope(); }
    // B3NATIVE_PILEUP_RACE_HUDONLY: the sound half's scope (the race scope left out when HUD only)
    static bool sound_scope() { return active() || (!s().race_hud_only && race_scope()); }

    // ---- PARTCAP ----
    static Frozen identity(b3host::gaddr part) {
        Frozen f;
        f.on = true;
        f.age = ld<float>(part + 0x2B4u);
        f.vehicle = ld<std::uint32_t>(part + 0x2B0u);
        f.slot = std::uint32_t(ld<std::uint16_t>(part + 0x2B8u)) | (std::uint32_t(ld<std::uint8_t>(part + 0x2BAu)) << 16);
        return f;
    }
    static bool same(const Frozen& a, const Frozen& b) {
        return std::memcmp(&a.age, &b.age, sizeof a.age) == 0 && a.vehicle == b.vehicle && a.slot == b.slot;
    }
    static void unfreeze_all() {
        State& t = s();
        for (Frozen& f : t.frozen)
            if (f.on) { f.on = false; ++t.unfreezes; }
        t.frozen_now = 0;
    }
    // the pool index of a part address of the current manager (-1: not one)
    static int pool_index(b3host::gaddr part) {
        const State& t = s();
        if (!t.manager || part < t.manager + kParts) return -1;
        const std::uint32_t off = part - (t.manager + kParts);
        if (off % kPartSize != 0 || off / kPartSize >= kPool) return -1;
        return int(off / kPartSize);
    }
    // frozen now (a reused slot is live again at once)
    static bool frozen(b3host::gaddr part) {
        State& t = s();
        const int i = pool_index(part);
        if (i < 0 || !t.frozen[i].on) return false;
        if (!same(t.frozen[i], identity(part))) {
            t.frozen[i].on = false;
            ++t.unfreezes;
            if (t.frozen_now) --t.frozen_now;
            return false;
        }
        return true;
    }
    static void select(b3host::gaddr manager) {
        State& t = s();
        if (manager != t.manager) { unfreeze_all(); t.manager = manager; }
        if (t.vt_checked == 0) {
            t.cap_bad = ld<std::uint32_t>(kPartVtable + 0x8u) != kPartUpdate || ld<std::uint32_t>(kPartVtable + 0x18u) != kPartCollide;
            t.vt_checked = 1;
            if (t.cap_bad) std::printf("PILEUP-OPT: PARTCAP off: the part vtable 0x%08X holds %08X / %08X at +8 / +0x18\n", unsigned(kPartVtable),
                                       unsigned(ld<std::uint32_t>(kPartVtable + 0x8u)), unsigned(ld<std::uint32_t>(kPartVtable + 0x18u)));
        }
        if (t.cap_bad) return;
        const std::uint64_t mask = ld<std::uint64_t>(manager + kPartMask);
        const int cap = t.gov > 0 && t.gov_over ? t.gov_cap : t.cap;   // CRASH60 GOV: the cap while over budget
        struct Cand { float slow_key; float age; int i; };
        Cand c[kPool];
        int nc = 0;
        unsigned live = 0;   // awake, simulated
        unsigned now = 0;
        unsigned rest_now = 0;   // live parts resting k steps
        for (unsigned i = 0; i < kPool; ++i) {
            const b3host::gaddr p = manager + kParts + kPartSize * i;
            Frozen& f = t.frozen[i];
            const bool in = ((mask >> i) & 1u) != 0;
            if (f.on && (!in || !same(f, identity(p)))) { f.on = false; ++t.unfreezes; }   // gone or reused
            if (!in) t.rest_run[i] = 0;   // left the pool
            if (f.on) { ++now; continue; }
            if (!in || ld<std::uint32_t>(p) != kPartVtable) continue;
            if (ld<std::int8_t>(p + 0x216u) == -1 || ld<std::uint8_t>(p + 0x20Eu) != 0 || ld<std::uint8_t>(p + 0x4D0u) != 0) continue;
            ++live;
            const float speed = std::fabs(ld<float>(p + 0xBCu));
            bool resting = true;
            if (t.rest != 0) {   // this slot's part slow for k steps in a row
                const std::uint32_t veh = ld<std::uint32_t>(p + 0x2B0u);
                const std::uint32_t slot = std::uint32_t(ld<std::uint16_t>(p + 0x2B8u)) | (std::uint32_t(ld<std::uint8_t>(p + 0x2BAu)) << 16);
                if (t.rest_veh[i] != veh || t.rest_slot[i] != slot) {
                    t.rest_veh[i] = veh;
                    t.rest_slot[i] = slot;
                    t.rest_run[i] = 0;
                }
                t.rest_run[i] = speed < t.rest_v ? (t.rest_run[i] < 1000 ? t.rest_run[i] + 1 : 1000) : 0;
                resting = t.rest_run[i] >= (t.rest < 0 ? -t.rest : t.rest);
                if (resting) ++rest_now;
            }
            const float age = ld<float>(p + 0x2B4u);
            if (!(age > 0.0f)) continue;   // just made: never frozen
            if (!resting) continue;        // a moving part is never a candidate
            c[nc++] = {speed < t.fast ? 0.0f : 1.0f, age, int(i)};
        }
        if (t.rest != 0) {   // the counts (dry: nothing frozen below)
            ++t.rest_steps;
            t.rest_live_sum += live;
            t.rest_cand_sum += rest_now;
            if (rest_now > t.rest_cand_max) t.rest_cand_max = rest_now;
            if (live > unsigned(cap) && unsigned(nc) < live - unsigned(cap)) {
                ++t.rest_short_steps;
                t.rest_short += live - unsigned(cap) - unsigned(nc);
            }
        }
        if (live > unsigned(cap) && t.rest >= 0) {
            unsigned over = live - unsigned(cap);
            // the slow ones first, then the oldest (the pool index breaks ties: deterministic)
            for (int a = 1; a < nc; ++a)
                for (int b = a; b > 0; --b) {
                    const Cand& x = c[b - 1];
                    const Cand& y = c[b];
                    const bool swap = y.slow_key < x.slow_key || (y.slow_key == x.slow_key && (y.age > x.age || (y.age == x.age && y.i < x.i)));
                    if (!swap) break;
                    const Cand tmp = c[b - 1];
                    c[b - 1] = c[b];
                    c[b] = tmp;
                }
            for (int k = 0; k < nc && over > 0; ++k, --over) {
                t.frozen[c[k].i] = identity(manager + kParts + kPartSize * std::uint32_t(c[k].i));
                ++t.freezes;
                ++now;
            }
        }
        t.frozen_now = now;
        if (now > t.frozen_max) t.frozen_max = now;
    }
    // CRASH60 GOV: the crash steps' wall time (between two manager updates) and the over-budget state
    static void gov_step(bool crashed, bool publish) {   // (publish: Crash Mode's crash; PERF-NEXT RACE's runs it unpublished)
        State& t = s();
        if (t.gov <= 0) return;
        const auto now = std::chrono::steady_clock::now();
        if (!crashed) {
            t.gov_have = false;
            t.gov_over = false;
            t.gov_under = 0;
            b3live::pileup_gov_over().store(false, std::memory_order_relaxed);
            return;
        }
        if (t.gov_have) {
            const double ms = std::chrono::duration<double, std::milli>(now - t.gov_last).count();
            if (ms > 0.0 && ms < 250.0) {   // (a pause, a load: not a step's time)
                t.gov_ema = t.gov_ema <= 0.0 ? ms : t.gov_ema + (ms - t.gov_ema) / 8.0;
                if (t.gov_ema > t.gov_max) t.gov_max = t.gov_ema;
                ++t.gov_steps;
                if (!t.gov_over && t.gov_ema > double(t.gov)) {
                    t.gov_over = true;
                    t.gov_under = 0;
                    ++t.gov_entries;
                } else if (t.gov_over) {
                    t.gov_under = t.gov_ema < double(t.gov - 2) ? t.gov_under + 1 : 0;
                    if (t.gov_under >= 15) t.gov_over = false;
                }
                if (t.gov_over) ++t.gov_over_steps;
            }
        }
        t.gov_last = now;
        t.gov_have = true;
        b3live::pileup_gov_over().store(publish && t.gov_over, std::memory_order_relaxed);   // crashsub.cpp CRASH_SUBSTEP_GOV
    }
    // GOV_HALF: the half-rate options act only while over budget
    static bool half_now() {
        const State& t = s();
        if (t.race > 0 && !t.crash_mode) return t.race == 2 || (t.gov > 0 && t.gov_over);   // PERF-NEXT RACE (after half_scope)
        return !(t.gov > 0 && t.gov_half && !t.gov_over);
    }
    static void on_manager_update(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        const bool crashed = active();
        const bool race = !crashed && race_scope();
        gov_step(crashed || race, crashed);
        if (race) {
            ++t.race_steps;
            t.race_over_steps += t.gov_over;
        }
        if (crashed) {
            ++t.crash_steps;
            if (t.cap > 0) select(arg(a, 0));
            if (t.sleep != 0) sleep_scan(arg(a, 0));
        } else {
            if (t.frozen_now) unfreeze_all();
            if (t.rest != 0)   // the runs restart with the next crash
                for (int& k : t.rest_run) k = 0;
            if (t.sleep_on) sleep_reset();
        }
        t.next_manager(a, r);
    }
    static void on_allow_collision(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        if (t.frozen_now) {
            const b3host::gaddr ba = arg(a, 1), bb = arg(a, 2);
            for (const b3host::gaddr b : {ba, bb})
                if (ld<std::int8_t>(b) == 7 && frozen(ld<std::uint32_t>(b + 0xCu))) {
                    ++t.refused;
                    ret_zero(r);
                    return;
                }
        }
        t.next_allow(a, r);
    }
    static void on_part_update(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        if (t.frozen_now && ld<std::uint8_t>(arg(a, 0) + 0x4D0u) == 0 && frozen(arg(a, 0))) { ++t.skip_update; return; }
        t.next_part_update(a, r);
    }
    static void on_part_collide(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        if (t.frozen_now && frozen(arg(a, 0))) { ++t.skip_collide; return; }
        t.next_part_collide(a, r);
    }

    // ---- SLEEP ----
    static float ldf(b3host::gaddr a) { return ld<float>(a); }
    static void sleep_reset() {
        State& t = s();
        for (SleepSlot& sl : t.slots) sl = SleepSlot{};
        t.sleep_on = false;
        t.sleep_mgr = 0;
    }
    // crashed traffic with its physics on (func_00250350 runs Update only then)
    static bool traffic_live(b3host::gaddr v) { return ld<std::uint8_t>(v + 0x210u) != 0 && ld<std::uint8_t>(v + 0x242Cu) != 0; }
    // at the manager's Update (a crash step): the awake count, the wakes of the early sleepers (real) or what became of
    // the would-sleeps (dry)
    static void sleep_scan(b3host::gaddr mgr) {
        State& t = s();
        if (mgr != t.sleep_mgr) { sleep_reset(); t.sleep_mgr = mgr; }
        t.sleep_on = true;
        ++t.sleep_steps;
        const std::int32_t nraw = ld<std::int32_t>(mgr + kTrafficN);
        const unsigned n = nraw < 0 ? 0u : nraw > int(kTrafficMax) ? kTrafficMax : unsigned(nraw);
        for (unsigned i = 0; i < kTrafficMax; ++i) {
            SleepSlot& sl = t.slots[i];
            const b3host::gaddr v = i < n ? ld<std::uint32_t>(mgr + kTraffic + 4u * i) : 0u;
            if (v != sl.veh) { sl = SleepSlot{}; sl.veh = v; }
            if (!v || !traffic_live(v)) { sl.run = 0; sl.slept = false; continue; }
            const bool asleep = ld<std::uint8_t>(v + 0x20Eu) != 0;
            if (!asleep) ++t.awake_sum;
            if (!sl.slept) continue;
            const std::uint64_t age = t.sleep_steps - sl.at;
            if (t.sleep > 0) {   // put to sleep by SLEEP: awake again?
                if (!asleep) {
                    ++t.woken;
                    if (age <= kSleepWindow) ++t.woken_fast;
                    sl.slept = false;
                    sl.run = 0;
                }
            } else {             // dry: the guest's own sleep, a disturbance, or never
                if (asleep) {
                    ++t.guest_slept;
                    t.lead_sum += age;
                    sl.slept = false;
                } else if (age <= kSleepWindow && (ld<std::uint8_t>(v + 0x211u) != 0 || !(ldf(v + 0xBCu) < t.sleep_v))) {
                    ++t.woken_fast;
                    sl.slept = false;
                    sl.run = 0;
                } else if (age > 10u * kSleepWindow) {
                    ++t.never;
                    sl.slept = false;
                }
            }
        }
    }
    // the guest's level-with-world / all-wheels-down tests (Update :226-268) on host floats
    static bool level_or_down(b3host::gaddr v) {
        const b3host::gaddr cc4 = ld<std::uint32_t>(v + 0xCC4u), m = ld<std::uint32_t>(v + 0x204u);
        if (!cc4 || !m) return false;
        int nw = ld<std::int8_t>(v + 0x1169u);
        nw = nw < 0 ? 0 : nw > 4 ? 4 : nw;
        bool all_down = true, all_off = true;
        for (int w = 0; w < nw; ++w) {
            if (ld<std::int8_t>(cc4 + 0x4ACu + std::uint32_t(w)) == 3) continue;
            all_off = false;
            if (ld<std::uint8_t>(v + 0x820u + 0xC0u * std::uint32_t(w) + 0xB3u) == 0) all_down = false;
        }
        if (all_off) all_down = false;
        if (all_down) return true;
        auto dot = [](b3host::gaddr a, b3host::gaddr b) {
            return ldf(a) * ldf(b) + ldf(a + 4u) * ldf(b + 4u) + ldf(a + 8u) * ldf(b + 8u);
        };
        if (ld<std::uint8_t>(v + 0x212u) != 0) {   // the body touching: its axis +0x170 along one of the matrix rows
            const b3host::gaddr ax = v + 0x170u;
            return std::fabs(dot(ax, m + 0x10u)) > 0.99f || std::fabs(dot(ax, m + 0x20u)) > 0.99f || std::fabs(dot(ax, m)) > 0.99f;
        }
        for (int w = 0; w < nw; ++w) {
            const b3host::gaddr wh = v + 0x820u + 0xC0u * std::uint32_t(w);
            if (ld<std::uint8_t>(wh + 0xB3u) != 0 && dot(m + 0x10u, wh + 0x20u) < 0.98f) return false;
        }
        return true;
    }
    // after CB3VehiclePhysics::Update: the test, then the guest's sleep entry (real) or the count (dry)
    static void on_vehicle_update(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        t.next_vehicle(a, r);
        if (!t.sleep_on || !t.sleep_mgr) return;
        const b3host::gaddr v = arg(a, 0);
        int i = -1;
        for (unsigned k = 0; k < kTrafficMax; ++k)
            if (t.slots[k].veh == v) { i = int(k); break; }
        if (i < 0) return;   // not in the traffic list (a race car, the player's)
        SleepSlot& sl = t.slots[i];
        if (sl.slept) return;
        const b3host::gaddr cc4 = ld<std::uint32_t>(v + 0xCC4u);
        const float w2 = t.sleep_w * t.sleep_w;
        const float dx = ldf(v + 0xD0u), dy = ldf(v + 0xD4u), dz = ldf(v + 0xD8u);
        const bool pass = traffic_live(v) && ld<std::uint32_t>(v + 0x2424u) == 0 && ld<std::uint8_t>(v + 0x20Eu) == 0 &&
                          ld<std::uint8_t>(v + 0x211u) == 0 && ld<std::int8_t>(v + 0x1354u) > 0 && ldf(v + 0xBCu) < t.sleep_v &&
                          dx * dx + dy * dy + dz * dz < w2 && cc4 != 0 && ldf(kGameClock) > ldf(cc4 + 0xFF0u + 0xCu) && level_or_down(v);
        if (!pass) { sl.run = 0; return; }
        const int k = t.sleep < 0 ? -t.sleep : t.sleep;
        if (++sl.run < k) return;
        ++t.early;
        sl.slept = true;
        sl.at = t.sleep_steps;
        if (t.sleep < 0) return;   // dry: nothing written
        int nw = ld<std::int8_t>(v + 0x1169u);
        nw = nw < 0 ? 0 : nw > 4 ? 4 : nw;
        for (int w = 0; w < nw; ++w) b3host::store<float>(v + 0x820u + 0xC0u * std::uint32_t(w) + 0x5Cu, 0.0f);
        b3host::store<std::uint8_t>(v + 0x20Eu, 1u);
    }

    // ---- HALFHUD ----
    static void on_hud_render(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        if (!half_scope() || !half_now()) { t.hud_skipped_last = false; t.next_hud(a, r); return; }
        ++t.hud_calls;
        if (!t.hud_skipped_last) {
            t.hud_skipped_last = true;
            ++t.hud_skipped;
            b3hud_hold_frame();
            return;
        }
        t.hud_skipped_last = false;
        t.next_hud(a, r);
    }

    // ---- HALFSOUND ----
    static void on_voice_start(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        if (t.in_sound) ++t.starts_now;
        ++t.starts_since_rwa;   // any start (the physics' impact voices become real inside RWA Start)
        t.next_voice(a, r);
    }
    static void run_sound(const b3host::CallArgs& a, b3host::CallResult& r, bool after_skip) {
        State& t = s();
        t.starts_now = 0;
        t.in_sound = true;
        t.next_sound(a, r);
        t.in_sound = false;
        t.starts_last_run = t.starts_now;
        t.snd_starts += t.starts_now;
        if (after_skip) t.snd_starts_after_skip += t.starts_now;
    }
    static void on_sound_update(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        t.rwa_arm = false;   // armed only by the skip below
        if (!sound_scope() || (!t.snd_skipped_last && !half_now())) { t.snd_skipped_last = false; t.starts_last_run = 0; run_sound(a, r, false); return; }
        ++t.snd_calls;
        const b3host::gaddr m = arg(a, 0);
        if (!t.snd_skipped_last) {
            const bool fading = ld<std::uint8_t>(m + kFadeIn) <= 10;
            if (!fading && (t.sound == 2 || t.starts_last_run == 0)) {
                t.snd_skipped_last = true;
                ++t.snd_skipped;
                t.rwa_arm = t.sound == 3;   // the next RWA tick (func_00131F90 :63) may skip with it
                t.rwa_mgr = m;
                return;
            }
            ++t.snd_guarded;
            run_sound(a, r, false);
            return;
        }
        // the run after a skipped step: the crash manager's cooldowns counted down once for the skipped call first
        const b3host::gaddr c = m + kCrashMgr;
        auto tick = [](b3host::gaddr x) {
            const std::uint8_t v = b3host::load<std::uint8_t>(x);
            if (v != 0) b3host::store<std::uint8_t>(x, std::uint8_t(v - 1));
        };
        for (std::uint32_t o = 0x8C2u; o <= 0x8D0u; ++o) tick(c + o);
        for (std::uint32_t o = 0; o < 8u; ++o) tick(c + 0x514u + o);
        ++t.snd_caught_up;
        t.snd_skipped_last = false;
        run_sound(a, r, true);
    }
    // HALFSOUND=3: func_0028B160 skipped whole (a void function: nothing returned, as the part hooks) when armed by the
    // skipped 0x289BF0 just before, no voice started since the last run, the fade-in done
    static void on_rwa_update(const b3host::CallArgs& a, b3host::CallResult& r) {
        State& t = s();
        const bool armed = t.rwa_arm;
        t.rwa_arm = false;
        if (armed && t.sound == 3) {
            ++t.rwa_calls;
            if (t.starts_since_rwa == 0 && t.rwa_mgr && ld<std::uint8_t>(t.rwa_mgr + kFadeIn) > 10 && sound_scope() && half_now()) {
                ++t.rwa_skipped;
                return;
            }
            ++t.rwa_guarded;
        }
        t.next_rwa(a, r);
        t.starts_since_rwa = 0;
    }

    bool installed_ = false;
};

}  // namespace b3native

#endif
