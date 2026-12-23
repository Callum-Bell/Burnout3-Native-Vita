// the headless renderer of the Vita build (vita_render.h). native_play runs the game on its worker thread and calls
// b3r_run_main on the main thread, which here only waits for the feed's end (b3r_close from the game thread); the pad
// is the Vita's controls plus the scripted keys.
#include "vita_render.h"

// B3VITA_RENDER=1 (vita/CMakeLists.txt): the real in-process renderer (src/b3replay/inproc.cpp, drawn by
// vita/src/b3gfx_gxm.cpp) provides the b3r_* functions; this file's stand-ins are renamed out of the way and only its
// pad (the Vita's controls + the scripted keys) and its Start + Select quit stay, through render_symbol below.
#if B3VITA_RENDER
#define b3r_open b3vita_stub_open
#define b3r_open_main b3vita_stub_open_main
#define b3r_run_main b3vita_stub_run_main
#define b3r_close b3vita_stub_close
#define b3r_quit_requested b3vita_stub_quit_requested
#define b3r_focused b3vita_stub_focused
#define b3r_want_key b3vita_stub_want_key
#define b3r_submit b3vita_stub_submit
#define b3r_submit_at b3vita_stub_submit_at
#define b3r_pad_sample b3vita_pad_sample
#define b3r_pad_key b3vita_pad_key
#define b3r_pad_context b3vita_pad_context
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include <psp2/ctrl.h>
#include <psp2/touch.h>

#include "input_keys.h"

// the pad through player 1's bindings (CONTROLS > BINDINGS, controls.ini) and the page's rebind capture
extern "C" int b3r_pad_host_bound(const b3native::input::GamepadState* g, int driving, unsigned char* out) __attribute__((weak));
extern "C" void b3r_pad_host_capture(const b3native::input::GamepadState* g) __attribute__((weak));
extern "C" void b3vita_shader_build_wait() __attribute__((weak));   // b3gfx_gxm.cpp: the first start's BUILDING CACHE

namespace {

std::atomic<int> g_open{0}, g_closed{0}, g_quit{0};
std::mutex g_pad_mutex;
b3native::input::KeyPad& keypad() {
    static b3native::input::KeyPad p;
    return p;
}
std::uint64_t g_quit_hold = 0;   // VBlanks Start + Select held
// B3VITA_REAR_DRIVING=1 (default 0; PLAY 1): the rear touch's L2 / R2 held only while driving (b3r_pad_context's driving
// context). In the game's menus a new touch gives a short press (rear_menu_tap: the profile's name entry asks for L2 / R2;
// a resting finger gives nothing); the settings page gets none
std::atomic<int> g_pad_driving{0};
bool rear_driving_only() {
    static const bool on = [] {
        const char* e = std::getenv("B3VITA_REAR_DRIVING");
        const bool v = e && *e == '1';
        if (v) std::printf("[vita] OWN-B2 rear touch (B3VITA_REAR_DRIVING 1): L2 / R2 from the rear panel held while driving, short taps in the menus\n");
        return v;
    }();
    return on;
}
std::int16_t axis(std::uint8_t v) {   // sceCtrl 0..255 (128 centre) -> SDL's -32768..32767
    const int c = int(v) - 128;
    return std::int16_t(c >= 127 ? 32767 : c * 256);
}

// The rear touch panel's top quarters for the buttons the Vita lacks: top left = L3 (the PS2's L2: music track skip), top
// right = R3 (R2: the Crashbreaker), through the stick clicks (input_report.cpp's padr2 maps them to L2 / R2 with full
// pressure). B3VITA_REAR_TOUCH (default 1; vita_main.cpp sets 0 for scripted plan items unless set): 0 = off
struct RearTouch {
    bool on = false;
    int mid_x = 960, mid_y = 445;   // the panel's centre (sceTouchGetPanelInfo; the recomp's fallback values)
    std::uint64_t presses[2] = {0, 0};   // quarter press edges (left, right), logged
    bool held[2] = {false, false};
};
RearTouch& rear_touch() {
    static RearTouch r = [] {
        RearTouch t;
        const char* e = std::getenv("B3VITA_REAR_TOUCH");
        if (e && *e && std::atoi(e) == 0) {
            std::printf("[vita] PL-1 rear touch: off (B3VITA_REAR_TOUCH=0)\n");
            return t;
        }
        const int rc = sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
        if (rc < 0) {
            std::printf("[vita] PL-1 rear touch: unavailable (sceTouchSetSamplingState 0x%08X): no L2 / R2\n", unsigned(rc));
            return t;
        }
        SceTouchPanelInfo info{};
        if (sceTouchGetPanelInfo(SCE_TOUCH_PORT_BACK, &info) == 0 && info.maxAaX > info.minAaX && info.maxAaY > info.minAaY) {
            t.mid_x = (info.minAaX + info.maxAaX) / 2;
            t.mid_y = (info.minAaY + info.maxAaY) / 2;
        }
        t.on = true;
        std::printf("[vita] PL-1 rear touch: on (B3VITA_REAR_TOUCH): top left = L2 (music skip), top right = R2 (Crashbreaker); "
                    "centre %d,%d\n", t.mid_x, t.mid_y);
        return t;
    }();
    return r;
}
// the top quarters held now: bit 0 left, bit 1 right
unsigned rear_quarters() {
    RearTouch& r = rear_touch();
    if (!r.on) return 0;
    SceTouchData t{};
    unsigned q = 0;
    if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &t, 1) >= 0) {
        for (SceUInt32 i = 0; i < t.reportNum && i < SCE_TOUCH_MAX_REPORT; ++i) {
            if (t.report[i].y >= r.mid_y) continue;   // the bottom half: nothing
            q |= t.report[i].x < r.mid_x ? 1u : 2u;
        }
    }
    for (int k = 0; k < 2; ++k) {
        const bool h = (q >> k) & 1u;
        if (h && !r.held[k]) {
            ++r.presses[k];
            std::printf("[vita] PL-1 rear touch: %s pressed (%llu)\n", k ? "R2 (top right)" : "L2 (top left)",
                        (unsigned long long)r.presses[k]);
        }
        r.held[k] = h;
    }
    return q;
}

