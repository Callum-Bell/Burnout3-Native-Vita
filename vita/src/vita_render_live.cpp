// B3VITA_RENDER=1: the in-process renderer's b3r_* functions (src/b3replay/inproc.cpp) by name, for vita_render.cpp's
// render_symbol. The pad stays the Vita's (vita_render.cpp: b3vita_pad_*), and the quit request combines the
// renderer's with the Vita's Start + Select. Only the addresses are taken here: each function's real signature is
// inproc.cpp's (native_play casts the pointers to them).
#include "vita_render.h"

#include <cstdlib>
#include <cstring>
#include <mutex>

extern "C" {
void b3r_open();
void b3r_open_main();
void b3r_run_main();
void b3r_rumble_mode();
void b3r_series_shoulders();
void b3r_rumble();
void b3r_audio_push();
void b3r_audio_quiet();   // a fast load's silence counted apart from the game's lates
void b3r_focused();
void b3r_settings_open();
void b3r_settings_active();
void b3r_set_tune_hooks();
void b3r_set_paused();
void b3r_photo_row();
void b3r_photo_enter();
void b3r_date_format();
void b3r_speed_units();
void b3r_record_replays();
void b3r_fast_loading();
void b3r_hide_save_screens();
void b3r_fast_forward();
void b3r_scene_wait();
void b3r_music();
void b3r_music_volume();     // P1-f (audio plan): CUSTOM MUSIC VOLUME
void b3r_music_loudness();   // P1-f: CUSTOM MUSIC LOUDNESS
void b3r_other_music_apps();
void b3r_now_playing();
void b3r_mod_rows();
void b3r_mod_value();
void b3r_mod_take();
void b3r_mod_texture();
void b3r_mods_set();
void b3r_set_save_hooks();
void b3r_menu_actions();
void b3r_pad_mouse();
void b3r_text_mode();
void b3r_text_take();
void b3r_pad_text();
void b3r_game_stopped();
void b3r_perf_on();
void b3r_perf_add();
void b3r_game_load();
void b3r_want_key();
void b3r_submit();
void b3r_submit_at();
void b3r_submit_direct();
void b3r_game_poll();
void b3r_lag_wait();
void b3r_save_busy();
void b3r_close();
int b3r_quit_requested();
int b3vita_stub_quit_requested();
int b3vita_pad_sample(int port, unsigned char* out, float dt);
void b3vita_pad_key(int scancode, int down);
void b3vita_pad_context(int driving);
int b3vita_pad_peek(unsigned char* out);   // (vita_render.cpp)
int b3vita_pad_page_report(unsigned char* out);   // the fixed map's report
static int b3vita_live_quit() { return b3r_quit_requested() || b3vita_stub_quit_requested(); }
void b3r_pad_host_report(const unsigned char* r);
// Port 1's report (the Vita's controls + the scripted keys) also goes to the renderer's NativePad, whose last() the settings
// page reads (its own sample() never runs here). B3NATIVE_PAGE_LATCH=1 (PLAY 1): the game thread's sample and handoff and the
// render thread's own look while the page is up (b3vita_page_pad_peek) under one lock, so the page gets the reports in order
static bool b3vita_page_latch_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_PAGE_LATCH"); return e && *e == '1'; }();
    return on;
}
static std::mutex g_report_order;
// the page gets the fixed map's report (the game's own while player 1's bindings are the defaults), so its tabs (L /
// R), confirm and back stay where they are whatever CONTROLS > BINDINGS moves
void b3vita_pad_split_page(int phase);   // CAPHOOK (vita_render.cpp; B3VITA_PAD_SPLIT)
static void b3vita_live_page_report() {
    b3vita_pad_split_page(0);
    unsigned char r[32];
    if (b3vita_pad_page_report(r)) b3r_pad_host_report(r);
    b3vita_pad_split_page(1);
}
static int b3vita_live_pad_sample(int port, unsigned char* out, float dt) {
    if (port == 0 && b3vita_page_latch_on()) {
        std::lock_guard<std::mutex> l(g_report_order);
        const int got = b3vita_pad_sample(port, out, dt);
        if (got) b3vita_live_page_report();
        return got;
    }
    const int got = b3vita_pad_sample(port, out, dt);
    if (got && port == 0) b3vita_live_page_report();
    return got;
}
// live.cpp's render loop, each frame while PC SETTINGS is up: the controls read now handed to the page, so it answers while
// the game thread is late; the game's own sample is not changed
void b3vita_page_pad_peek() {
    if (!b3vita_page_latch_on()) return;
    unsigned char r[32];
    std::lock_guard<std::mutex> l(g_report_order);
    if (b3vita_pad_peek(r)) b3r_pad_host_report(r);
}
}

