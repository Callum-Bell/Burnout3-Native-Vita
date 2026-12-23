// b3render.dll (docs/native-renderer.md): the native renderer inside the game process.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <mutex>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>
#ifdef _WIN32
#define SDL_MAIN_HANDLED   // SDL_RegisterApp only; no SDL main
#include <SDL3/SDL_main.h>
#endif

#include "b3live/inproc.h"
#include "b3host/movie_pictures.h"   // b3r_share_movies
#include "b3host/movie_serial.h"
#include "b3live/wake.h"
#include "b3gfx/perf.h"
#include "nativeaudio.h"
#include "nativepad.h"
#include "menumouse.h"
#include "pcpage.h"
#include "photomode.h"  // photo mode
#include "garagecam.h"
#include "orbitcam.h"
#include "fastforward.h"
#include "game_behind.h"   // slowcpu
#include "modoverlay.h"
#include "carlookpanel.h"
#include "tuneconsole.h"
#include "live.h"          // set_game_stopped
#include "framerate.h"     // b3r_game_load (FRAMERATE Auto's game meter)
#include "b3report/thread_name.h"
#include "b3report/uncaught.h"      // musicexit
#include "b3port/user_dir.h"         // the user's pc_settings.ini
#include "b3settings/settings_path.h"  // the renderer's rule
#include "view.h"                   // extra_cars_now (CUSTOM / BETA of an older install)
#include "../../tools/native/extra_series.h"   // ExtraCar

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define B3R_EXPORT extern "C" __declspec(dllexport)
#else
#define B3R_EXPORT extern "C" __attribute__((visibility("default")))
#endif

int b3replay_main(int argc, char** argv);   // main.cpp

namespace {

b3live::Inproc* g_feed = nullptr;
std::vector<std::string> g_args;
std::thread g_thread;
std::atomic<int> g_done{0}, g_rc{0};
bool g_on_caller = false;   // b3r_open_main (the renderer runs on the caller's thread)
std::atomic<std::uint32_t> g_game_poll{0};   // the game thread's newest poll (b3r_game_poll / a record's TICK head)

#if defined(__vita__)
// include/b3live/inproc.h: vita_loadarena.cpp's user memblock for a record the heap refuses (null: off,
// B3NATIVE_FEED_REC_OVF 0, or not linked)
extern "C" void* b3vita_rec_ovf_alloc(std::size_t n) __attribute__((weak));
extern "C" int b3vita_rec_ovf_free(void* p) __attribute__((weak));
void rec_ovf_free(void* p) { b3vita_rec_ovf_free(p); }
#endif

// a line when the queue drops a record or puts one in the fallback (the first 8, then powers of two), from the
// producer's thread after its push (the header's counters; nothing is printed inside push)
struct FeedGapLog {
    std::uint64_t seen_drops = 0, seen_ovf = 0, drop_lines = 0, ovf_lines = 0;
    std::mutex mu;   // (b3r_submit* may come from the game thread and the capture worker)
};
FeedGapLog g_gap_log;
const char* drop_why_text(std::uint32_t w) {
    switch (w) {
        case b3live::Inproc::kDropGap: return "a delta inside a gap (the next record must be a keyframe)";
        case b3live::Inproc::kDropCap: return "over the queue's byte cap";
        case b3live::Inproc::kDropMemory: return "no memory: the heap refused it and no fallback took it";
        case b3live::Inproc::kDropTest: return "test drop (B3NATIVE_FEED_FAIL_AT)";
        default: return "?";
    }
}
void note_push(std::uint32_t poll) {
    if (!g_feed) return;
    const std::uint64_t d = g_feed->dropped.load(std::memory_order_relaxed), o = g_feed->ovf_records.load(std::memory_order_relaxed);
    if (d == g_gap_log.seen_drops && o == g_gap_log.seen_ovf) return;   // (the common case: no lock)
    std::lock_guard<std::mutex> l(g_gap_log.mu);
    if (d != g_gap_log.seen_drops) {
        g_gap_log.seen_drops = d;
        const std::uint32_t why = g_feed->last_drop_why();
        // a gap's deltas counted, not each printed: the first 8 drops, the gap-opening ones, then powers of two
        if (d <= 8 || (d & (d - 1)) == 0 || why != b3live::Inproc::kDropGap) {
            if (++g_gap_log.drop_lines <= 400) {
                std::printf("[b3live] FEED-GAP drop: poll %u's record (%llu KB, %s) not queued: %s; dropped %llu in all (gap %llu, cap %llu, "
                            "no memory %llu, test %llu); heap refusals %llu, records in the fallback %llu (%llu live, %llu KB in all, "
                            "%llu refused by it%s); the picture holds at the gap's start until a keyframe is queued\n",
                            poll, (unsigned long long)(g_feed->last_drop_bytes() >> 10),
                            g_feed->last_drop_kind() == b3live::kKeyframe ? "a keyframe" : "a delta", drop_why_text(why), (unsigned long long)d,
                            (unsigned long long)g_feed->dropped_by(b3live::Inproc::kDropGap), (unsigned long long)g_feed->dropped_by(b3live::Inproc::kDropCap),
                            (unsigned long long)g_feed->dropped_by(b3live::Inproc::kDropMemory), (unsigned long long)g_feed->dropped_by(b3live::Inproc::kDropTest),
                            (unsigned long long)g_feed->heap_refused.load(), (unsigned long long)o, (unsigned long long)g_feed->ovf_live(),
                            (unsigned long long)(g_feed->ovf_bytes.load() >> 10), (unsigned long long)g_feed->ovf_refused.load(),
                            g_feed->overflow_set() ? "" : "; no fallback set");
                std::fflush(stdout);
            }
        }
    }
    if (o != g_gap_log.seen_ovf) {
        g_gap_log.seen_ovf = o;
        if ((o <= 8 || (o & (o - 1)) == 0) && ++g_gap_log.ovf_lines <= 400) {
            std::printf("[b3live] FEED-GAP fallback: poll %u's record went to a user memblock (the heap refused it: %llu refusals); %llu records "
                        "so far (%llu KB), %llu live\n",
                        poll, (unsigned long long)g_feed->heap_refused.load(), (unsigned long long)o,
                        (unsigned long long)(g_feed->ovf_bytes.load() >> 10), (unsigned long long)g_feed->ovf_live());
            std::fflush(stdout);
        }
    }
}
std::uint32_t body_poll(const void* body, std::size_t n) {
    std::uint32_t h[2] = {};
    if (body && n >= sizeof h) std::memcpy(h, body, sizeof h);
    return h[0] == 0x4B434954U ? h[1] : 0;
}

// Splits on spaces and tabs; "..." groups (no escapes).
std::vector<std::string> split_args(const char* s) {
    std::vector<std::string> out;
    std::string cur;
    bool in_word = false, quoted = false;
    for (; s && *s; ++s) {
        const char c = *s;
        if (c == '"') { quoted = !quoted; in_word = true; continue; }
        if (!quoted && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
            if (in_word) out.push_back(cur);
            cur.clear();
            in_word = false;
            continue;
        }
        cur += c;
        in_word = true;
    }
    if (in_word) out.push_back(cur);
    return out;
}

void render_main() {
    b3port::name_this_thread("render");   // the window, its pads and the draws
#ifdef _WIN32
    // Below the game: the game's thread must never wait for this one's CPU time.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    std::vector<char*> argv;
    for (std::string& a : g_args) argv.push_back(a.data());
    argv.push_back(nullptr);
    const int rc = b3replay_main(int(argv.size()) - 1, argv.data());
    std::printf("[b3render] render thread ended (rc %d)\n", rc);
    std::fflush(stdout);
    g_rc = rc;
    g_done = 1;
}

}  // namespace

