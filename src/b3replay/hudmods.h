// hudmods.h -- hudmods: the race HUD's opt-in additions, drawn only.
// - RPM METER (PC SETTINGS > DISPLAY > RACE HUD; ini `rpm_meter`, default off)
// - BOOST BAR SHAKE (the same section; ini `boost_shake`, default off)
#ifndef B3REPLAY_HUDMODS_H
#define B3REPLAY_HUDMODS_H

#include <cstdint>
#include <memory>

#include "hud.h"

namespace b3replay {

struct HudModOptions {
    bool rpm_meter = false;
    bool boost_shake = false;
    bool operator==(const HudModOptions&) const = default;
};

// The meter's look (2D units of the game's 640 x 448 HUD)
constexpr int kRpmSegments = 20, kRpmRedSegments = 3;
constexpr float kRpmGap = 1.0f, kRpmHeight = 3.0f, kRpmBelow = 2.0f;   // between segments; the bar's height; under the plate
constexpr float kRpmSlant = 1.5f;                                       // the segments' lean (the HUD plates' slant)
// The segments' colours as GS RGBA bytes (0x80 = 1.0; red in the low byte): lit in the speedometer plate's blue (RGB
// 70, 140, 230), the last kRpmRedSegments red (224, 44, 24) when lit, unlit a faint navy (no panel behind the bar)
constexpr std::uint32_t kRpmLit = 0x80734623U, kRpmRed = 0x800C1670U, kRpmUnlit = 0x48281408U;
constexpr float kShakeX = 2.0f, kShakeY = 3.0f;                         // the shake's reach either way
constexpr std::uint32_t kShakeFrames = 3;                               // frames per place

// The shake's offset for a HUD frame serial (deterministic: a replay shakes the same)
void hud_shake_offset(std::uint32_t serial, float& dx, float& dy);
// The lit segments for a fill 0..1 (a segment lights when the fill reaches its middle)
int hud_rpm_lit(float fraction);

// The frame with the additions `o` asks for; `in` itself when there is nothing to add. Kept while the frame and the
// options are the same (one copy per captured frame).
class HudMods {
public:
    std::shared_ptr<const HudFrame> apply(const std::shared_ptr<const HudFrame>& in, const HudModOptions& o);
    // The frame apply() gave for `in` (the split screen's placement reads the laid-out draws), else `in`
    const HudFrame& laid_out(const std::shared_ptr<const HudFrame>& in) const { return in == src_ && out_ ? *out_ : *in; }
    // the additions on a frame
    static void add_rpm_meter(HudFrame& f);
    static void shake_boost_bars(HudFrame& f);

private:
    std::shared_ptr<const HudFrame> src_, out_;
    HudModOptions opts_;
};

}  // namespace b3replay

#endif
