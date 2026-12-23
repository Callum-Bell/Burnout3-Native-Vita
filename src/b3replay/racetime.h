// racetime.h -- todrace: the DAY / NIGHT label on the track pages (Single Event's SELECT OPTIONS and JUNCTION
// SELECTION, Multiplayer's REGION / TRACK; tools/native/race_time.h has the pages, their inputs and the choice's
// lifetime).
#ifndef B3REPLAY_RACETIME_H
#define B3REPLAY_RACETIME_H

#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include "../native/input_bindings.h"
#include "driverlabels.h"
#include "hud.h"
#include "prompts.h"

namespace b3replay {

// The label's text: "Time of day: Day", "Time of day: Night", "Time of day: Default (Day)" (`setting_night`: what
// Default gives), in `language` (a disc code: FR GE IT SP DU SW; else English)
std::string race_time_text(int choice, bool setting_night, const std::string& language);
// The prompt glyph of a gamepad input (the DualShock position it is at: South Cross, LB L1, the triggers L2 / R2, the
// stick clicks L3 / R3, Back Select ...)
bool race_time_pad_glyph(b3native::input::PadInput in, PadButton& out);

// Where the label goes (640 x 448 picture units): its right end, the middle of its line, the text's line height (its
// capitals as tall as the bar's, ~12 units), the button's height (the bar's glyphs'); the text in the bar's blue
constexpr float kRaceTimeRight = 603.0f, kRaceTimeMid = 370.0f, kRaceTimeH = 19.0f, kRaceTimeGlyphH = 16.0f;
constexpr std::uint32_t kRaceTimeText = 0x00C0985Au;   // RGB 90, 152, 192 (as HostUiQuad::rgba: red in the low byte)

class RaceTimeLabel {
public:
    // The label as host-UI quads (View::host_ui_list), kept while nothing changes (the view keeps its build); null
    // while hidden (`opacity` 0) or before the game's fonts are captured.
    std::shared_ptr<const HostUi> ui(const std::shared_ptr<const HostFonts>& fonts,
                                     const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, int choice,
                                     std::uint8_t opacity, bool setting_night, PromptDevice d, std::uint16_t key,
                                     b3native::input::PadInput pad, const std::string& language);

private:
    struct Key {
        const HostFonts* fonts = nullptr;
        std::uint32_t font_serial = 0;
        int choice = -1;
        std::uint8_t opacity = 0;
        bool night = false;
        PromptDevice device = PromptDevice::kPlayStation;
        std::uint16_t key = 0;
        b3native::input::PadInput pad = b3native::input::PadInput::None;
        std::string language;
        bool operator==(const Key&) const = default;
    } built_key_;
    std::shared_ptr<const HostUi> built_;
    std::shared_ptr<const HostUi::Image> glyph_;
    float glyph_aspect_ = 0;
    std::uint32_t serial_ = 0;
};

// tools/native/single_eliminator.h: TIMED ELIMINATION's countdown in a race, in the lettering of the race's own
// captions
constexpr float kElimMid = 320.0f, kElimTop = 50.0f, kElimH = 34.0f;
constexpr int kElimWarnSeconds = 5;
std::string elim_countdown_text(int seconds, const std::string& language);   // the lead-in (the seconds drawn after it)
class ElimCountdown {
public:
    // The countdown as host-UI quads (View::host_ui_list), kept while nothing changes; null while none (`seconds` < 0)
    // or before the game's fonts are captured
    std::shared_ptr<const HostUi> ui(const std::shared_ptr<const HostFonts>& fonts,
                                     const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                                     const HostElimTimer& t, const std::string& language);

private:
    const HostFonts* fonts_ = nullptr;
    std::uint32_t font_serial_ = 0;
    int seconds_ = -2;
    std::uint32_t colours_[4] = {};
    std::string language_;
    std::shared_ptr<const HostUi> built_;
    std::uint32_t serial_ = 0;
};

// tools/native/gearbox.h: the manual gearbox's gear on the race HUD, drawn as the HUD draws its POS (CB3HUDPos
// 0x335AB0 / 0x3356A0: the graphics manager's font; the label as its labels, 27 units in its label colour +0x40; the gear
// as its position digits, 56 units, 1.5 wide, the blend +0x60 -> +0x60 / +0x30 at 0.75; the four-way black outline):
// "GEAR" and 1..6, N, R, right-aligned above the speedometer
constexpr float kGearRight = 606.0f, kGearTop = 328.0f;
std::string gear_label(const std::string& language);
std::string gear_text(int gear);   // "R", "N", "1".."9"
class GearIndicator {
public:
    std::shared_ptr<const HostUi> ui(const std::shared_ptr<const HostFonts>& fonts,
                                     const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, const HostGear& g,
                                     const std::string& language);

private:
    const HostFonts* fonts_ = nullptr;
    std::uint32_t font_serial_ = 0, colours_[4] = {}, serial_ = 0;
    int gear_ = -3;
    std::string language_;
    std::shared_ptr<const HostUi> built_;
};

// DRIVER LABELS (driverlabels.h has the layout)
class DriverLabels {
public:
    // The labels as host-UI quads (View::host_ui_list slot 1), cover 4 (over the wide picture); null for none, the
    // setting Off or before the game's fonts are captured
    std::shared_ptr<const HostUi> ui(const std::shared_ptr<const HostFonts>& fonts,
                                     const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures,
                                     const std::vector<DriverLabel>& labels, int mode, int speed_units);

private:
    std::uint32_t serial_ = 0;
};

// tools/native/replay_view.h: the REPLAY prompt on a race's results page (the record 'HRV1' state 1)
constexpr float kReplayPromptRight = 500.0f, kReplayPromptMid = 418.5f, kReplayPromptH = 25.0f, kReplayPromptGlyphH = 19.0f;
class ReplayPrompt {
public:
    // null while hidden (`shown` false) or before the game's fonts are captured; `key`: the REPLAY key (0 none)
    std::shared_ptr<const HostUi> ui(const std::shared_ptr<const HostFonts>& fonts,
                                     const std::map<std::uint64_t, std::shared_ptr<const HudTexture>>& textures, bool shown,
                                     PromptDevice d, std::uint16_t key, const std::string& language);

private:
    const HostFonts* fonts_ = nullptr;
    std::uint32_t font_serial_ = 0;
    PromptDevice device_ = PromptDevice::kPlayStation;
    std::uint16_t key_ = 0;
    std::string language_;
    std::shared_ptr<const HostUi> built_;
    std::shared_ptr<const HostUi::Image> glyph_;
    float glyph_aspect_ = 0;
    std::uint32_t serial_ = 0;
};

}  // namespace b3replay

#endif
