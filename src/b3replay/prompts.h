// prompts.h -- button prompts for the device in use: every button glyph the game draws (the front end's prompt bar
// "Select (X)  (T) Back", its d-pad hint, the dialogs' and the race intro's prompts, the shoulder-button pictures)
#ifndef B3REPLAY_PROMPTS_H
#define B3REPLAY_PROMPTS_H

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "../native/input_keys.h"
#include "hud.h"

namespace b3replay {

// The device whose buttons the prompts show. kPlayStation: the game's own (PS2 / PS3 pads, and no pad known);
// kPlayStationModern: the game's face and shoulder pictures, its Start as the OPTIONS button.
enum class PromptDevice : std::uint8_t { kKeyboard, kPlayStation, kXbox, kNintendo, kGeneric, kPlayStationModern };
const char* prompt_device_name(PromptDevice d);                  // "keyboard", "PlayStation", "PS5", ...
bool prompt_device_parse(std::string_view s, PromptDevice& d);   // a name above, any case ("ps4" / "ps5": the modern one)

// A pad's device from SDL (no SDL here: its values, which nativepad.cpp static_asserts): the pad's type first (PS3: the
// game's own; PS4 / PS5: the modern PlayStation)
constexpr int kSdlTypePS3 = 4, kSdlTypePS4 = 5, kSdlTypePS5 = 6;           // SDL_GamepadType
constexpr int kSdlLabelA = 1, kSdlLabelB = 2, kSdlLabelCross = 5;          // SDL_GamepadButtonLabel
PromptDevice prompt_device_for_pad(int sdl_gamepad_type, int sdl_south_label);

// PC SETTINGS > GAME > INTERFACE > BUTTON PROMPTS (b3settings::Settings::button_prompts): automatic, or one device's
// always.
enum class PromptMode : std::uint8_t { kAuto, kPlayStation, kXbox, kNintendo, kGeneric, kKeyboard, kPlayStationModern };
constexpr int kPromptModes = 7;
PromptDevice prompt_resolve(int mode, PromptDevice tracked);   // the device the prompts show

// The DualShock buttons a prompt can name
enum class PadButton : std::uint8_t { kCross, kCircle, kSquare, kTriangle, kL1, kR1, kL2, kR2, kL3, kR3, kStart, kSelect, kCount };
constexpr int kPadButtons = int(PadButton::kCount);
const char* pad_button_name(PadButton b);

// The keys bound to each button (the key caps), from a key map in the menus' or the driving context: per button the key
// a player most likely uses (Enter over Space for Cross in menus; W over Enter for it while driving), 0 = none.
struct PromptKeys {
    std::array<std::uint16_t, kPadButtons> scancode{};
    // the glyph each button shows when the gamepad bindings moved it, 1 + PadButton (0: its own)
    std::array<std::uint8_t, kPadButtons> pad{};
    bool operator==(const PromptKeys&) const = default;
    PadButton shown(PadButton b) const {
        const std::uint8_t g = std::size_t(b) < pad.size() ? pad[std::size_t(b)] : 0;
        return g ? PadButton(g - 1) : b;
    }
    bool pad_moved(PadButton b) const { return shown(b) != b; }
    bool pad_remapped() const {
        for (std::uint8_t g : pad) if (g) return true;
        return false;
    }
};
PromptKeys prompt_keys(const std::vector<b3native::input::KeyBinding>& map, bool driving);
// a pad device's PromptKeys from the gamepad bindings' glyph positions (input_bindings.h pad_glyphs: per Ds2 button,
// the Ds2 button whose default position its first bound input is at).
PromptKeys prompt_pad_glyphs(const std::array<b3native::input::Ds2, 16>& glyphs);
// Whether the prompts substitute the game's button draws at all: every device but the PlayStation (the game's own), and
// the PlayStation too once its gamepad bindings moved a button (the moved buttons are redrawn)
bool prompts_substituted(PromptDevice d, const PromptKeys& keys);
// A key cap's label for an SDL scancode: "ENTER", "ESC", "A", "F1", "UP" ... ("?" for one without a name)
std::string key_cap_name(std::uint16_t scancode);

// The text on a device's button ("A", "LB", "ZL", "+"; the key's name for the keyboard; the PlayStation's own names:
// "CROSS", "L1", "START")
std::string prompt_label(PromptDevice d, PadButton b, const PromptKeys& keys = {});

// Automatic switching: the last device that produced input is the active one.
class PromptDeviceTracker {
public:
    static constexpr double kAxisHold = 0.15, kAxisSettle = 0.5;
    void press(PromptDevice d, double t);                    // a key or pad button went down, or a pad connected
    void axis(PromptDevice d, bool past_half, double t);     // a pad's sticks / triggers this frame (each pad, each frame)
    void pads_gone(bool keyboard_used, double t);            // the last pad was removed
    PromptDevice active() const { return known_ ? active_ : PromptDevice::kPlayStation; }
    bool known() const { return known_; }

private:
    void set(PromptDevice d, double t);
    PromptDevice active_ = PromptDevice::kPlayStation, pending_ = PromptDevice::kPlayStation;
    bool known_ = false, has_pending_ = false;
    double pending_since_ = 0, switched_at_ = -1e9;
};

namespace glyph { struct Canvas; }
// Button `b`'s glyph (its base, then its symbol) painted over `c` with its box's top left at (x0, y0), `h` pixels high;
// returns its width (a face button is square, Start / Select 33 x 21, the shoulders 35 x 15).
float paint_prompt_glyph(glyph::Canvas& c, float x0, float y0, float h, PromptDevice d, PadButton b, const PromptKeys& keys = {});

// The picture layers of a button: its base (the ring / key cap / pill, tinted by the game like its ring) and its symbol
enum class GlyphLayer : std::uint8_t { kBase, kSymbol };

// Our glyphs, one cell per (button, layer) plus the d-pad's two arms, rasterised for a window `window_h` pixels high (a
// 21-unit button is 21 / 448 of it). RGBA8, straight alpha; the colours as drawn at the game's full vertex colour.
class PromptAtlas {
public:
    struct Rect { float u0 = 0, v0 = 0, u1 = 0, v1 = 0; };
    void build(PromptDevice d, const PromptKeys& keys, int window_h);
    int width() const { return w_; }
    int height() const { return h_; }
    const std::vector<std::uint8_t>& rgba() const { return rgba_; }
    PromptDevice device() const { return device_; }
    const PromptKeys& keys() const { return keys_; }
    int built_for() const { return window_h_; }
    Rect cell(PadButton b, GlyphLayer l) const { return cells_[std::size_t(b) * 2 + std::size_t(l)]; }
    // The part of a cell its picture covers (alpha over 1/8; the whole cell when empty): a round Start is narrower than
    // its 33 x 21 box (the title's line lays the words out by it)
    Rect ink(PadButton b, GlyphLayer l) const { return ink_[std::size_t(b) * 2 + std::size_t(l)]; }
    Rect dpad_arm(bool left_right) const { return arms_[left_right ? 1 : 0]; }
    // Whether button `b`'s cells hold a round button (a disc in a ring: a face button, a stick, a round Start / Select;
    // the bound position's): prompt_substitute keeps those round on screen
    bool round(PadButton b) const { return round_[std::size_t(b)]; }

private:
    std::vector<std::uint8_t> rgba_;
    int w_ = 0, h_ = 0, window_h_ = -1;
    PromptDevice device_ = PromptDevice::kPlayStation;
    PromptKeys keys_{};
    std::array<Rect, kPadButtons * 2> cells_{}, ink_{};
    std::array<Rect, 2> arms_{};
    std::array<bool, kPadButtons> round_{};
};

// One HUD draw of a button picture redrawn from `atlas`: `tex_name` / `tex_w` x `tex_h` are the draw's raster (its name
// and size in texels: HudTexture name, w, h), `tri` its triangles.
bool prompt_substitute(std::string_view tex_name, int tex_w, int tex_h, const std::vector<HudVertex>& tri, const PromptAtlas& atlas,
                       std::vector<HudVertex>& out, float unit_aspect = 0.0f);
// the pad button (libpad2 index, include/b3live/menu_input.h pad::) piece `piece` (quad: 6 vertices) of a draw of
// `tex_name` shows by its texel rectangle
int prompt_piece_button(std::string_view tex_name, int tex_w, int tex_h, const std::vector<HudVertex>& tri, std::size_t piece);
// Whether a raster name is one of the game's button pictures (the draws prompt_substitute looks at)
bool prompt_texture(std::string_view tex_name);

// ---- the title's "Press START button to continue" ----
// The title screen's line is GlobalFont text, not a button object, so prompt_substitute never sees it.

// The character each quad (6 vertices) of a draw of font `f` shows, 0 for a quad that is none of its glyphs.
std::u16string font_quad_chars(const HostFont& f, const HudTexture& t, const std::vector<HudVertex>& tri);
// the same characters through an index of the font's glyphs by u (font_glyph_index; the HUD build asked this of every
// font draw of 26+ letters each tick, every quad against every glyph)
struct FontGlyphIndex {
    std::vector<std::uint32_t> order;   // glyph indices, sorted by (u, index)
    std::vector<float> u;               // their u
};
FontGlyphIndex font_glyph_index(const HostFont& f);
std::u16string font_quad_chars(const HostFont& f, const HudTexture& t, const std::vector<HudVertex>& tri, const FontGlyphIndex& ix);

// One occurrence of a line of text in a draw: its quads (spaces draw none) and the word's within them
struct TextLineMatch { std::size_t line_first = 0, line_quads = 0, word_first = 0, word_quads = 0; };
// Every place `chars` (font_quad_chars) holds the whole line `line` -- its characters in order, left to right on one
// row, the gaps where `line` has a space wider than every gap between letters
std::vector<TextLineMatch> find_text_line(const std::vector<HudVertex>& tri, std::u16string_view chars, std::u16string_view line,
                                          std::u16string_view word);

constexpr std::u16string_view kTitleLine = u"Press START button to continue", kTitleWord = u"START";
// The glyph's height over the word's quads' (their cap height and a little: the button a bit taller than the letters)
constexpr float kTitleGlyphScale = 1.45f;
// The title's line in a font draw (`tri`, `chars`) with START drawn as the atlas's device's Start button
bool title_start_swap(const std::vector<HudVertex>& tri, std::u16string_view chars, const PromptAtlas& atlas, std::vector<HudVertex>& text,
                      std::vector<HudVertex>& glyph);

// ---- the car series' shoulder glyphs ----
// With PC SETTINGS > CAR SERIES ON L1 / R1 on, L1 / R1 change the car series on the car select and YOUR GARAGE pages
// (src/native/input_keys.h ShoulderSeries, tools/native/car_select.h).
constexpr std::string_view kSeriesArrowTexture = "CarArrow";
constexpr float kSeriesGlyphH = 15.0f, kSeriesGlyphGap = 4.0f;
// `arrows`: the triangles of each draw of the CarArrow texture in a frame (quads of 6 vertices, in draw order).
bool series_glyphs(const std::vector<const std::vector<HudVertex>*>& arrows, const PromptAtlas& atlas,
                   std::vector<std::vector<HudVertex>>& out);

}  // namespace b3replay

#endif