// The menus' share of the rear panel: a new touch of a quarter is a press of at most kRearTapSamples samples (a VBlank
// each); held on, or resting since before the menu, it gives nothing until lifted. Every sample calls it (its edges).
unsigned rear_menu_tap(unsigned raw) {
    constexpr int kRearTapSamples = 12;
    static unsigned prev = 0;
    static int left[2] = {0, 0};
    unsigned out = 0;
    for (int k = 0; k < 2; ++k) {
        const unsigned bit = 1u << k;
        if (!(raw & bit)) left[k] = 0;
        else if (!(prev & bit)) left[k] = kRearTapSamples;
        if (left[k] > 0) { out |= bit; --left[k]; }
    }
    prev = raw;
    return out;
}

// B3VITA_PAD_LIVE (P3-a below), read once
bool pad_live() {
    static const bool live = [] {
        const char* e = std::getenv("B3VITA_PAD_LIVE");
        const bool on = !(e && e[0] == '0' && e[1] == 0);
        if (!on)
            std::printf("[vita] P3-a pad: the Vita's own controls are not given to the game (B3VITA_PAD_LIVE 0): the "
                        "scripted keys only; Start + Select still quits\n");
        return on;
    }();
    return live;
}

// the report the PC SETTINGS page and the port's own panels read (NativePad::last, b3vita_pad_page_report): always
// the fixed map (gamepad_sample(g): L / R the page's tabs, Cross confirm, Triangle back ...), whatever the bindings,
// as the last b3r_pad_sample made it (under g_pad_mutex)
std::array<std::uint8_t, 32> g_page_report = b3native::input::neutral_sample();

// The controls as a gamepad (b3r_pad_sample's mapping; rear: the rear touch's quarters)
b3native::input::GamepadState gamepad_of(const SceCtrlData& p, unsigned rear) {
    b3native::input::GamepadState g;
    g.south = p.buttons & SCE_CTRL_CROSS;
    g.east = p.buttons & SCE_CTRL_CIRCLE;
    g.west = p.buttons & SCE_CTRL_SQUARE;
    g.north = p.buttons & SCE_CTRL_TRIANGLE;
    g.start = p.buttons & SCE_CTRL_START;
    g.back = p.buttons & SCE_CTRL_SELECT;
    g.left_shoulder = p.buttons & SCE_CTRL_LTRIGGER;
    g.right_shoulder = p.buttons & SCE_CTRL_RTRIGGER;
    g.dpad_up = p.buttons & SCE_CTRL_UP;
    g.dpad_down = p.buttons & SCE_CTRL_DOWN;
    g.dpad_left = p.buttons & SCE_CTRL_LEFT;
    g.dpad_right = p.buttons & SCE_CTRL_RIGHT;
    g.left_x = axis(p.lx);
    g.left_y = axis(p.ly);
    g.right_x = axis(p.rx);
    g.right_y = axis(p.ry);
    g.left_stick = rear & 1u;
    g.right_stick = rear & 2u;
    return g;
}