namespace b3vita {

void* render_live_symbol(const char* name) {
    struct Entry { const char* name; void* fn; };
    static const Entry table[] = {
        {"b3r_open", reinterpret_cast<void*>(&b3r_open)},
        {"b3r_open_main", reinterpret_cast<void*>(&b3r_open_main)},
        {"b3r_run_main", reinterpret_cast<void*>(&b3r_run_main)},
        {"b3r_rumble_mode", reinterpret_cast<void*>(&b3r_rumble_mode)},
        {"b3r_series_shoulders", reinterpret_cast<void*>(&b3r_series_shoulders)},
        {"b3r_rumble", reinterpret_cast<void*>(&b3r_rumble)},
        {"b3r_audio_push", reinterpret_cast<void*>(&b3r_audio_push)},
        {"b3r_audio_quiet", reinterpret_cast<void*>(&b3r_audio_quiet)},   // (counting only: the sound the same)
        {"b3r_focused", reinterpret_cast<void*>(&b3r_focused)},
        {"b3r_settings_open", reinterpret_cast<void*>(&b3r_settings_open)},
        {"b3r_settings_active", reinterpret_cast<void*>(&b3r_settings_active)},
        {"b3r_set_tune_hooks", reinterpret_cast<void*>(&b3r_set_tune_hooks)},
        {"b3r_set_paused", reinterpret_cast<void*>(&b3r_set_paused)},
        {"b3r_photo_row", reinterpret_cast<void*>(&b3r_photo_row)},
        {"b3r_photo_enter", reinterpret_cast<void*>(&b3r_photo_enter)},
        {"b3r_date_format", reinterpret_cast<void*>(&b3r_date_format)},
        {"b3r_speed_units", reinterpret_cast<void*>(&b3r_speed_units)},
        {"b3r_record_replays", reinterpret_cast<void*>(&b3r_record_replays)},
        {"b3r_fast_loading", reinterpret_cast<void*>(&b3r_fast_loading)},
        {"b3r_hide_save_screens", reinterpret_cast<void*>(&b3r_hide_save_screens)},
        {"b3r_fast_forward", reinterpret_cast<void*>(&b3r_fast_forward)},
        {"b3r_scene_wait", reinterpret_cast<void*>(&b3r_scene_wait)},
        {"b3r_music", reinterpret_cast<void*>(&b3r_music)},
        {"b3r_music_volume", reinterpret_cast<void*>(&b3r_music_volume)},       // P1-f
        {"b3r_music_loudness", reinterpret_cast<void*>(&b3r_music_loudness)},   // P1-f
        {"b3r_other_music_apps", reinterpret_cast<void*>(&b3r_other_music_apps)},
        {"b3r_now_playing", reinterpret_cast<void*>(&b3r_now_playing)},
        {"b3r_mod_rows", reinterpret_cast<void*>(&b3r_mod_rows)},
        {"b3r_mod_value", reinterpret_cast<void*>(&b3r_mod_value)},
        {"b3r_mod_take", reinterpret_cast<void*>(&b3r_mod_take)},
        {"b3r_mod_texture", reinterpret_cast<void*>(&b3r_mod_texture)},
        {"b3r_mods_set", reinterpret_cast<void*>(&b3r_mods_set)},
        {"b3r_set_save_hooks", reinterpret_cast<void*>(&b3r_set_save_hooks)},
        {"b3r_menu_actions", reinterpret_cast<void*>(&b3r_menu_actions)},
        {"b3r_pad_mouse", reinterpret_cast<void*>(&b3r_pad_mouse)},
        {"b3r_text_mode", reinterpret_cast<void*>(&b3r_text_mode)},
        {"b3r_text_take", reinterpret_cast<void*>(&b3r_text_take)},
        {"b3r_pad_text", reinterpret_cast<void*>(&b3r_pad_text)},
        {"b3r_game_stopped", reinterpret_cast<void*>(&b3r_game_stopped)},
        {"b3r_perf_on", reinterpret_cast<void*>(&b3r_perf_on)},
        {"b3r_perf_add", reinterpret_cast<void*>(&b3r_perf_add)},
        {"b3r_game_load", reinterpret_cast<void*>(&b3r_game_load)},
        {"b3r_want_key", reinterpret_cast<void*>(&b3r_want_key)},
        {"b3r_submit", reinterpret_cast<void*>(&b3r_submit)},
        {"b3r_submit_at", reinterpret_cast<void*>(&b3r_submit_at)},
        {"b3r_submit_direct", reinterpret_cast<void*>(&b3r_submit_direct)},
        {"b3r_game_poll", reinterpret_cast<void*>(&b3r_game_poll)},
        {"b3r_lag_wait", reinterpret_cast<void*>(&b3r_lag_wait)},
        {"b3r_save_busy", reinterpret_cast<void*>(&b3r_save_busy)},
        {"b3r_close", reinterpret_cast<void*>(&b3r_close)},
        {"b3r_quit_requested", reinterpret_cast<void*>(&b3vita_live_quit)},
        {"b3r_pad_sample", reinterpret_cast<void*>(&b3vita_live_pad_sample)},
        {"b3r_pad_key", reinterpret_cast<void*>(&b3vita_pad_key)},
        {"b3r_pad_context", reinterpret_cast<void*>(&b3vita_pad_context)},
    };
    for (const Entry& e : table)
        if (std::strcmp(e.name, name) == 0) return e.fn;
    return nullptr;
}

}  // namespace b3vita
