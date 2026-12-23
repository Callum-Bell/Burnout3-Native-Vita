// pcpage.h -- the PC SETTINGS page in the native renderer. native_play's SETTINGS rows (main menu and race pause menu,
// tools/native/pc_menu.h) ask the renderer to open the page (b3r_settings_open)
#ifndef B3REPLAY_PCPAGE_H
#define B3REPLAY_PCPAGE_H

#include "b3settings/page.h"
#include "b3settings/settings.h"
#include "../native/input_bindings.h"
#include "hud.h"
#include "menumouse.h"
#include "prompts.h"
#include "b3mod/codemod.h"   // the code mods' settings rows (MODS tab)

#include <array>
#include <deque>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace b3replay {

// Our own UTF-8 text as the game's font `f` draws it (its 16-bit codes; a Latin-1 letter the font lacks as its base
// letter), as the PC SETTINGS page lays it out (the track page's label too)
std::u16string host_font_text(const HostFont& f, std::string_view utf8);

// the native game's save card (native_play, b3r_set_save_hooks): the SAVES tab's rows and its export / import.
//   info(folder, n)        the active profile (0: no card this run) and the saves folder
//   request(kind, path)    1 export the profile to `path`, 2 import `path` into it (run on the game's thread)
//   status(text, n)        the serial of the last request's result (0: none yet) and its text
struct SaveHooks {
    int (*info)(char* folder, int n) = nullptr;
    void (*request)(int kind, const char* path) = nullptr;
    int (*status)(char* text, int n) = nullptr;
};

class PcPage {
public:
    static PcPage& instance();
    void set_save_hooks(const SaveHooks& h) { save_ = h; }
    // the window's thread, once a frame: a failed save's status text (native_play's card: it begins "SAVE FAILED",
    // save_store.h ProfileCard::kSaveFailed) the first time it is seen, for the notice; else empty.
    std::string save_alert();
    // native_play, B3NATIVE_SAVE_BUBBLE_BUSY; b3r_save_busy: the game is writing the card (its own progress box hidden
    // by card_silence.h): the window shows the save bubble ("SAVING") meanwhile. Any thread.
    void set_save_busy(bool on) { save_busy_.store(on); }
    bool save_busy() const { return save_busy_.load(); }
    // A file dialog's answer (any thread): the path chosen, or none (error: no dialog on this system; else cancelled).
    void dialog_done(int kind, const char* path, const char* error);
    // the HD pack folder dialog's answer (any thread): applied at the next frame
    void hd_folder_done(const char* path, const char* error);
    // the custom soundtrack's folder dialog's answer (any thread): applied at the next frame
    void music_folder_done(const char* path, const char* error);
    // Any thread (native_play's game thread, b3r_music): the playlist mode and the music folder as the page last had
    // them (published at each frame)
    int music(char* folder, int n);
    int music_volume();   // CUSTOM MUSIC VOLUME in percent, as the page last had it (any thread, b3r_music_volume)
    int music_loudness();   // CUSTOM MUSIC LOUDNESS (0 Off, 1 Even out), as the page last had it (any thread)
    int sound_output();   // SOUND OUTPUT (0 Clean, 1 Original), as the page last had it (any thread, b3r_sound_output)
    // what OTHER MUSIC APPS detects (any thread: native_play's game thread), shown in its description
    void set_now_playing(const std::string& line) {
        std::lock_guard<std::mutex> lock(music_m_);
        now_playing_ = line;
    }

    // Any thread: open (from b3r_settings_open); true while open.
    void request_open() { open_requested_.store(true); }
    bool active() const { return active_.load(); }
    // tools/native/paint_select.h: the car paint panel on SELECT CAR -- the CAR tab's paint rows of the page's player
    // (b3settings::paint_panel_content) in a small box over the page (Menu::panel_items)
    bool panel_open() const { return paint_open_.load(); }
    // Any thread (native_play's game thread, b3r_paint_game): the game's own colour changed on SELECT CAR for `player`
    // (0 / 1)
    void paint_game(int player) { if (player == 0 || player == 1) paint_game_pending_.fetch_or(1 << player); }
    // Any thread (native_play's game thread, b3r_paint_toggle, at the VBlank of the panel's button)
    int paint_toggle(int player);