// Starts the renderer: `args` as b3replay's command line after the program name (e.g. "--game <dir> --offscreen-live
// <dir> --shots 2500,3000"); --inproc is added. Returns 0 on success.
B3R_EXPORT int b3r_open(const char* args) {
    // already open is success -- native_play opens the renderer before the boot (the window and its pad from the
    // start), and the capture opens it again at the first poll; the first opener's arguments stand.
    if (g_feed) return 0;
#ifdef _WIN32
    // this DLL links its own libstdc++, so its own std::terminate handler: an uncaught exception in the renderer's code
    // named in the run log with its frames (include/b3report/uncaught.h).
    b3port::install_uncaught_report("b3render.dll");
#endif
#if defined(__vita__)
    // the queue at most 24 MB (the PC's 512 MB ran the 192 MB heap out at the boot, the renderer still loading while
    // the game ran ahead); past it the feed drops records and resumes at the next keyframe
    g_feed = new b3live::Inproc(24ull << 20);
#else
    g_feed = new b3live::Inproc();
#endif
    b3live::inproc_instance() = g_feed;
    {   // include/b3live/inproc.h: the fallback for records the heap refuses; the tests' injected failure
#if defined(__vita__)
        if (b3vita_rec_ovf_alloc && b3vita_rec_ovf_free) g_feed->set_overflow(b3vita_rec_ovf_alloc, rec_ovf_free);
#endif
        const char* fa = std::getenv("B3NATIVE_FEED_FAIL_AT");
        const char* fk = std::getenv("B3NATIVE_FEED_FAIL_KB");
        const unsigned long long at = fa && *fa ? std::strtoull(fa, nullptr, 10) : 0ull;
        const unsigned long long kb = fk && *fk ? std::strtoull(fk, nullptr, 10) : 1024ull;
        if (at) g_feed->set_fail(at, kb);
        std::printf("[b3live] FEED-GAP: records the heap refuses %s%s\n",
                    g_feed->overflow_set() ? "go to a user memblock (B3NATIVE_FEED_REC_OVF 1)" : "are dropped (no fallback)",
                    at ? (" | TEST: push " + std::to_string(at) + " dropped, then the heap refuses records of " + std::to_string(kb) +
                          " KB or more (B3NATIVE_FEED_FAIL_AT / _KB)").c_str()
                       : "");
        std::fflush(stdout);
    }
    g_args = split_args(args);
    g_args.insert(g_args.begin(), "b3render");
    g_args.push_back("--inproc");
    const bool offscreen = [] { for (const auto& a : g_args) if (a == "--offscreen-live") return true; return false; }();
    // This library's own SDL (static): its video driver is set here with override priority, so the game's environment
    // (SDL_VIDEO_DRIVER=dummy in headless runs) does not reach it.
#ifdef _WIN32
    SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, offscreen ? "offscreen" : "windows", SDL_HINT_OVERRIDE);
#else
    // libb3render.so (the native backend off Windows): SDL's own choice for a window (wayland / x11 / cocoa)
    if (offscreen) SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "offscreen", SDL_HINT_OVERRIDE);
#endif
#ifdef _WIN32
    // Our own window class, under this module: another SDL in the same process (an SDL3.dll) may have registered SDL's
    // default class name "SDL_app" under the exe's instance already.
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(&b3r_open), &self);
    if (!SDL_RegisterApp("b3render", 0, self)) std::fprintf(stderr, "[b3render] SDL_RegisterApp: %s\n", SDL_GetError());
#endif
    std::string line;
    for (const auto& a : g_args) line += " " + a;
    std::printf("[b3render] open:%s\n", line.c_str());
    std::fflush(stdout);
    if (g_on_caller) return 0;   // b3r_open_main -- the caller runs the renderer (b3r_run_main)
    g_thread = std::thread(render_main);
    return 0;
}

// the renderer on the caller's thread instead of its own, for hosts where windows belong to the main thread (macOS:
// SDL3 / Cocoa).
B3R_EXPORT int b3r_open_main(const char* args) {
    if (g_feed) return 0;
    g_on_caller = true;
    return b3r_open(args);
}
B3R_EXPORT int b3r_run_main() {
    if (!g_feed || !g_on_caller || g_done) return -1;
    render_main();
    return g_rc;
}