// CAPHOOK (B3VITA_PAD_SPLIT=1, default 0; log only): b3r_pad_sample's
// parts (us summed over the samples: sceCtrlPeek, the rear touch, the map / bindings, the key script's compose under the pad
// mutex, the rest) and vita_render_live.cpp's page report after it; one line every 600 port-0 samples.
struct PadSplit {
    // (read at the first sample, not at static initialisation: the Vita sets the item's env in main, after that)
    bool on = false, read = false;
    std::uint64_t n = 0, us[7] = {};
    std::chrono::steady_clock::time_point t;
    void begin() {
        if (!read) [[unlikely]] {
            read = true;
            const char* e = std::getenv("B3VITA_PAD_SPLIT");
            on = e && *e == '1';
        }
        if (on) t = std::chrono::steady_clock::now();
    }
    void mark(int k) {
        if (!on) return;
        const auto now = std::chrono::steady_clock::now();
        us[k] += std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now - t).count());
        t = now;
    }
    void done() {
        if (!on || ++n % 600 != 0) return;
        std::printf("[vita] CAPHOOK pad split: us a sample over 600: ctrl %.1f, touch %.1f, capture %.1f, map+bound %.1f, compose %.1f, rest %.1f, page report %.1f"
                    "\n", us[0] / 6e5, us[1] / 6e5, us[6] / 6e5, us[2] / 6e5, us[3] / 6e5, us[4] / 6e5, us[5] / 6e5);
        for (auto& x : us) x = 0;
    }
};
PadSplit g_pad_split;

}  // namespace