    // Render thread, once per frame: opens on request, runs the model on `pad` (a DS2 report), returns true when the
    // settings changed (the caller applies `settings()`). Saves `ini` when the page closes.
    bool frame(const std::array<std::uint8_t, 32>& pad, float seconds, const std::string& ini,
               const MenuMouse::PagePointer* mouse = nullptr, float aspect = 4.0f / 3.0f);
    b3settings::Settings& settings() { return settings_; }
    // The settings as read from the ini at the start (the page then writes only the keys it changed, merged into the
    // file as it is at the close: the launcher's edits meanwhile stay)
    void load_settings(const b3settings::Settings& s) {
        settings_ = saved_ = s;
        if (!started_set_) started_ = s, started_set_ = true;   // the values this run started with
        publish_music();
        loaded_.store(true);
    }
    void publish_music();   // (pcpage.cpp: the custom soundtrack's values for the game's thread)
    // the renderer has loaded the settings (settings() holds the defaults)
    bool loaded() const { return loaded_.load(); }
    // PC SETTINGS' APPLY AND RESTART chosen (once: taken by native_play through b3r_restart_requested)
    bool take_restart() { return restart_requested_.exchange(false); }
    // the question box's context, from the window's frame: a race on (APPLY AND RESTART ends it: said), a replay file
    // playing (no APPLY AND RESTART: its settings are the recording's)
    void set_context(bool in_race, bool replay_playback) { in_race_ = in_race, replay_playback_ = replay_playback; }
    // the language our own text is shown in ("" English): LANGUAGE when the disc has it (render thread; hdkey's notice)
    std::string ui_language();
    // the tab buttons' labels follow the prompts' device (LB / RB, L / R, the bound keys)
    void set_prompts(PromptDevice d, const PromptKeys& keys) { prompt_device_ = d; prompt_keys_ = keys; }
    // Offscreen shots: the page's animation clock in game time (b3settings::Menu::set_clock)
    void set_clock(float seconds) { menu_.set_clock(seconds); paint_menu_.set_clock(seconds); }
    // sdk2b, any thread (native_play through b3r_mod_*): the code mods' settings rows (b3mod::rows_to_text; the MODS
    // tab), a value changed by the game side (a script, a replay), and the page's changes for the game
    void set_mod_rows(const std::string& text);
    void set_mod_value(const std::string& qualified, const std::string& value);
    int take_mod_change(char* out, int n);
    // src/native/input_bindings.h: the control bindings from controls.ini at `path` (empty or no file: the defaults; an
    // empty path saves nothing), handed to NativePad.
    void controls_start(const std::string& path);

    // The page as host-UI quads (hud.h HostUi; font texture paths "hudtex:<raster hex>"), for View::host_ui_list. Null
    // while closed or before the fonts are captured.
    std::shared_ptr<const HostUi> ui(const std::shared_ptr<const HostFonts>& fonts,
                                     const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures);
    // B3NATIVE_PCPAGE_PULSE_SPLIT=1, pcpage.cpp: the last ui()'s picture in three parts drawn in order
    std::shared_ptr<const HostUi> ui_part(int k) const { return k == 1 ? split_bar_ : k == 2 ? split_after_ : nullptr; }
    // B3NATIVE_PAGE_HIDE_FE, live.cpp: render thread: the page covers the whole picture (the full page, not the
    // question box or the paint panel; its opening fade over; its last build drawn, so the opaque backdrop is there)
    bool opaque() const { return active_.load() && !ask_open_ && !paint_open_.load() && menu_.opened() && ui_drawn_; }

private:
    void save_action(std::uint32_t id, const b3settings::Env& env);
    // the CONTROLS section (frame(): the rows' texts, their edits, the rebind's popup and its input)
    void controls_env(b3settings::Env& env) const;
    bool controls_edit(const b3settings::Edit& e);
    void controls_flow(const std::array<std::uint8_t, 32>& pad, float seconds, const MenuMouse::PagePointer* mouse);
    void controls_changed(const std::string& what, const std::string& shown = {});   // shown: `what` translated
    void controls_family();   // each player's pad family (the layout Auto shows) from the window's pads
    // the shortcuts the page lists for a device (the keyboard: all; a controller: the ones that take a button)
    static std::vector<b3native::input::PortAction> port_list(b3native::input::Device d);
    // a port action's own CONTROLS row id (b3settings kActionCtlPhotoFirst..; 0: positional from kActionCtlFirst)
    static std::uint32_t port_row_id(b3native::input::PortAction a);
    bool reset_all_armed_ = false;   // RESET ALL CONTROLS asks first
    b3native::input::PadStyle pad_style() const;
    void set_local_status(std::string s);