// native_play, src/b3replay/nativepad.h: the window as the native game's pad (b3replay --native-pad). The DS2 report
// for this VBlank into out[32]: keys composed with the gamepads, the steering ramp advanced by `dt` seconds.
B3R_EXPORT int b3r_pad_sample(int port, unsigned char* out, float dt) {
    auto& p = b3replay::NativePad::instance();
    if (!g_feed || port < 0 || port > 1 || !out || !p.enabled()) return 0;
    if (port == 1) {
        std::array<std::uint8_t, 32> s{};
        if (!p.sample2(s)) return 0;
        std::memcpy(out, s.data(), s.size());
        return 1;
    }
    const auto s = p.sample(dt);
    std::memcpy(out, s.data(), s.size());
    return 1;
}
// a host's own port-1 report (the Vita's b3vita_pad_sample, which replaces b3r_pad_sample there) for the PC SETTINGS
// page (NativePad::last): the page then reads the controls and scripted keys the game would have
B3R_EXPORT void b3r_pad_host_report(const unsigned char* r) {
    if (!r) return;
    std::array<std::uint8_t, 32> a{};
    std::memcpy(a.data(), r, a.size());
    b3replay::NativePad::instance().set_host_report(a);
}
// nativepad.h host_bound / host_capture: the Vita's pad (vita_render.cpp b3vita_pad_sample) through player 1's bindings
B3R_EXPORT int b3r_pad_host_bound(const b3native::input::GamepadState* g, int driving, unsigned char* out) {
    if (!g || !out) return 0;
    std::array<std::uint8_t, 32> r{};
    if (!b3replay::NativePad::instance().host_bound(*g, driving != 0, r)) return 0;
    std::memcpy(out, r.data(), r.size());
    return 1;
}
// each host sample's pad, for a controller rebind on the PC SETTINGS page (CONTROLS > BINDINGS)
B3R_EXPORT void b3r_pad_host_capture(const b3native::input::GamepadState* g) {
    if (g) b3replay::NativePad::instance().host_capture(*g);
}
B3R_EXPORT int b3r_pad_host_capturing() { return b3replay::NativePad::instance().capturing() ? 1 : 0; }
// Scripted input for tests: an SDL scancode down (1) / up (0), as the window's key event.
B3R_EXPORT void b3r_pad_key(int scancode, int down) {
    // kTestPadCode.. the scripted test pad's inputs (B3NATIVE_TEST_PAD; ignored without it)
    if ((scancode > 0 && scancode < 512) || (scancode >= b3replay::NativePad::kTestPadCode && scancode < b3replay::NativePad::kTestPadCode + 64))
        b3replay::NativePad::instance().key(static_cast<std::uint16_t>(scancode), down != 0);
}
// src/b3replay/nativepad.h, src/native/pad_actuator.h: 1 while PC SETTINGS > RUMBLE is On (native_play then has the
// game's actuator requests acknowledged), else 0 (also with no pad: no --native-pad)
B3R_EXPORT int b3r_rumble_mode() {
    const auto& p = b3replay::NativePad::instance();
    return p.enabled() && p.rumble_on() ? 1 : 0;
}
// src/native/input_keys.h ShoulderSeries: 1 while PC SETTINGS > CAR SERIES ON L1 / R1 is On (native_play then gives L1
// / R1 presses on the car select page to the game as Left / Right), else 0 (also with no pad: no --native-pad)
B3R_EXPORT int b3r_series_shoulders() {
    const auto& p = b3replay::NativePad::instance();
    return p.enabled() && p.series_shoulders() ? 1 : 0;
}
// tools/native/car_stats.h, turn_signals.h, road_rage_parts.h: PC SETTINGS > CAR STATS (1 the GRIP and ACCELERATION
// bars on SELECT CAR), TURN SIGNALS (1 the racers' indicators before bends)
namespace {
// Resolved once, when the renderer's arguments are known (b3r_open), then read without a lock or a copy
std::atomic<bool> g_early_ready{false};
b3settings::Settings g_early;   // (written once; the defaults when there is no file)
const b3settings::Settings& early_settings() {
    if (g_early_ready.load(std::memory_order_acquire)) return g_early;
    static const b3settings::Settings kDefaults{};
    static std::mutex m;   // (native_play's main thread and the game's thread may both ask first)
    std::lock_guard<std::mutex> lock(m);
    if (g_early_ready.load(std::memory_order_relaxed)) return g_early;
    if (!g_feed) return kDefaults;
    std::string path;
    bool native_pad = false, offscreen = false;
    for (std::size_t i = 0; i < g_args.size(); ++i) {
        if (g_args[i] == "--settings" && i + 1 < g_args.size()) path = g_args[i + 1];
        else if (g_args[i] == "--native-pad") native_pad = true;
        else if (g_args[i] == "--offscreen-live") offscreen = true;
    }
    path = b3settings::settings_path_for(path, native_pad, offscreen, std::getenv("B3_NO_USER_SETTINGS") != nullptr, b3io::user_dir_slash());
    if (!path.empty()) {
        b3settings::Settings s;
        std::string why;
        if (b3settings::load_file(path, s, &why) && (s.extra_custom_cars < 0 || s.extra_beta_cars < 0)) {
            bool custom = false, beta = false;
            for (const b3native::ExtraCar& c : b3replay::extra_cars_now().cars) (c.series == b3native::kBetaSeries ? beta : custom) = true;
            b3settings::resolve_extra_cars(s, custom, beta);
        }
        g_early = s;
    }
    g_early_ready.store(true, std::memory_order_release);
    return g_early;
}
}  // namespace
// Every getter below that reads the PC settings: the page's once it has loaded them, else the file's (the start: the
// extras word, RACE REPLAY's and RECORD REPLAYS' hooks, the first VBlanks' START AT, IDLE PAUSE, units ...)
const b3settings::Settings& settings_now() {
    auto& page = b3replay::PcPage::instance();
    return page.loaded() ? page.settings() : early_settings();
}
B3R_EXPORT int b3r_extras() { return int(b3settings::extras_bits(settings_now())); }
B3R_EXPORT int b3r_car_stats() { return settings_now().car_stats != 0 ? 1 : 0; }
B3R_EXPORT int b3r_turn_signals() { return settings_now().turn_signals != 0 ? 1 : 0; }
B3R_EXPORT int b3r_road_rage_parts() { return settings_now().road_rage_parts != 0 ? 1 : 0; }
// the game's motors on the pad in `port` (0 / 1) for this VBlank: small 0 / 1, large 0-255
B3R_EXPORT void b3r_rumble(int port, int small, int large) {
    b3replay::NativePad::instance().set_motors(port, static_cast<std::uint8_t>(small != 0), static_cast<std::uint8_t>(std::clamp(large, 0, 255)));
}
// the key map's context for the next samples: 1 while the race simulation runs (W / Up accelerate, S / Down brake,
// Space boost), 0 in menus and paused (W / Up / S / Down move, Space confirms); src/native/input_keys.h.
B3R_EXPORT void b3r_pad_context(int driving) { b3replay::NativePad::instance().set_driving(driving == 1, driving != 0); }
// tools/native/race_time.h: a track page is up (each VBlank), and the TIME OF DAY presses taken there since the last
// call
B3R_EXPORT void b3r_race_time_page(int up) { b3replay::NativePad::instance().set_race_time_page(up != 0); }
B3R_EXPORT int b3r_race_time_presses() { return b3replay::NativePad::instance().take_race_time_presses(); }
// tools/native/paint_select.h: SELECT CAR takes input for `player` (0 / 1; -1: not up), each VBlank; and the game's own
// colour changed there for `player` (that player's CAR PAINT goes back to Game: PcPage::paint_game)
B3R_EXPORT void b3r_paint_page(int player) { b3replay::NativePad::instance().set_paint_page(player); }
B3R_EXPORT void b3r_paint_game(int player) { b3replay::PcPage::instance().paint_game(player); }
// PC SETTINGS' APPLY AND RESTART chosen since the last call (native_play ends the run, then starts the game again)
B3R_EXPORT int b3r_restart_requested() { return b3replay::PcPage::instance().take_restart() ? 1 : 0; }
// the CAR PAINT PANEL presses taken on SELECT CAR since the last call (native_play acts on them at its VBlank), and the
// panel opened for `player` (1) or asked to close (0) at once (-1: PC SETTINGS is open: neither)
B3R_EXPORT int b3r_paint_presses() { return b3replay::NativePad::instance().take_paint_presses(); }
// tools/native/gearbox.h: the SHIFT UP (1) / SHIFT DOWN (0) presses since the last call
B3R_EXPORT int b3r_shift_presses(int up) { return b3replay::NativePad::instance().take_shift_presses(up != 0); }
// tools/native/party_modes.h: PARTY MODES' buttons since the last call (NativePad::take_party_keys)
B3R_EXPORT int b3r_party_keys() { return b3replay::NativePad::instance().take_party_keys(); }
// REPLAY presses since the last call; RACE REPLAY (GAME > MODES; $B3_REPLAYS=0 / 1 wins)
B3R_EXPORT int b3r_replay_presses() { return b3replay::NativePad::instance().take_replay_presses(); }
B3R_EXPORT void b3r_set_replay_showing(int on) { b3replay::NativePad::instance().set_replay_showing(on != 0); }   // replaycams
B3R_EXPORT int b3r_replays() {
    if (const char* e = std::getenv("B3_REPLAYS"); e && (e[0] == '0' || e[0] == '1') && !e[1]) return e[0] - '0';
    return settings_now().replays ? 1 : 0;
}
B3R_EXPORT int b3r_paint_toggle(int player) { return b3replay::PcPage::instance().paint_toggle(player); }
// the native game's sound -- one VBlank's frames (48 kHz s16 stereo, L R interleaved) from native_play's AudioSink;
// played when b3replay runs with --native-audio and a device opened, else counted and dropped.
B3R_EXPORT void b3r_audio_quiet(int on) { b3replay::NativeAudio::instance().set_quiet(on != 0); }
B3R_EXPORT unsigned long long b3r_audio_late() { return static_cast<unsigned long long>(b3replay::NativeAudio::instance().late()); }
B3R_EXPORT void b3r_audio_push(const std::int16_t* lr, std::size_t frames) {
    if (lr && frames) b3replay::NativeAudio::instance().push(lr, frames);
}
// 1 while the game's window has the focus
B3R_EXPORT int b3r_focused() {
    const auto& p = b3replay::NativePad::instance();
    return p.focused() || !p.hold_unfocused() ? 1 : 0;   // PAUSE WHEN UNFOCUSED off: always "focused"
}
// the main menu's PC SETTINGS row (native_play, tools/native/pc_menu.h): open the page (pcpage.h); 1 while it is open
// (the game then sees a neutral pad)
B3R_EXPORT int b3r_settings_open() {
    if (!g_feed || !b3replay::NativePad::instance().enabled()) return 0;
    b3replay::PcPage::instance().request_open();
    return 1;
}
// (also 1 while photo mode holds the pad: photomode.h -- the game sees it neutral the same way)
B3R_EXPORT int b3r_settings_active() {
    return b3replay::PcPage::instance().active() || b3replay::PhotoMode::instance().holds_input() ||
                   b3replay::TuneConsole::instance().open() || b3replay::CarLookPanel::instance().open()   // the F9 overlay holds the pad too (the CAR LOOK panel)
               ? 1
               : 0;
}
// src/b3replay/tuneconsole.h, include/b3tune/tune_abi.h: native_play's tuning console for the DEVELOPER tab and the F9
// overlay (null: none in this run)
B3R_EXPORT void b3r_set_tune_hooks(const B3TuneHooks* hooks) { b3replay::TuneConsole::instance().set_hooks(hooks); }
// photo mode (photomode.h): native_play says when the race's pause menu is up (1) or gone (0); photo mode can be
// entered only then, and ends with it
B3R_EXPORT void b3r_set_paused(int on) { b3replay::PhotoMode::instance().set_game_paused(on != 0); }
// tools/native/pc_menu.h: the pause menu's PHOTO MODE row. PC SETTINGS > GAME > INTERFACE > PHOTO MODE IN PAUSE MENU
// (1, default: the row is there), and the row's Confirm
B3R_EXPORT int b3r_game_mods() {
    const auto& s = settings_now();   // (bit 0 not used: CRASH CAMERA is drawn only, crashhold.h)
    int deform = std::clamp(s.deformation, 0, 4);   // DEFORMATION (bits 1-3; tools/native/game_mods.h)
    if (const char* e = std::getenv("B3_DEFORMATION"); e && e[0] >= '0' && e[0] <= '4' && !e[1]) deform = e[0] - '0';
    return deform << 1;
}
B3R_EXPORT int b3r_photo_row() { return settings_now().photo_row ? 1 : 0; }
// tools/native/settings_back.h: SETTINGS BACK BUTTON, 1 Keep changes, 0 Cancel (the game's)
B3R_EXPORT int b3r_settings_back() { return settings_now().settings_back_keeps ? 1 : 0; }
B3R_EXPORT int b3r_photo_enter() { return b3replay::PhotoMode::instance().request_enter("pause menu") ? 1 : 0; }
// the date format the game should write (b3settings::Settings::date_format; tools/native/date_format.h)
B3R_EXPORT int b3r_date_format() { return settings_now().date_format; }
// units1: the speed units the game should show (b3settings::Settings::speed_units; tools/native/speed_units.h)
B3R_EXPORT int b3r_speed_units() { return settings_now().speed_units; }
// START AT (tools/native/boot_boost.h), IDLE PAUSE and END VERY LONG EVENTS (tools/native/game_limits.h)
B3R_EXPORT int b3r_boot_to() { return settings_now().boot_to; }
B3R_EXPORT int b3r_idle_pause() { return settings_now().idle_pause ? 1 : 0; }
B3R_EXPORT int b3r_long_event_end() { return settings_now().long_event_end ? 1 : 0; }
// TAKEDOWN STREAK PITCH (b3settings::Settings::takedown_pitch; tools/native/takedown_pitch.h), read at each takedown
B3R_EXPORT int b3r_takedown_pitch() { return settings_now().takedown_pitch; }
// PC SETTINGS > GAME > MODES > RECORD REPLAYS (native_play reads it once, at the start: src/native/replay_file.h)
B3R_EXPORT int b3r_record_replays() { return settings_now().record_replays; }
// tools/native/fast_load.h: PC SETTINGS > GAME > STARTING AND LOADING > FAST LOADING
// (b3settings::Settings::fast_loading), read by native_play each VBlank
B3R_EXPORT int b3r_night_setting() { return settings_now().time_of_day == 1 ? 1 : 0; }
// race_options.h: PC SETTINGS > WEATHER (1 Rain), CONDITIONS' "(Default)"
B3R_EXPORT int b3r_weather_setting() { return settings_now().weather == 1 ? 1 : 0; }
// the game's EFFECTS volume (0..100), read by native_play from the game's settings bytes; the rain's sound follows it
B3R_EXPORT void b3r_effects_volume(int pct) { b3replay::NativeAudio::instance().set_effects_volume(float(std::clamp(pct, 0, 100)) / 100.0f); }
// tools/native/game_option_rules.h's word: PC SETTINGS > GAME > GAMEPLAY, bit 0 MIRROR MODE, bit 1 CRASHBREAKER IN
// EVERY MODE, bits 2..3 CRASHBREAKER AFTER (0..3; only with the Crashbreaker on)
B3R_EXPORT int b3r_game_options() {
    const auto& s = settings_now();
    // bits 4..11 PARTY MODES (tools/native/game_option_rules.h party_word's layout)
    const auto c3 = [](int v) { return std::clamp(v, 0, 3); };
    return (s.mirror_mode ? 1 : 0) | (s.crashbreaker_all ? 2 | std::clamp(s.crashbreaker_cars, 0, 3) << 2 : 0) | c3(s.party_crazy_ai) << 4 |
           (s.party_tuk_tuks ? 1 << 6 : 0) | c3(s.party_moon_jump) << 7 | (s.party_crash ? 1 << 9 : 0) | (s.party_ai_driver ? 1 << 10 : 0) |
           (s.party_kamikaze ? 1 << 11 : 0) | (s.crashbreaker_all && s.crashbreaker_full ? 0x1000 : 0);   // Full (bit 12)
}
// tools/native/traffic_check.h: PC SETTINGS > GAME > GAMEPLAY > TRAFFIC CHECKING (0 Off, 1 Revenge, 2 Every car), read
// by native_play when a race starts
B3R_EXPORT int b3r_traffic_check() { return std::clamp(settings_now().traffic_check, 0, 2); }
B3R_EXPORT int b3r_fast_loading() { return settings_now().fast_loading ? 1 : 0; }
// tools/native/save_screens.h: PC SETTINGS > SAVES > SAVE SCREENS, Hide (1, default) / Show (0)
B3R_EXPORT int b3r_hide_save_screens() { return settings_now().hide_save_screens ? 1 : 0; }
// 1 while the offscreen shot runner's hold keeps more than LiveFeed::kHoldWaitBytes of decoded ticks (a shot still
// pending far behind an unpaced game): native_play holds the game (wall time only) until it clears trafmem
B3R_EXPORT unsigned b3r_feed_hold() { return b3replay::feed_hold_poll().load(std::memory_order_acquire); }
B3R_EXPORT int b3r_feed_full() {
    if (b3replay::feed_hold_full().load(std::memory_order_acquire)) return 1;
    return b3replay::LiveFeed::hold_ahead_full(b3replay::feed_hold_poll().load(std::memory_order_acquire),
                                               g_game_poll.load(std::memory_order_relaxed),
                                               b3replay::feed_tick_bytes().load(std::memory_order_acquire)) ? 1 : 0;
}
B3R_EXPORT void b3r_fast_forward(int on) { b3replay::fast_forward().store(on != 0, std::memory_order_relaxed); }
// game_behind.h: native_play's pacer, 1 while the game is behind real time (the renderer holds to 60 meanwhile)
B3R_EXPORT void b3r_game_behind(int on) { b3replay::game_behind().store(on != 0, std::memory_order_relaxed); }
// fastforward.h: native_play at a fast load's end, the game held in its VBlank hook (wall time only)
B3R_EXPORT int b3r_scene_wait(int max_ms) {
    const auto t0 = b3live::FastClock::now();
    const auto ms = [&] { return int(std::chrono::duration_cast<std::chrono::milliseconds>(b3live::FastClock::now() - t0).count()); };
    constexpr std::uint64_t kNone = ~std::uint64_t(0);
    std::uint64_t empty_at = kNone;   // the loop's epoch when the queue was seen empty
    b3replay::vehicles_preload_open().store(true, std::memory_order_release);   // vpreload (fastforward.h)
    const std::uint32_t asked = b3replay::vehicles_preload_asked().fetch_add(1, std::memory_order_acq_rel) + 1;
    // fastforward.h scene_wait_more; Fable: past `max_ms` only while the scene is actually being made
    std::uint64_t epoch_seen = b3replay::scene_epoch().load(std::memory_order_acquire);
    int epoch_at = 0;
    const auto building = [&] {
        const int now = ms();
        if (const std::uint64_t e = b3replay::scene_epoch().load(std::memory_order_acquire); e != epoch_seen) { epoch_seen = e; epoch_at = now; }
        if (b3replay::window_away().load(std::memory_order_relaxed)) return false;
        return b3replay::route_building().load(std::memory_order_acquire) || b3replay::vehicles_preload_running().load(std::memory_order_acquire) ||
               (b3replay::scene_busy().load(std::memory_order_relaxed) && now - epoch_at < 100);
    };
    // b3live/wake.h: woken by the render loop's pass (1 ms at most, as the nap before)
    const bool wake = b3live::event_wake_on();
    b3live::Event& pass = b3live::wakes().pass;
    bool answered = false;   // the wait answered (not its cap)
    for (std::uint32_t seen = wake ? pass.ticket() : 0u; g_feed && !g_done && b3replay::scene_wait_more(ms(), max_ms, building());
         seen = wake ? pass.ticket() : 0u) {
        if (g_feed->queued_bytes() > 0) empty_at = kNone;
        else if (empty_at == kNone) empty_at = b3replay::scene_epoch().load(std::memory_order_acquire);
        else if (b3replay::scene_epoch().load(std::memory_order_acquire) >= empty_at + 2 && !b3replay::scene_busy().load(std::memory_order_relaxed) &&
                 b3replay::vehicles_preload_done().load(std::memory_order_acquire) >= asked) {
            answered = true;
            break;
        }
        if (wake) pass.wait(seen, 1000);
        else std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    static const bool cap_mark = [] { const char* e = std::getenv("B3NATIVE_SCENE_WAIT_MARK"); return e && *e == '1'; }();
    // (only when the scene was still being made at the cap: the 10 s build cap, or the route / its vehicles / the scene
    // still pending at `max_ms`. A short or 0 ms `max_ms`
    if (cap_mark && !answered && g_feed && !g_done) {   // the cap marker
        const int waited = ms();
        const bool route = b3replay::route_building().load(std::memory_order_acquire);
        const bool vehicles = b3replay::vehicles_preload_running().load(std::memory_order_acquire) ||
                              b3replay::vehicles_preload_done().load(std::memory_order_acquire) < asked;
        const bool busy = b3replay::scene_busy().load(std::memory_order_relaxed);
        if (waited >= b3replay::kSceneBuildMaxMs || route || vehicles || busy) {
            std::printf("[b3replay] RACE-60 scene-wait cap hit (B3NATIVE_SCENE_WAIT_MARK 1): %d ms waited (at most %d ms, %d ms while the scene "
                        "is built; still pending: route %s, vehicles %s, scene %s): the race starts inside its load, a timing run with this "
                        "line is invalid\n",
                        waited, max_ms, b3replay::kSceneBuildMaxMs, route ? "yes" : "no", vehicles ? "yes" : "no", busy ? "yes" : "no");
            std::fflush(stdout);
        }
    }
    // the wait is over (answered, its cap, the quit): a preload still running stops, one not started never runs
    b3replay::vehicles_preload_open().store(false, std::memory_order_release);
    std::uint32_t done = b3replay::vehicles_preload_done().load(std::memory_order_acquire);
    while (done < asked && !b3replay::vehicles_preload_done().compare_exchange_weak(done, asked, std::memory_order_acq_rel)) {}
    return ms();
}
// the custom soundtrack (remaster-features; tools/native/custom_soundtrack.h): the playlist mode (0 EA Trax only, 1
// custom only, 2 mixed) and the music folder (UTF-8) copied to `folder` (at most n - 1 bytes)
B3R_EXPORT int b3r_music(char* folder, int n) {
    if (!b3replay::PcPage::instance().loaded()) {   // the file's until the renderer has loaded it
        const b3settings::Settings& s = settings_now();
        if (folder && n > 0) {
            const std::size_t k = std::min(s.music_folder.size(), std::size_t(n - 1));
            std::memcpy(folder, s.music_folder.data(), k);
            folder[k] = 0;
        }
        return s.playlist_mode;
    }
    return b3replay::PcPage::instance().music(folder, n);
}
B3R_EXPORT int b3r_music_volume() { return b3replay::PcPage::instance().loaded() ? b3replay::PcPage::instance().music_volume() : settings_now().custom_music_volume; }
B3R_EXPORT int b3r_music_loudness() { return b3replay::PcPage::instance().loaded() ? b3replay::PcPage::instance().music_loudness() : settings_now().custom_music_loudness; }   // CUSTOM MUSIC LOUDNESS
B3R_EXPORT int b3r_sound_output() { return b3replay::PcPage::instance().loaded() ? b3replay::PcPage::instance().sound_output() : settings_now().sound_output; }   // SOUND OUTPUT (0 Clean, 1 Original)
// tools/native/now_playing_popup.h: PC SETTINGS > AUDIO > MUSIC > OTHER MUSIC APPS (0 off, 1 show another app's song in
// the EA TRAX popup), read by native_play each VBlank
B3R_EXPORT int b3r_other_music_apps() { return settings_now().other_music_apps ? 1 : 0; }
B3R_EXPORT void b3r_now_playing(const char* line) { b3replay::PcPage::instance().set_now_playing(line ? line : ""); }

// the code-mod SDK, native_play's src/native/code_mods.h: the code mods' settings rows for PC SETTINGS > MODS
// (b3mod::rows_to_text), a value the game side changed, the page's changes ("<mod>.<key>=<value>", one per call; 0:
// none)
B3R_EXPORT void b3r_mod_rows(const char* text) { b3replay::PcPage::instance().set_mod_rows(text ? text : ""); }
B3R_EXPORT void b3r_mod_value(const char* qualified, const char* value) {
    if (qualified && value) b3replay::PcPage::instance().set_mod_value(qualified, value);
}
B3R_EXPORT int b3r_mod_take(char* out, int n) { return b3replay::PcPage::instance().take_mod_change(out, n); }
B3R_EXPORT void b3r_mod_texture(unsigned id, unsigned w, unsigned h, const unsigned char* rgba) {
    b3replay::ModOverlay::instance().add_texture(id, w, h, rgba);
}
void b3replay_mods_set(const char* ids, const char* hash);   // main.cpp
B3R_EXPORT void b3r_mods_set(const char* ids, const char* hash) { b3replay_mods_set(ids ? ids : "", hash ? hash : ""); }
// the native game's save card for the page's SAVES tab (pcpage.h SaveHooks); null pointers: no tab OWN-B4 (native_play,
// B3NATIVE_SAVE_BUBBLE_BUSY)
B3R_EXPORT void b3r_save_busy(int on) { b3replay::PcPage::instance().set_save_busy(on != 0); }
B3R_EXPORT void b3r_set_save_hooks(int (*info)(char*, int), void (*request)(int, const char*), int (*status)(char*, int)) {
    b3replay::SaveHooks h;
    h.info = info;
    h.request = request;
    h.status = status;
    b3replay::PcPage::instance().set_save_hooks(h);
}
// remaster-features; include/b3live/menu_input.h, src/b3replay/menumouse.h: the mouse in the game's menus.
B3R_EXPORT int b3r_menu_actions(std::uint32_t* out, int max) {
    return out && max > 0 ? b3replay::MenuMouse::instance().take(out, max) : 0;
}
// Scripted mouse for tests (native_play --mouse): kind 0 move to (x, y) (fractions of the window), 1 button n down, 2
// up (1 left, 3 right), 3 wheel n steps (> 0 up), as the window's events.
B3R_EXPORT void b3r_pad_mouse(int kind, float x, float y, int n) { b3replay::NativePad::instance().mouse(kind, x, y, n); }
// The game's on-screen keyboard is up (1) / down (0): the window's keys type (src/b3replay/nativepad.h set_text_mode).
B3R_EXPORT void b3r_text_mode(int on) { b3replay::NativePad::instance().set_text_mode(on != 0); }
// The typed characters since the last call (ASCII; 8 Backspace, 10 Enter), at most `max`.
B3R_EXPORT int b3r_text_take(char* out, int max) { return out && max > 0 ? b3replay::NativePad::instance().take_text(out, max) : 0; }
// Scripted text for tests (native_play --text), as typed in the window.
B3R_EXPORT void b3r_pad_text(const char* utf8) { b3replay::NativePad::instance().type(utf8); }
// 1 once the window was closed (the game should end), or the render thread has ended.
B3R_EXPORT int b3r_quit_requested() { return (b3replay::NativePad::instance().quit_requested() || g_done) ? 1 : 0; }
// the game stopped on a function this build has no native code for ("<address> <name>"); the window then stays, with
// the message and F10's bug report, until it is closed (live.h set_game_stopped)
B3R_EXPORT void b3r_game_stopped(const char* function) { b3replay::set_game_stopped(function ? function : ""); }

// include/b3gfx/perf.h: the game thread's stage times into the frame timing capture (B3_PERF_LOG).
B3R_EXPORT int b3r_perf_on() { return b3perf::on() ? 1 : 0; }
B3R_EXPORT void b3r_perf_add(int stage, std::uint64_t ns) {   // 0 step, 1 pace, 2 poll, 3 handoff
    if (stage >= 0 && b3perf::kStageFrameCount + stage <= b3perf::kGameHandover) b3perf::sample(b3perf::kStageFrameCount + stage, ns);
}
// framerate.h B3NATIVE_FRAMERATE_LOAD; native_play: the game thread's own time a 30 Hz step (us: hook end to the
// pacer's start, the lag-bound / feed waits out, EMA 1/16, x 2)
B3R_EXPORT void b3r_game_load(std::uint32_t step_us) {
    b3replay::g_game_load_us.store(step_us, std::memory_order_relaxed);
    b3replay::g_game_load_ns.store(b3live::clock_ns(), std::memory_order_release);
}

// True (1) when the next record must be a keyframe (the first one, after a dropped record, or on the renderer's
// request).
B3R_EXPORT int b3r_want_key() { return g_feed && g_feed->want_key() ? 1 : 0; }

// the loading program's movie registries (b3host/movie_pictures.h, movie_serial.h), used here instead of the library's
// own, so the feed takes the pictures the capture hands over by serial. Called before b3r_open.
B3R_EXPORT void b3r_share_movies(void* pictures, void* serial_only) {
    if (pictures) b3host::movie_pictures_shared() = static_cast<b3host::MoviePictures*>(pictures);
    if (serial_only) b3host::movie_serial_only_shared() = static_cast<b3host::MovieSerialOnly*>(serial_only);
}

// Photo mode's game time (photomode.h): the poll a record carries (its TICK head's second word), handed over on the
// game thread before the record, so the keys that follow on that thread are stamped after it
static void note_game_poll(const void* body, std::size_t n) {
    std::uint32_t h[2];
    if (!body || n < sizeof h) return;
    std::memcpy(h, body, sizeof h);
    if (h[0] == 0x4B434954U) {   // 'TICK'
        b3replay::PhotoMode::instance().set_game_poll(h[1]);
        if (h[1] > g_game_poll.load(std::memory_order_relaxed)) g_game_poll.store(h[1], std::memory_order_relaxed);
        b3replay::GarageCam::instance().note_poll(h[1]);   // the right stick / drags from this poll on
        b3replay::OrbitCam::instance().note_poll(h[1]);    // the race's right sticks / drags
    }
}

// (set_game_poll keeps the newest, so a record handed over later does not take it back.)
B3R_EXPORT void b3r_game_poll(std::uint32_t poll) {
    b3replay::PhotoMode::instance().set_game_poll(poll);
    if (poll > g_game_poll.load(std::memory_order_relaxed)) g_game_poll.store(poll, std::memory_order_relaxed);
    b3replay::GarageCam::instance().note_poll(poll);   // garagecam1 / orbitcam1, as the TICK record
    b3replay::OrbitCam::instance().note_poll(poll);
}

// native_play's B3NATIVE_LAG_POLLS: native_play once a VBlank, on the game thread: waits while the picture
namespace {
struct LagRelief {
    unsigned long long calls = 0, waits_ended = 0, capped = 0, lines = 0;
    std::int64_t max_behind = 0;
    void note(int kind, std::int64_t behind, std::uint64_t since_ns, std::uint64_t now_ns) {
        if (kind == 0) ++calls;
        else if (kind == 1) ++waits_ended;
        else ++capped;
        if (behind > max_behind) max_behind = behind;
        const unsigned long long n = calls + waits_ended + capped;
        if (n <= 20 || (n & (n - 1)) == 0 || n % 1024 == 0) {
            ++lines;
            std::printf("[b3live] MENU-30 T2 LAG_TEXRELIEF: %s (%lld polls behind, the 2D rebuild %.1f ms in); %llu calls not waited, %llu waits "
                        "ended, %llu past the %d ms cap (waited as before); most behind %lld\n",
                        kind == 0 ? "no lag wait" : kind == 1 ? "a lag wait ended" : "past the cap: waits", (long long)behind,
                        since_ns && now_ns > since_ns ? double(now_ns - since_ns) * 1e-6 : 0.0, calls, waits_ended, capped,
                        b3replay::kLagReliefMaxMs, (long long)max_behind);
            std::fflush(stdout);
        }
    }
};
LagRelief g_lag_relief;   // (the game thread only: b3r_lag_wait's caller)

// . B3NATIVE_LAG_STALL_LATCH (default 1): a wait that gave up (stall or the 60 s cap) latches the bound off until the
// picture moves from the poll it gave up at (or a route is being built)
constexpr int kGapStallMs = 250;
struct LagLatch {
    bool on = false;
    std::uint32_t poll = 0;           // the picture's poll at the give-up
    std::uint64_t skipped = 0, latches = 0, gap_gaveup = 0, lines = 0;
};
LagLatch g_lag_latch;   // (the game thread only)
bool lag_latch_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_LAG_STALL_LATCH"); return !(e && *e == '0'); }();
    return on;
}
// the give-up's line: what the feed held then (names the stall's cause: records not arriving = a gap / the capture;
// queued but not decoded = the decoder; neither = the drawing loop)
void lag_stall_line(const char* what, std::int64_t behind, int waited_ms) {
    if (++g_lag_latch.lines > 200 && (g_lag_latch.lines & (g_lag_latch.lines - 1)) != 0) return;
    const std::uint32_t pic = b3replay::picture_poll().load(std::memory_order_relaxed);
    std::printf("[b3live] FEED-GAP lag bound %s after %d ms: picture poll %u, game poll %u (%lld behind); feed: %llu records "
                "(%llu keyframes), %llu KB queued, gap %s, dropped %llu (gap %llu, cap %llu, no memory %llu, test %llu; the last %llu KB, "
                "%s), heap refusals %llu, fallback records %llu (%llu refused); scene busy %d, route building %d; latch %s (%llu "
                "latches, %llu VBlanks not waited, %llu gap give-ups)\n",
                what, waited_ms, pic, g_game_poll.load(std::memory_order_relaxed), (long long)behind,
                (unsigned long long)g_feed->records.load(), (unsigned long long)g_feed->keyframes.load(),
                (unsigned long long)(g_feed->queued_bytes() >> 10), g_feed->gap() ? "OPEN" : "closed", (unsigned long long)g_feed->dropped.load(),
                (unsigned long long)g_feed->dropped_by(b3live::Inproc::kDropGap), (unsigned long long)g_feed->dropped_by(b3live::Inproc::kDropCap),
                (unsigned long long)g_feed->dropped_by(b3live::Inproc::kDropMemory), (unsigned long long)g_feed->dropped_by(b3live::Inproc::kDropTest),
                (unsigned long long)(g_feed->last_drop_bytes() >> 10), g_feed->last_drop_kind() == b3live::kKeyframe ? "a keyframe" : "a delta",
                (unsigned long long)g_feed->heap_refused.load(), (unsigned long long)g_feed->ovf_records.load(),
                (unsigned long long)g_feed->ovf_refused.load(), b3replay::scene_busy().load() ? 1 : 0, b3replay::route_building().load() ? 1 : 0,
                lag_latch_on() ? (g_lag_latch.on ? "on (no wait until the picture moves)" : "off") : "disabled (B3NATIVE_LAG_STALL_LATCH 0)",
                (unsigned long long)g_lag_latch.latches, (unsigned long long)g_lag_latch.skipped, (unsigned long long)g_lag_latch.gap_gaveup);
    std::fflush(stdout);
}
// tools/native/rt_meter.h; native_play with B3NATIVE_RT_PACE=1 ors kLagRtRace into max_polls for a race VBlank
constexpr int kLagRtRace = 0x10000;      // = b3native::kLagRtRace (rt_meter.h)
constexpr int kLagRtFrozenMs = 250;      // = b3native::kLagRtFrozenMs
struct LagRt {
    std::uint32_t pic = 0;
    std::uint64_t moved_ns = 0, skipped = 0, waited = 0, lines = 0;
};
LagRt g_lag_rt;   // (the game thread only)
}  // namespace