extern "C" {

// CAPHOOK: the page report's part of the pad split (vita_render_live.cpp, around b3vita_live_page_report)
void b3vita_pad_split_page(int phase) {
    if (!g_pad_split.read || !g_pad_split.on) return;
    if (phase == 0) g_pad_split.begin();
    else { g_pad_split.mark(5); g_pad_split.done(); }
}

// B3NATIVE_PAGE_LATCH (vita_render_live.cpp b3vita_page_pad_peek): the report b3r_pad_sample would give now (the controls
// read now, the scripted keys as they stand, the rear touch as last sampled), for the settings page on the render thread
// while the game thread is late. Nothing is given to the game. 1: out written.
int b3vita_pad_peek(unsigned char* out) {
    if (!out) return 0;
    SceCtrlData c{};
    if (sceCtrlPeekBufferPositive(0, &c, 1) < 0) return 0;
    SceCtrlData centre{};
    centre.lx = centre.ly = centre.rx = centre.ry = 128;
    const bool live = pad_live();
    const RearTouch& rt = rear_touch();
    const unsigned rear = live && rt.on && (!rear_driving_only() || g_pad_driving.load() == 1) ? (rt.held[0] ? 1u : 0u) | (rt.held[1] ? 2u : 0u) : 0u;
    const auto pad = b3native::input::gamepad_sample(gamepad_of(live ? c : centre, rear));
    std::array<std::uint8_t, 32> r;
    {
        std::lock_guard<std::mutex> l(g_pad_mutex);
        r = keypad().compose(pad.data());
    }
    std::memcpy(out, r.data(), r.size());
    return 1;
}

// the last b3r_pad_sample's report in the fixed map (the PC SETTINGS page's input, NativePad::last): the game's
// report itself while the bindings are the defaults. 1: out written.
int b3vita_pad_page_report(unsigned char* out) {
    if (!out) return 0;
    std::lock_guard<std::mutex> l(g_pad_mutex);
    std::memcpy(out, g_page_report.data(), g_page_report.size());
    return 1;
}

int b3r_open(const char* args) {
    std::printf("[vita] renderer: headless (no picture yet); args: %s\n", args ? args : "");
    std::fflush(stdout);
    g_open = 1;
    return 0;
}
int b3r_open_main(const char* args) {
    if (g_open) return 0;
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    return b3r_open(args);
}
// Returns when the game thread has closed the feed (the run ended)
int b3r_run_main() {
    while (!g_closed.load()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    return 0;
}
int b3r_close(std::uint32_t) {
    g_closed = 1;
    return 0;
}
int b3r_quit_requested() { return g_quit.load(); }
int b3r_focused() { return 1; }
int b3r_want_key() { return 0; }
int b3r_submit(std::uint32_t, const void*, std::size_t) { return 1; }
int b3r_submit_at(std::uint32_t, const void*, std::size_t, std::uint64_t) { return 1; }

// The DS2 report for this VBlank: the Vita's controls (Cross, Circle, Square, Triangle, L = L1, R = R1, Start, Select,
// the D-pad, both sticks) composed with the scripted keys. Start + Select held 3 s ends the run.
int b3r_pad_sample(int port, unsigned char* out, float dt) {
    if (port != 0 || !out) return 0;
    if (b3vita_shader_build_wait) b3vita_shader_build_wait();
    // the analog sampling mode here, on the first sample. Before, only this file's stand-in b3r_open_main set it; a
    // picture build (B3VITA_RENDER) opens through inproc.cpp's b3r_open_main instead, so sceCtrl stayed in its
    // default DIGITAL mode and the stick bytes never moved off centre: "analog sticks do nothing" in PLAY
    static const bool analog = [] {
        const int rc = sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
        std::printf("[vita] PLAY-1 pad: sceCtrl analog (wide) sampling %s (0x%08X)\n", rc >= 0 ? "on" : "FAILED", unsigned(rc));
        return rc >= 0;
    }();
    (void)analog;
    // B3VITA_PAD_LIVE (default 1; read once). 0: the Vita's own controls are not given to the game: the report is the scripted
    // keys alone (Start + Select still quits), so a resting stick cannot change an exactness run
    static const bool live = pad_live();
    g_pad_split.begin();   // CAPHOOK (B3VITA_PAD_SPLIT)
    SceCtrlData c{};
    sceCtrlPeekBufferPositive(0, &c, 1);
    g_pad_split.mark(0);
    {   // the first left-stick travel past a quarter, logged once (the device check: the stick reaches the game)
        static bool seen = false;
        if (!seen && (std::abs(int(c.lx) - 128) > 32 || std::abs(int(c.ly) - 128) > 32)) {
            seen = true;
            std::printf("[vita] PLAY-1 pad: left stick moved (lx %u ly %u rx %u ry %u)%s\n", unsigned(c.lx), unsigned(c.ly),
                        unsigned(c.rx), unsigned(c.ry), live ? "" : " -- ignored (B3VITA_PAD_LIVE 0)");
        }
    }
    if (!live) {   // P3-a: the first live button press seen (and ignored), logged once
        static bool seen = false;
        const unsigned kButtons = SCE_CTRL_CROSS | SCE_CTRL_CIRCLE | SCE_CTRL_SQUARE | SCE_CTRL_TRIANGLE | SCE_CTRL_START |
                                  SCE_CTRL_SELECT | SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_UP | SCE_CTRL_DOWN |
                                  SCE_CTRL_LEFT | SCE_CTRL_RIGHT;
        if (!seen && (c.buttons & kButtons) != 0) {
            seen = true;
            std::printf("[vita] P3-a pad: a live button pressed (0x%08X) -- ignored (B3VITA_PAD_LIVE 0)\n", unsigned(c.buttons));
        }
    }
    SceCtrlData centre{};   // (B3VITA_PAD_LIVE 0: no button, both sticks centred)
    centre.lx = centre.ly = centre.rx = centre.ry = 128;
    const SceCtrlData& p = live ? c : centre;
    // The rear touch held only while driving with B3VITA_REAR_DRIVING 1 (the menus: taps). The panel is read whenever it is on (the rebind
    // capture sees a finger already resting as held, not as a new press)
    const unsigned rear_raw = live ? rear_quarters() : 0u;
    g_pad_split.mark(1);   // CAPHOOK
    const unsigned rear_tap = rear_menu_tap(rear_raw);
    const bool rear_whole = !rear_driving_only() || g_pad_driving.load() == 1;
    const unsigned rear = rear_whole ? rear_raw : rear_tap;
    const b3native::input::GamepadState gs = gamepad_of(p, rear);
    if (live && b3r_pad_host_capture) {   // the page's controller rebind (CONTROLS > BINDINGS) takes its input
        const b3native::input::GamepadState all = gamepad_of(p, rear_raw);
        b3r_pad_host_capture(&all);
    }
    g_pad_split.mark(6);   // CAPHOOK (the rebind capture's part)
    // the fixed map (the page's report, and the game's while player 1's bindings are the defaults); else the game's report
    // through the bindings, in the game's context (CRASHBREAKER-R1 follows the input bound to R1)
    const auto pad = b3native::input::gamepad_sample(gs);
    std::array<std::uint8_t, 32> bound;
    const bool use_bound = b3r_pad_host_bound && b3r_pad_host_bound(&gs, g_pad_driving.load() != 0 ? 1 : 0, bound.data()) == 1;
    {   // the first report the bindings changed, logged once
        static bool seen = false;
        if (use_bound && !seen && bound != pad) {
            seen = true;
            std::printf("[vita] VITA-BIND pad: player 1's bindings (controls.ini) changed the report (the first time; %s)\n",
                        g_pad_driving.load() != 0 ? "driving" : "menus");
        }
    }
    std::array<std::uint8_t, 32> r;
    g_pad_split.mark(2);   // CAPHOOK
    {
        std::lock_guard<std::mutex> l(g_pad_mutex);
        keypad().step(dt);
        r = keypad().compose(use_bound ? bound.data() : pad.data());
        if (rear_whole || rear == 0) g_page_report = use_bound ? keypad().compose(pad.data()) : r;
        else g_page_report = keypad().compose(b3native::input::gamepad_sample(gamepad_of(p, 0u)).data());   // (no menu tap)
    }
    g_pad_split.mark(3);   // CAPHOOK
    std::memcpy(out, r.data(), r.size());
    {   // ... and the report's left stick byte (s[4], x) off centre once: what the game reads after the dead zone
        static bool seen = false;
        if (!seen && (r[4] < 96 || r[4] > 160)) {
            seen = true;
            std::printf("[vita] PLAY-1 pad: report left stick x %u y %u (lx %u)\n", unsigned(r[4]), unsigned(r[5]), unsigned(c.lx));
        }
    }
    if ((c.buttons & SCE_CTRL_START) && (c.buttons & SCE_CTRL_SELECT)) {
        if (++g_quit_hold == 180) {
            std::printf("[vita] Start + Select held: quitting\n");
            g_quit = 1;
        }
    } else {
        g_quit_hold = 0;
    }
    g_pad_split.mark(4);   // CAPHOOK (the page report's part follows in vita_render_live.cpp)
    return 1;
}
void b3r_pad_key(int scancode, int down) {
    if (scancode <= 0 || scancode >= 512) return;
    std::lock_guard<std::mutex> l(g_pad_mutex);
    keypad().key(static_cast<std::uint16_t>(scancode), down != 0);
}
void b3r_pad_context(int driving) {
    g_pad_driving.store(driving);
    std::lock_guard<std::mutex> l(g_pad_mutex);
    keypad().set_driving(driving != 0);
}

}  // extern "C"

namespace b3vita {

std::uint64_t render_closed() { return g_closed.load() ? 1u : 0u; }
void request_quit() { g_quit = 1; }   // MEM-GUARD's clean end: native_play's quit poll, as Start + Select held

void* render_symbol(const char* name) {
#if B3VITA_RENDER
    // B3VITA_STUB_RENDER=1 (the speed runs: vita_plan.cpp race_run): the headless stand-in below even in a build with
    // the renderer, so one eboot serves the picture and the speed measurements
    static const bool stub = std::getenv("B3VITA_STUB_RENDER") != nullptr;
    if (!stub)
        if (void* p = render_live_symbol(name)) return p;
#endif
    struct Entry { const char* name; void* fn; };
    static const Entry table[] = {
        {"b3r_open", reinterpret_cast<void*>(&b3r_open)},
        {"b3r_open_main", reinterpret_cast<void*>(&b3r_open_main)},
        {"b3r_run_main", reinterpret_cast<void*>(&b3r_run_main)},
        {"b3r_close", reinterpret_cast<void*>(&b3r_close)},
        {"b3r_quit_requested", reinterpret_cast<void*>(&b3r_quit_requested)},
        {"b3r_focused", reinterpret_cast<void*>(&b3r_focused)},
        {"b3r_want_key", reinterpret_cast<void*>(&b3r_want_key)},
        {"b3r_submit", reinterpret_cast<void*>(&b3r_submit)},
        {"b3r_submit_at", reinterpret_cast<void*>(&b3r_submit_at)},
        {"b3r_pad_sample", reinterpret_cast<void*>(&b3r_pad_sample)},
        {"b3r_pad_key", reinterpret_cast<void*>(&b3r_pad_key)},
        {"b3r_pad_context", reinterpret_cast<void*>(&b3r_pad_context)},
    };
    for (const Entry& e : table)
        if (std::strcmp(e.name, name) == 0) return e.fn;
    return nullptr;
}

}  // namespace b3vita