    const HostFont* font_for(std::uint8_t flags, const HostFonts& fonts,
                             const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures) const;

    std::atomic<bool> open_requested_{false}, active_{false};
    // the car paint panel (its own menu model: the page's focus memory stays the page's)
    std::atomic<bool> paint_open_{false};
    std::atomic<int> paint_game_pending_{0};   // a bit per player: the game's colour changed (b3r_paint_game)
    std::atomic<bool> paint_close_asked_{false};
    std::atomic<int> paint_player_{0};
    bool paint_laid_ = false;   // the render thread has opened the panel's menu (paint_menu_.open)
    b3settings::Menu paint_menu_;
    std::uint64_t paint_edits_ = 0;
    bool paint_step(const std::string& ini);   // the game's colour, the panel laid out, the page's going
    bool paint_frame(const std::array<std::uint8_t, 32>& pad, float seconds, const std::string& ini, const MenuMouse::PagePointer* mouse);
    bool paint_step_report(const std::array<std::uint8_t, 32>& pad, float seconds, const MenuMouse::PagePointer* mouse);
    std::array<std::uint8_t, 32> paint_last_ = b3native::input::neutral_sample();   // the last report taken (held keys repeat)
    bool paint_back_ = false;
    int paint_layer_ = 0;       // the layer the panel's colour rows edit (b3settings kLayerBody ..)
    b3settings::ColourPicker paint_picker_;   // the colour picker (on: it takes the pad)
    int paint_saved_custom_ = 0;               // the layer's switch when the picker opened (BACK puts it back)
    float paint_aspect_ = 4.0f / 3.0f;
    void paint_close(const std::string& ini, const char* why);
    bool save_now(const std::string& ini, std::string& why);   // the merged save (as the page's close); true when saved
    b3settings::Settings settings_;
    b3settings::Settings saved_;   // what the ini held when last read or written by the page
    // the question box (page.h restart_ask_content) when the page closes with a next-start row changed
    b3settings::Settings started_, visit_;   // the values at this run's start and at the page's opening
    bool started_set_ = false;
    std::atomic<bool> loaded_{false};   // load_settings has run
    int visit_next_profile_ = 0;             // SAVE FILE AT START (active-slot.txt) at the page's opening
    bool visit_capture_ = false;             // (taken with the first rows after the opening)
    bool ask_open_ = false;
    b3settings::Menu ask_menu_;
    std::vector<b3settings::PendingChange> ask_changes_;   // translated
    std::atomic<bool> restart_requested_{false};
    std::atomic<bool> save_busy_{false};
    bool in_race_ = false, replay_playback_ = false;
    bool ask_frame(const b3settings::Input& in, const b3settings::Env& env, const std::string& ini);
    bool close_page(const std::string& ini);   // the page's close: the controls flushed, the ini merged and saved
    b3settings::Menu menu_;
    // OWN-C2.1 (B3NATIVE_PAGE_LATCH): per button (report bits 0-15) what the page's input showed last frame and the
    // presses still to show (each one frame down after a frame up)
    std::array<bool, 16> latch_prev_{};
    std::array<std::uint8_t, 16> latch_queue_{};
    std::uint64_t latch_steps_ = 0;
    bool sec_prev_[2] = {true, true};
    std::uint64_t edits_ = 0, serial_ = 0, built_serial_ = ~0ull;
    std::shared_ptr<const HostUi> built_;
    // B3NATIVE_PCPAGE_FAST, pcpage.cpp: the SAVES rows' card probes kept (taken at most once a second)
    decltype(b3settings::Env::profile_used) probe_used_{};
    int probe_next_ = 0, probe_profile_ = -1;
    std::string probe_folder_;
    std::uint64_t probe_ns_ = 0, visits_ = 0, probe_visit_ = ~0ull;
    bool ui_drawn_ = false;   // the last ui() gave a picture
    // B3NATIVE_PCPAGE_PULSE_SPLIT: the split parts of the last build (ui_part) and the focus bar's item index
    std::shared_ptr<const HostUi> split_before_, split_bar_, split_after_;
    std::size_t dirty_pulse_ = std::size_t(-1);
    std::uint32_t built_fonts_ = 0;
    // B3NATIVE_PCPAGE_DIRTY, pcpage.cpp: the last frame's translated rows with what they were built from (the settings,
    // the host's Env, the start's values, the popup, the prompt device)
    std::shared_ptr<const b3settings::Content> dirty_content_;
    b3settings::Settings dirty_settings_, dirty_started_;
    b3settings::Env dirty_env_;
    std::string dirty_popup_;
    int dirty_pdev_ = -1;
    std::vector<b3settings::Item> dirty_items_;
    std::vector<std::uintptr_t> dirty_ui_key_;
    std::shared_ptr<const HostUi> dirty_ui_;
    std::vector<std::shared_ptr<const void>> dirty_hold_;   // (the key's fonts / glyph image / textures kept alive)
    bool warned_ = false;
    PromptDevice prompt_device_ = PromptDevice::kPlayStation;
    PromptKeys prompt_keys_{};
    // the prompt bar's and the tab bar's button glyphs (prompts.h paint_prompt_glyph, and the D-pad / arrow keys drawn
    // here), one picture for the device in use; a cell per name (b3settings kGlyphPrefix names)
    struct GlyphCell { float u0 = 0, v0 = 0, u1 = 0, v1 = 0, aspect = 1; };
    std::map<std::string, GlyphCell> glyph_cells_;
    std::shared_ptr<const HostUi::Image> glyph_image_;
    PromptDevice glyph_device_ = PromptDevice::kPlayStation;
    PromptKeys glyph_keys_{};
    std::uint32_t glyph_serial_ = 0;
    PromptKeys page_prompt_keys() const;   // the keyboard: the menus' keys, the section keys on L2 / R2
    void build_glyphs();
    SaveHooks save_;
    std::mutex save_m_;
    std::string save_local_;     // a dialog's own result (no file chosen, no dialog), until the next request's result
    int save_serial_seen_ = 0;
    int alert_serial_seen_ = 0;   // save_alert's
    int save_profile_ = 0;
    std::string save_folder_;
    bool hd_pending_ = false;    // a folder chosen (hd_pending_dir_), to apply on the page's thread
    std::string hd_pending_dir_, hd_status_;
    bool music_pending_ = false;  // the music folder chosen (music_pending_dir_), to apply on the page's thread
    std::string music_pending_dir_, music_status_;
    std::mutex music_m_;         // the published music settings (music_folder_pub_, playlist_mode_pub_)
    std::string controls_path_;
    bool controls_unsynced_ = false;   // controls.ini written since the page opened, not yet flushed to the disk
    // 1.0.1 LANGUAGE: the imported languages (<preferences>/languages, beside controls.ini), scanned once
    std::vector<std::pair<std::string, std::string>> languages_;
    bool languages_scanned_ = false;
    void scan_languages();   // languages_, once
    // portable mode: the PORTABLE MODE row's state (found once: a write probe of the install folder), shown only when
    // the page edits the player's own data folder (controls.ini there: a window run of the native game)
    bool portable_known_ = false;
    b3settings::Env::Portable portable_;
    std::string portable_dir_;   // the data folder the request goes into (UTF-8)
    void portable_scan();
    b3native::input::Controls controls_ = b3native::input::default_controls();
    std::size_t ctl_player_ = 0, ctl_device_ = 0, ctl_view_ = 0;
    b3native::input::RebindFlow flow_;
    bool flow_left_ = true, flow_right_ = true, flow_confirm_ = true, flow_back_ = true;   // the conflict's edges
    std::string ctl_status_;
    std::string music_folder_pub_;
    std::string now_playing_;
    int playlist_mode_pub_ = 0;
    int music_volume_pub_ = 100;   // CUSTOM MUSIC VOLUME
    int sound_output_pub_ = 0;     // SOUND OUTPUT
    int music_loudness_pub_ = 1;   // CUSTOM MUSIC LOUDNESS
    std::mutex mod_m_;            // the code mods' rows and the changes made here
    std::vector<b3mod::SettingRow> mod_rows_;
    std::deque<std::string> mod_changes_;
};

}  // namespace b3replay

#endif