B3R_EXPORT int b3r_lag_wait(int max_polls, int stall_ms, std::uint32_t* behind) {
    if (behind) *behind = 0;
    const bool rt = (max_polls & kLagRtRace) != 0;
    max_polls &= 0xFFFF;
    if (!g_feed || g_done || max_polls <= 0) return 0;
    if (rt) {   // when the picture last moved (every call, so a lag that begins finds it fresh)
        const std::uint32_t pic = b3replay::picture_poll().load(std::memory_order_relaxed);
        if (pic != g_lag_rt.pic || g_lag_rt.moved_ns == 0) { g_lag_rt.pic = pic; g_lag_rt.moved_ns = b3live::now_ns(); }
    }
    const auto lag = [max_polls]() -> std::int64_t {
        if (!b3replay::picture_live().load(std::memory_order_acquire)) return 0;
        const std::int64_t d = std::int64_t(g_game_poll.load(std::memory_order_relaxed)) - std::int64_t(b3replay::picture_poll().load(std::memory_order_relaxed));
        return d > max_polls ? d : 0;
    };
    const std::int64_t first = lag();
    if (first == 0) return 0;
    if (rt) {   // a race VBlank waits only for a real stall
        const bool build = b3replay::scene_busy().load(std::memory_order_relaxed) || b3replay::route_building().load(std::memory_order_relaxed) ||
                           b3replay::vehicles_preload_running().load(std::memory_order_relaxed);
        const bool gap = g_feed->gap();
        const bool frozen = b3live::now_ns() - g_lag_rt.moved_ns >= std::uint64_t(kLagRtFrozenMs) * 1000000ull;
        if (!build && !gap && !frozen) {
            const unsigned long long n = ++g_lag_rt.skipped;
            if (n <= 8 || (n & (n - 1)) == 0) {
                ++g_lag_rt.lines;
                std::printf("[b3live] RT_PACE lag bound: %llu race VBlanks not held for the picture (%lld polls behind now, bound %d; "
                            "%llu held for a stall / build / gap)\n", n, (long long)first, max_polls, (unsigned long long)g_lag_rt.waited);
                std::fflush(stdout);
            }
            return 0;
        }
        ++g_lag_rt.waited;
    }
    if (g_lag_latch.on) {   // latched by a give-up: no wait until the picture moves (or a route is built)
        const std::uint32_t pic = b3replay::picture_poll().load(std::memory_order_relaxed);
        if (pic == g_lag_latch.poll && !b3replay::scene_busy().load(std::memory_order_relaxed) &&
            !b3replay::route_building().load(std::memory_order_relaxed)) {
            ++g_lag_latch.skipped;
            return 0;
        }
        g_lag_latch.on = false;
        std::printf("[b3live] FEED-GAP lag bound back: the picture moved (poll %u -> %u) after %llu VBlanks not waited; %lld behind\n",
                    g_lag_latch.poll, pic, (unsigned long long)g_lag_latch.skipped, (long long)first);
        std::fflush(stdout);
    }
    const bool relief_on = b3replay::lag_texrelief_on();
    bool relief_capped = false;   // this call's capped rebuild noted once
    if (relief_on) {
        const std::uint64_t now = b3live::clock_ns();
        const int st = b3replay::lag_relief_state(now);
        if (st == 1) {
            g_lag_relief.note(0, first, b3replay::lag_relief_since().load(std::memory_order_relaxed), now);
            return 0;
        }
        if (st == 2) {
            g_lag_relief.note(2, first, b3replay::lag_relief_since().load(std::memory_order_relaxed), now);
            relief_capped = true;
        }
    }
    if (behind) *behind = std::uint32_t(first);
    const std::uint64_t t0 = b3live::now_ns();
    std::uint64_t moved = t0;
    std::uint32_t seen = b3replay::picture_poll().load(std::memory_order_relaxed);
    const auto ms = [t0] { return int((b3live::now_ns() - t0) / 1000000ull); };
    const bool latch = lag_latch_on();
    const auto gave_up = [&](const char* what, bool gap) -> int {
        if (latch) {
            g_lag_latch.on = true;
            g_lag_latch.poll = b3replay::picture_poll().load(std::memory_order_relaxed);
            g_lag_latch.skipped = 0;
            ++g_lag_latch.latches;
            if (gap) ++g_lag_latch.gap_gaveup;
        }
        lag_stall_line(what, lag(), ms());
        return -1;
    };
    // b3live/wake.h: woken when the render loop has published a pass (picture_poll), 2 ms at most; the ticket before
    // lag()'s look, so a pass after it ends the wait at once
    const bool wake = b3live::event_wake_on();
    b3live::Event& pass = b3live::wakes().pass;
    // OWN-C2.3 (B3NATIVE_LAG_PAGE_SKIP=1, default 0; PLAY 1): a wait under way ends when PC SETTINGS opens (native_play
    // does not start one while it is up); wall time only
    static const bool page_skip = [] { const char* e = std::getenv("B3NATIVE_LAG_PAGE_SKIP"); return e && *e == '1'; }();
    for (std::uint32_t pass_seen = wake ? pass.ticket() : 0u; lag() > 0; pass_seen = wake ? pass.ticket() : 0u) {
        if (g_done || b3replay::NativePad::instance().quit_requested()) break;
        if (page_skip && b3r_settings_active()) break;
        if (relief_on) {   // a front-end 2D rebuild began meanwhile
            const std::uint64_t rn = b3live::clock_ns();
            const int st = b3replay::lag_relief_state(rn);
            if (st == 1) {
                g_lag_relief.note(1, lag(), b3replay::lag_relief_since().load(std::memory_order_relaxed), rn);
                break;
            }
            if (st == 2 && !relief_capped) {
                g_lag_relief.note(2, lag(), b3replay::lag_relief_since().load(std::memory_order_relaxed), rn);
                relief_capped = true;
            }
        }
        const std::uint64_t now = b3live::now_ns();
        const std::uint32_t p = b3replay::picture_poll().load(std::memory_order_relaxed);
        // in a gap the picture cannot pass the gap's start: a short stall bound (the latch's rule)
        const bool gap = latch && g_feed->gap();
        const int stall_now = gap ? std::min(stall_ms > 0 ? stall_ms : 0, kGapStallMs) : (stall_ms > 0 ? stall_ms : 0);
        if (p != seen || b3replay::scene_busy().load(std::memory_order_relaxed)) { seen = p; moved = now; }
        else if (now - moved > std::uint64_t(stall_now) * 1000000ull) return gave_up(gap ? "gave up (the feed in a gap)" : "gave up (a stalled picture)", gap);
        if (now - t0 > 60000000000ull) return gave_up("gave up (the 60 s cap)", false);
        if (wake) pass.wait(pass_seen, 2000);
        else std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    return ms();
}

// One poll's record (kind 1 delta / 2 keyframe; body = the 16-byte TICK head and its runs, as in a capture file).
// Returns 1 if queued, 0 if dropped. Never blocks.
B3R_EXPORT int b3r_submit(std::uint32_t kind, const void* body, std::size_t n) {
    note_game_poll(body, n);
    const int ok = g_feed && g_feed->push(kind, body, n) ? 1 : 0;
    note_push(body_poll(body, n));
    return ok;
}

// the same with the record's schedule stamp: the host steady-clock time (ns) the input of the tick this record shows
// was latched (the adapter's schedule stamp, b3gv::Host; 0 = none).
B3R_EXPORT int b3r_submit_at(std::uint32_t kind, const void* body, std::size_t n, std::uint64_t sched_ns) {
    note_game_poll(body, n);
    const int ok = g_feed && g_feed->push(kind, body, n, sched_ns) ? 1 : 0;
    note_push(body_poll(body, n));
    return ok;
}

// live.h LiveFeed::direct_submit: the same from the scene capture's worker thread, which may decode the record itself
// into the feed's next tick (no copy into the queue, no hop to the decode worker) when that keeps the records' order
B3R_EXPORT int b3r_submit_direct(std::uint32_t kind, const void* body, std::size_t n, std::uint64_t sched_ns) {
    note_game_poll(body, n);
    if (!g_feed) return 0;
    if (b3replay::LiveFeed::direct_submit(kind, body, n, sched_ns)) return 1;
    const int ok = g_feed->push(kind, body, n, sched_ns) ? 1 : 0;
    note_push(body_poll(body, n));
    return ok;
}

// The session's end: no more records. Waits up to `timeout_ms` for the render thread to drain and finish. Returns the
// renderer's exit code, or -1 if it is still running (it is then left running; the process ends anyway).
B3R_EXPORT int b3r_close(std::uint32_t timeout_ms) {
    if (!g_feed) return -1;
    if (!g_on_caller && !g_thread.joinable()) return g_done ? g_rc.load() : -1;   // closed already
    g_feed->close();
    const std::uint64_t until = b3live::now_ns() + std::uint64_t(timeout_ms) * 1000000ull;
    // also bounded by a count of its 5 ms naps (a clock that jumps or stops cannot hold the close)
    for (std::uint64_t naps = 0, most = std::uint64_t(timeout_ms) / 5u + 1u; !g_done && b3live::now_ns() < until && naps < most; ++naps)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::printf("[b3render] feed closed: %llu polls, %llu records (%llu keyframes), %llu dropped, %llu bytes still queued; renderer %s\n",
                static_cast<unsigned long long>(g_feed->polls.load()), static_cast<unsigned long long>(g_feed->records.load()),
                static_cast<unsigned long long>(g_feed->keyframes.load()), static_cast<unsigned long long>(g_feed->dropped.load()),
                static_cast<unsigned long long>(g_feed->queued_bytes()), g_done ? "finished" : "still running (timeout)");
    {   // the waits and their signals
        char wl[512];
        b3live::wake_line(wl, sizeof wl);
        std::printf("%s\n", wl);
    }
    std::fflush(stdout);
    if (!g_done) { if (g_thread.joinable()) g_thread.detach(); return -1; }
    if (g_thread.joinable()) g_thread.join();   // (b3r_open_main: the caller's thread ran it)
    return g_rc;
}
