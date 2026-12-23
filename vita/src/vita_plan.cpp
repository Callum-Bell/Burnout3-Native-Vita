// The run plan (vita_plan.h): the plan engine, the "boot" plan, PLAY (play_item: free play, what a player's launch runs)
// and the race items PLAY is built on. Development items come from a local file (B3VITA_DEV_PLANS); without them a
// launch at or past B3VITA_PLAN_COUNT (or past the plan's end) runs PLAY.
#include "vita_plan.h"

#include <algorithm>

#include <cctype>    // (development items)
#include <cstdint>
#include <cstdlib>
#include <cstring>   // play_item_settings_env
#include <ctime>
#include <filesystem>     // (development items)
#include <string>
#include <system_error>   // (development items)

#ifndef B3VITA_PLAN
#define B3VITA_PLAN "race"
#endif
#ifndef B3VITA_DISC
#define B3VITA_DISC "ux0:data/burnout3/disc"
#endif
#ifndef B3VITA_DEV_PLANS
#define B3VITA_DEV_PLANS 0
#endif

#ifdef B3VITA_CARD_FILE
// the test card: a profile-1.sav (a local save; never committed), embedded by the assembler
__asm__(".section .rodata\n.balign 16\n.global b3vita_card_begin\nb3vita_card_begin:\n.incbin \"" B3VITA_CARD_FILE "\"\n"
        ".global b3vita_card_end\nb3vita_card_end:\n.byte 0\n.text\n");
extern "C" const unsigned char b3vita_card_begin[], b3vita_card_end[];
#endif

namespace b3vita {

const unsigned char* card_data() {
#ifdef B3VITA_CARD_FILE
    return b3vita_card_begin;
#else
    return nullptr;
#endif
}
std::size_t card_size() {
#ifdef B3VITA_CARD_FILE
    return std::size_t(b3vita_card_end - b3vita_card_begin);
#else
    return 0;
#endif
}

namespace {

// The scripted race: the intro movies skipped with Start, Start on the title, then a press every 150 VBlanks through
// LOAD PROFILE, Single Event, Race, options and Select Car, Cross held to accelerate. B3VITA_KEYS1: the older slower
// script. SDL scancodes: 41 Escape = Start, 29 Z = Cross, 81 Down. Race VBlanks below are the old script's minus kRaceShift.
#ifdef B3VITA_KEYS1
constexpr int kRaceShift = 0;
#else
constexpr int kRaceShift = 18549;
#endif
// a VBlank of the old (race_check.sh) timeline from the race on, in this build's timeline
std::string rv(int v) { return std::to_string(v - kRaceShift); }
std::string race_keys() {
#ifndef B3VITA_KEYS1
    return "395:41:1,405:41:0,450:41:1,460:41:0,525:41:1,535:41:0,800:41:1,810:41:0,950:29:1,960:29:0,1100:29:1,1110:29:0,"
           "1250:81:1,1260:81:0,1400:29:1,1410:29:0,1550:29:1,1560:29:0,1700:29:1,1710:29:0,1850:29:1";
#endif
    std::string k = "9000:41:1,9010:41:0";
    for (int v : {15500, 16300}) k += "," + std::to_string(v) + ":29:1," + std::to_string(v + 10) + ":29:0";
    k += ",17900:81:1,17910:81:0,18300:29:1,18310:29:0";
    for (int v : {19100, 19900}) k += "," + std::to_string(v) + ":29:1," + std::to_string(v + 10) + ":29:0";
    k += ",20400:29:1";
    return k;
}

// One headless race run as race_check.sh's (unpaced unless pace_from > 0), ending at VBlank `end`
void race_run(std::vector<std::string>& args, std::vector<std::string>& env, int end, int pace_from) {
    if (end > 9000) end -= kRaceShift;   // a race end (the front-end items' ends, 2400 / 7000, stay)
    args = {"--game", B3VITA_DISC, "--headless", "--keys", race_keys(), "--record-pad", "ux0:data/burnout3/logs/pads.txt"};
    if (pace_from > 0) {
        args.push_back("--pace-from");
        args.push_back(std::to_string(pace_from));
    } else {
        args.push_back("--no-pace");
    }
    env = {"B3NATIVE_MAX_VBLANKS=" + std::to_string(end), "B3HOST_FATAL_ABORT=1", "B3NATIVE_SAVES_ROOT=ux0:data/burnout3/card",
           "B3NATIVE_CARD_PRESENT_VBLANK=270", "B3PORT_RENDER=vita", "B3NATIVE_STALL_S=0",
           // the sampler (vita_main.cpp): the front end's profile apart from the race's (its driving from 20500)
           "B3VITA_PROF=1", "B3VITA_PROF_SPLIT=" + rv(20500),
           // the guest RAM hash every 600 VBlanks (B3VITA_RAM_HASH): runs of two builds compared (the fine hashes end before the
           // race, so they stay out of its timing)
           "B3VITA_RAM_HASH=30:" + std::to_string(kRaceShift ? 1950 : 3000),
           // the packet heaps out of the hashes (tools/native/packet_skip.h), the DMA ring's ends to 0x900000 / 0xA00000 too: with
           // B3NATIVE_TRACK_LITE the ring's last bytes keep older packets (tools/native/track_lite.h). Compare runs of one mask only
           "B3NATIVE_RAM_HASH_IGNORE=800000-840000,8D0000-900000,900000-940000,9D0000-A00000",
           // the headless stand-in even in a picture build (vita_render.cpp; item 8 takes it out)
           "B3VITA_STUB_RENDER=1"};
#ifdef B3VITA_DUMP_AT
    env.push_back("B3VITA_RAM_DUMP=" B3VITA_DUMP_AT);   // vita/CMakeLists.txt B3VITA_DUMP_AT
#endif
}

// The port hooks that drop renderer packets and keep the state (proven by masked hashes and identical pictures):
// - the vehicle renderer (tools/native/packet_lite.h): RenderObject / RenderDeformedObject, VU0 entry 251 kept;
// - the track renderer (tools/native/track_lite.h): RenderMesh / its SPR cache's Flush, the frustum test lean
//   (entry 323's vi1 alone: tests/test_track_lite.cpp).
void proved_hooks(std::vector<std::string>& env) {
    env.push_back("B3NATIVE_PACKET_LITE=21FBB0,21F790");
    env.push_back("B3NATIVE_PACKET_LITE_VU=251");
    env.push_back("B3NATIVE_TRACK_LITE=26AF50,26B1C0");
    env.push_back("B3NATIVE_TRACK_LITE_VU=lean");
}

// the development items' helpers (B3VITA_DEV_PLANS_INC)
#if B3VITA_DEV_PLANS
#define B3VITA_DEV_PART 0
#include B3VITA_DEV_PLANS_INC
#endif

// A picture item's renderer stage log under its own name (B3_PERF_LOG is one fixed file otherwise: later picture
// items in a session would overwrite it)
static void own_perf_log(std::vector<std::string>& env, int item) {
    for (std::string& kv : env)
        if (kv.rfind("B3_PERF_LOG=", 0) == 0) kv = "B3_PERF_LOG=ux0:data/burnout3/logs/rperf_" + std::to_string(item) + ".txt";
}

// Native mode: the runtime switches each native stage adds, by the stages the eboot was built with (-DB3NM_<STAGE>=1,
// vita/CMakeLists.txt B3NM_STAGES), e.g. `#if B3NM_RENDER` ... `#endif` around its env lines
void native_switches(std::vector<std::string>& env) {
#if B3NM_AUDIO
    // the IOP side and the SPU2 mixer on a worker one VBlank behind (src/native/platform_rwa.cpp); with it the
    // one-thread mixer (the split mixer is not deterministic run to run, and its worker would share core 2)
    env.erase(std::remove(env.begin(), env.end(), std::string("B3_SPU_SPLIT=1")), env.end());
    env.erase(std::remove_if(env.begin(), env.end(), [](const std::string& kv) { return kv.rfind("B3_SPU_WORKER_CORE=", 0) == 0; }), env.end());
#endif
    // the hot race functions as native C++ behind port hooks (src/native/native_hot, config/native_hot.txt "all" = the
    // 14 that pay under FLOATS), each checked against the generated function
    env.push_back("B3NATIVE_HOT=all");
    // (B3_SPU_FETCH=0 is not set: the exact-audio fetch costs about the same)
    (void)env;
}

// The input fixes PLAY turns on; the plan items built on play_item take them out again (play_item_settings_env)
constexpr const char* kOwnPlaySwitches[] = {"B3NATIVE_PAGE_CLOSE_CAP", "B3VITA_REAR_DRIVING", "B3NATIVE_PAGE_SECTION_EDGE",
                                            "B3NATIVE_PAGE_LATCH", "B3NATIVE_LAG_PAGE_SKIP", "B3NATIVE_SAVE_BUBBLE_BUSY"};

}  // namespace

#ifndef B3VITA_PLAN_START
#define B3VITA_PLAN_START 0
#endif
bool plan_item(int index, std::string& name, std::vector<std::string>& args, std::vector<std::string>& env) {
    index += B3VITA_PLAN_START;   // vita/CMakeLists.txt: a session that starts at item N
    const std::string plan = B3VITA_PLAN;
    if (plan == "race") {
        // The race plan by item number. The items here are the chain PLAY is built on (play_item: 926 <- 621 <- 26 <-
        // 21 <- 17 <- 13 <- 9 <- 8), each adding its switches to the one before; the device-test items between them come
        // from the development file (B3VITA_DEV_PLANS), part by part, so the switch keeps one item order in either build.
#if !B3VITA_DEV_PLANS
        if (index == 20) return false;   // (its base item 16 is a development item)
#endif
        switch (index) {
#if B3VITA_DEV_PLANS
#define B3VITA_DEV_PART 1
#include B3VITA_DEV_PLANS_INC
#endif
        // 8: the picture (an eboot built with B3VITA_RENDER=1): the race script with the renderer, unpaced, to VBlank
        // 21000; the display saved at five VBlanks (b3gfx_gxm.cpp B3VITA_SHOTS: logs/shot_<VBlank>.raw, 960x544 RGBA)
        case 8:
            name = "picture";
            race_run(args, env, 21900, 0);
            args.erase(std::remove(args.begin(), args.end(), std::string("--headless")), args.end());
            env.erase(std::remove(env.begin(), env.end(), std::string("B3VITA_STUB_RENDER=1")), env.end());
            env.push_back("B3VITA_TLS_FAST=1");
            env.push_back("B3_SPU_SPLIT=1");
            env.push_back("B3VITA_SHOTS=" + rv(20700) + "," + rv(20900) + "," + rv(21200) + "," + rv(21500) + "," + rv(21800));   // the race
            // the speed settings: the game thread alone on core 0, the renderer's loop (the main thread) on 1, the
            // mixer's worker on 2, the packet skips proved on the PC
            env.push_back("B3VITA_PIN=1");
            env.push_back("B3VITA_MAIN_CORE=1");
            env.push_back("B3_SPU_WORKER_CORE=2");
            env.push_back("B3NATIVE_SKIP_PACKETS=26A610,26BAA0");
            env.push_back("B3VITA_GXM_PROBE=1");   // the GPU cost split (b3gfx_gxm.cpp): every 300 frames another mode
            return true;
        // 9: item 8 without the probe: the shots as the player sees them
        case 9:
            plan_item(index - 1 - B3VITA_PLAN_START, name, args, env);
            name = "picture_plain";
            env.erase(std::remove(env.begin(), env.end(), std::string("B3VITA_GXM_PROBE=1")), env.end());
            return true;
#if B3VITA_DEV_PLANS
#define B3VITA_DEV_PART 2
#include B3VITA_DEV_PLANS_INC
#endif
        // 13: the picture (item 9) with the proved hooks, the specialised VU0 launches (B3_VU0_SPEC=1) and the scene
        // capture's phases in the log
        case 13:
            plan_item(9 - B3VITA_PLAN_START, name, args, env);
            name = "picture_fast";
            proved_hooks(env);
            env.push_back("B3_VU0_SPEC=1");
            env.push_back("B3PORT_SCENE_PHASES=1");
            env.push_back("B3_PERF_LOG=ux0:data/burnout3/logs/rperf.txt");   // the renderer's per-stage frame times
            return true;
#if B3VITA_DEV_PLANS
#define B3VITA_DEV_PART 3
#include B3VITA_DEV_PLANS_INC
#endif
        // 17: the native picture: item 13 plus native_switches() (the runtime switches of the stages built in)
        case 17:
            plan_item(13 - B3VITA_PLAN_START, name, args, env);
            name = "picture_native";
            native_switches(env);
            return true;
#if B3VITA_DEV_PLANS
#define B3VITA_DEV_PART 4
#include B3VITA_DEV_PLANS_INC
#endif
        // 20 / 21: items 16 / 17 with the game's own 30 Hz race step (B3NATIVE_STEP_HZ=30, tools/native/step_rate.h: a tick
        // covers 2 VBlanks) and the phase / game-speed meter (B3NATIVE_PHASES=1)
        case 20: case 21:
            plan_item((index == 20 ? 16 : 17) - B3VITA_PLAN_START, name, args, env);
            name += "_30hz";
            env.push_back("B3NATIVE_STEP_HZ=30");
            env.push_back("B3NATIVE_PHASES=1");
            if (index == 21) {
                // the capture worker off the renderer's core 1 (priority 159), the feed decoder and the shader compile worker on core 3;
                // core 2 keeps the audio and effects workers
                env.push_back("B3NATIVE_CAPTURE_CORE=3");
                env.push_back("B3NATIVE_CAPTURE_PRIO_AT=159");
                env.push_back("B3NATIVE_FEED_CORE=3");
                env.push_back("B3VITA_GXM_COMPILE_CORE=3");
                env.push_back("B3_VIEW_SPLIT=1");
            }
            return true;
#if B3VITA_DEV_PLANS
#define B3VITA_DEV_PART 5
#include B3VITA_DEV_PLANS_INC
#endif
        // 26 / 27: item 21 in the 60 FPS present mode (B3NATIVE_PRESENT=60: the race drawn every VBlank, interpolated between
        // the last two ticks; menus on new ticks only) with the feed decoder on core 3. 26: the 3D at 720 x 408 upscaled;
        // 27: the 3D at 960 x 544. Both with item 8's five race shots.
        case 26: case 27:
            // based on item 21 (the picture at 30 Hz, audio mode 1): the separate sound-half thread (audio mode 2) aborted in the race
            plan_item(21 - B3VITA_PLAN_START, name, args, env);
            name += index == 26 ? "_sixty720" : "_sixty960";
            env.push_back("B3NATIVE_PRESENT=60");
            env.push_back("B3NATIVE_FEED_CORE=3");
            env.push_back(index == 26 ? "B3VITA_3D_SCALE=720" : "B3VITA_3D_SCALE=960");
            own_perf_log(env, index);
            return true;
#if B3VITA_DEV_PLANS
#define B3VITA_DEV_PART 6
#include B3VITA_DEV_PLANS_INC
#endif
        // 621-624: item 26 as a long race with the shipped 60-mode settings (lag bound 3 polls, feed decoder on cores 1 / 3, the
        // async log, B3_VIEW_SPLIT=1, no profilers). 621: PLAY's base; 622: no reprojection; 623: + the game thread's sampler;
        // 624: + the render thread's marks. 623 / 624 are not timing items.
        case 621: case 622: case 623: case 624: {
            plan_item(26 - B3VITA_PLAN_START, name, args, env);
            static const char* const suffix[] = {"_u4", "_u4noreproj", "_u4prof", "_u4rprof"};
            name += suffix[index - 621];
            auto set = [&env](const char* key, const char* value) {   // the base item's value replaced
                const std::string k = std::string(key) + "=";
                env.erase(std::remove_if(env.begin(), env.end(), [&k](const std::string& kv) { return kv.rfind(k, 0) == 0; }), env.end());
                env.push_back(k + value);
            };
            set("B3NATIVE_MAX_VBLANKS", std::to_string(21900 + 2400 - kRaceShift).c_str());
            set("B3NATIVE_LAG_POLLS", "3");
            set("B3VITA_PROF", "0");
            set("B3VITA_GPU_CLASSLOG", "0");
            set("B3NATIVE_FEED_CORE", "13");
            set("B3VITA_LOG_ASYNC", "1");
            set("B3_VIEW_SPLIT", "1");
            env.erase(std::remove_if(env.begin(), env.end(), [](const std::string& kv) { return kv.rfind("B3NATIVE_SIXTY_REPROJ=", 0) == 0; }),
                      env.end());   // (unset: the shipped default)
            if (index == 622) set("B3NATIVE_SIXTY_REPROJ", "0");
            const std::string fine_end = std::to_string(kRaceShift ? 1950 : 3000);
            set("B3VITA_RAM_HASH", ("30:" + fine_end + ":" + fine_end).c_str());
            set("B3VITA_FLIP_LOG", ("ux0:data/burnout3/logs/flips_" + std::to_string(index) + ".txt").c_str());
            if (index == 623) {
                set("B3VITA_PROF", "2850");
                set("B3NATIVE_HOOK_COUNT", "600");
            }
            if (index == 624) {
                set("B3VITA_RPROF", "2700");
                set("B3VITA_RPROF_UNTIL", "5700");
            }
            own_perf_log(env, index);
            return true;
        }
#if B3VITA_DEV_PLANS
#define B3VITA_DEV_PART 7
#include B3VITA_DEV_PLANS_INC
#endif
        // 926-935: the defaults a player gets (vita_main.cpp's kDefaults) with the 3D at 960. Race items are based on 621, walk
        // items on the front-end walk 806 (a development item). Each writes flips_<item>.txt, rperf_<item>.txt and
        // logs/audio_<item>.raw. 926: PLAY's base; 927: the menus; 928-931: one old lever each back on; 932 / 933: every
        // lever back on; 934 / 935: 926 / 932 with RAM hashes every 60 VBlanks (the levers are exact: the hashes must match).
        case 926: case 927: case 928: case 929: case 930: case 931: case 932: case 933: case 934: case 935: {
            const int k = index - 926;
            const bool walk = index == 927 || index == 933;
            if (!plan_item((walk ? 806 : 621) - B3VITA_PLAN_START, name, args, env)) return false;
            const std::size_t cut = name.rfind(walk ? "_fe12" : "_u4");
            static const char* const suffix[] = {"_aud1race", "_aud1walk", "_aud1racehyb", "_aud1racefe9", "_aud1racee1f", "_aud1raceb2",
                                                 "_aud1raceold", "_aud1walkold", "_aud1hash", "_aud1hashold"};
            name = (cut == std::string::npos ? name : name.substr(0, cut)) + suffix[k];
            auto set = [&env](const char* key, const char* value) {   // the base item's value replaced
                const std::string kk = std::string(key) + "=";
                env.erase(std::remove_if(env.begin(), env.end(), [&kk](const std::string& kv) { return kv.rfind(kk, 0) == 0; }), env.end());
                env.push_back(kk + value);
            };
            auto unset = [&env](const char* key) {   // the base item's value dropped: vita_main.cpp's default
                const std::string kk = std::string(key) + "=";
                env.erase(std::remove_if(env.begin(), env.end(), [&kk](const std::string& kv) { return kv.rfind(kk, 0) == 0; }), env.end());
            };
            // the kDefaults levers as the defaults give them (whatever the base items said), then each item's
            for (const char* key : {"B3VITA_AUDIO_OUT", "B3NATIVE_SIXTY_HYBRID", "B3NATIVE_EVENT_WAKE", "B3NATIVE_FAST_CLOCK", "B3NATIVE_FX_OFFCORE",
                                    "B3NATIVE_FEED_DIRECT", "B3_SPU_WORKER_WAKE", "B3NATIVE_AUDIO_BLOCK", "B3NATIVE_ROUTE_KEY", "B3NATIVE_SIXTY_REPLAY",
                                    "B3NATIVE_RESB", "B3VITA_SHOTS", "B3VITA_SHOT_TAG", "B3NATIVE_AUDIO_TIMES"})
                unset(key);
            const bool old = index == 932 || index == 933 || index == 935;
            if (old || index == 928) set("B3NATIVE_SIXTY_HYBRID", "1");
            if (old || index == 929) {
                set("B3NATIVE_EVENT_WAKE", "1");
                set("B3NATIVE_FAST_CLOCK", "1");
            }
            if (old || index == 930) {
                set("B3NATIVE_FX_OFFCORE", "1");
                set("B3NATIVE_FEED_DIRECT", "1");
            }
            if (old || index == 931) {
                set("B3NATIVE_AUDIO_BLOCK", "256");
                set("B3_SPU_WORKER_WAKE", "1");
            }
            if (old) set("B3NATIVE_ROUTE_KEY", "1");
            set("B3VITA_3D_SCALE", "960");   // (the 3D at 960 as PLAY runs it; base item 26 says 720)
            const std::string logs = "ux0:data/burnout3/logs/";
            const std::string item = std::to_string(index);
            if (index == 934 || index == 935) set("B3VITA_RAM_HASH", ("60:" + std::to_string(21900 + 2400 - kRaceShift)).c_str());
            set("B3NATIVE_AUDIO_RAW", (logs + "audio_" + item + ".raw").c_str());
            set("B3VITA_FLIP_LOG", (logs + "flips_" + item + ".txt").c_str());
            own_perf_log(env, index);
            return true;
        }
#if B3VITA_DEV_PLANS
#define B3VITA_DEV_PART 8
#include B3VITA_DEV_PLANS_INC
#endif
        default: return false;
        }
    }
    if (plan == "boot") {   // a short boot: the front end's movies to the title (VBlank 9000)
        if (index > 0) return false;
        name = "boot";
        race_run(args, env, 9000, 0);
        return true;
    }
    return false;
}

// Free play: a launch with no args.txt, at or past the plan's count or its end, runs PLAY: case 926 (the player's
// defaults) with everything a scripted measurement adds taken out (no key script, no end, no hashes, profilers, probes,
// shots or test logs); the rear touch, MSAA and blur sizes come from the settings page (vita_main.cpp's PLAY bridge);
// the saves in ux0:data/burnout3/card. The switches play_item sets before the bridge, for plan items built on it:
void play_item_settings_env(std::vector<std::string>& env) {
    for (const char* kv : {"B3VITA_MSAA=4", "B3VITA_REAR_TOUCH=1"}) {
        const std::string k(kv, std::size_t(std::strchr(kv, '=') - kv) + 1);
        env.erase(std::remove_if(env.begin(), env.end(), [&k](const std::string& e) { return e.rfind(k, 0) == 0; }), env.end());
        env.push_back(kv);
    }
    env.erase(std::remove(env.begin(), env.end(), std::string("B3VITA_GXM_ZOOMBLUR=0")), env.end());   // the blur-off is PLAY's only
    for (const char* key : kOwnPlaySwitches) {   // PLAY's own input fixes out
        const std::string k = std::string(key) + "=";
        env.erase(std::remove_if(env.begin(), env.end(), [&k](const std::string& e) { return e.rfind(k, 0) == 0; }), env.end());
    }
}

void play_item(std::string& name, std::vector<std::string>& args, std::vector<std::string>& env) {
    args.clear();
    env.clear();
    if (!plan_item(926 - B3VITA_PLAN_START, name, args, env)) race_run(args, env, 9000, 0);   // (another plan: the race's own setup)
    name = "play";
    {   // the arguments: the disc and nothing a script adds
        std::vector<std::string> a;
        for (std::size_t i = 0; i < args.size(); ++i) {
            const std::string& s = args[i];
            if (s == "--keys" || s == "--record-pad" || s == "--pace-from" || s == "--quit-after") { ++i; continue; }   // (and their values)
            if (s == "--no-pace" || s == "--headless") continue;
            a.push_back(s);
        }
        args = a;
    }
    auto drop = [&env](const char* prefix) {   // every NAME=VALUE whose name starts with `prefix`
        const std::string p = prefix;
        env.erase(std::remove_if(env.begin(), env.end(), [&p](const std::string& kv) { return kv.rfind(p, 0) == 0; }), env.end());
    };
    for (const char* k : {"B3NATIVE_MAX_VBLANKS=", "B3VITA_RAM_HASH=", "B3NATIVE_RAM_HASH", "B3VITA_RAM_DUMP=", "B3VITA_PROF=", "B3VITA_PROF_",
                          "B3VITA_RPROF", "B3VITA_FPROF", "B3VITA_SHOT", "B3VITA_FLIP_LOG=", "B3_PERF_LOG=", "B3NATIVE_AUDIO_RAW=",
                          "B3NATIVE_AUDIO_TIMES=", "B3NATIVE_AUDIO_VERBOSE=", "B3NATIVE_PAGE_LOG=", "B3NATIVE_MOVIE_LOG=", "B3NATIVE_RACE_PROBE=",
                          "B3NATIVE_HOOK_COUNT=", "B3NATIVE_PHASES=", "B3PORT_SCENE_PHASES=", "B3VITA_GXM_PROBE=", "B3VITA_GXM_SELFTEST=",
                          "B3VITA_DRAW_BENCH", "B3VITA_STUB_RENDER=", "B3VITA_GPU_CLASSLOG=", "B3VITA_REAR_TOUCH=", "B3_PREP_CHECK=",
                          "B3VITA_3D_SCALE=", "B3_VIEW_SPLIT=", "B3VITA_BEAT=", "B3NATIVE_CARD_PRESENT_VBLANK="})
        drop(k);
    // the card is in the slot from the boot (native_play's own default in a window, as a PS2's card is). The race
    // items' 270 (their key script's timing) "inserted" it 4.5 s in, so the game's boot check found no card and
    // showed a "memory card not available" message that went away when the card came
    env.push_back("B3NATIVE_CARD_PRESENT_VBLANK=0");
    env.push_back("B3VITA_GPU_CLASSLOG=0");
    env.push_back("B3VITA_PROF=0");
    env.push_back("B3VITA_3D_SCALE=960");
    // PLAY's input fixes: the pad back after PC SETTINGS within 20 VBlanks, the rear touch while driving only, the section
    // keys once a press, the page's presses latched and read on the render thread, no lag wait while the page is up, the
    // save bubble while the card is written
    for (const char* key : kOwnPlaySwitches) {
        drop((std::string(key) + "=").c_str());
        env.push_back(std::string(key) + "=1");
    }
    env.push_back("B3_SAFE_MODE=0");   // no safe mode in PLAY (closing the app from the Vita's home screen always counts as an unclean exit)
    // (no B3VITA_GXM_ZOOMBLUR=0 here any more: it switched every blur off in PLAY over the settings rows, so the owner never
    // saw BLUR-4's speed blur, the boost / camera blurs or FX-1's map blur; plan items strip it, so their proofs drew them.
    // The blur is one scene since BLUR-4 (ZOOMBLUR_ONE), not the six-scene path this was for; BOOST BLUR SIZE Off still
    // turns it off through the bridge. BLUR-PLAY, 2026-12-20)
    // the memory census in PLAY at a low rate (every 60 s and at the marks: route load / ready, race exit, front-end
    // entry; no per-menu-page census), so a player's log carries the heap's arena and holes, user memory and the
    // pool's split when something goes wrong
    drop("B3VITA_MEM_CENSUS");
    env.push_back("B3VITA_MEM_CENSUS=1");
    env.push_back("B3VITA_MEM_CENSUS_S=60");
    env.push_back("B3VITA_MEM_CENSUS_PAGES=0");
    // B3VITA_MSAA, B3VITA_REAR_TOUCH, B3VITA_GXM_ZOOMBLUR_DIV and B3NATIVE_RADIAL_BLUR are not set here: vita_main.cpp's PLAY
    // bridge sets them from vita_settings.ini (native_env.txt still wins). Plan items built on play_item get them from
    // play_item_settings_env (the bridge runs in PLAY only)
    drop("B3VITA_MSAA=");
    drop("B3VITA_GXM_ZOOMBLUR_DIV=");
    drop("B3NATIVE_RADIAL_BLUR=");
    env.push_back("B3VITA_BEAT=");   // no heartbeat datagrams (the meter's 1 Hz lines go nowhere: no meter file in PLAY either)
    env.push_back("B3NATIVE_SAVES_ROOT=ux0:data/burnout3/card");   // (the race items' card folder: replaced, not doubled)
    {
        std::vector<std::string> e;
        for (const std::string& kv : env)   // the last B3NATIVE_SAVES_ROOT only
            if (kv.rfind("B3NATIVE_SAVES_ROOT=", 0) != 0 || &kv == &env.back()) e.push_back(kv);
        env = e;
    }
}

#ifndef B3VITA_PLAN_COUNT
#define B3VITA_PLAN_COUNT 0
#endif
int plan_count() { return B3VITA_PLAN_COUNT; }

}  // namespace b3vita
