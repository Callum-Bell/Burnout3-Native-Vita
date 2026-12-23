// docs/pc-settings.md: our PC settings applied to the native renderer's view. Every value is drawn-only.
#ifndef B3REPLAY_PCSETTINGS_H
#define B3REPLAY_PCSETTINGS_H

#include "b3settings/settings.h"

namespace b3replay {

class View;

// The view-level rows (effects, post, HUD layout, car detail, damage, camera). The window / device / loop rows (MSAA,
// filter, VSync, fullscreen, frame cap, interpolation, road shine, FPS counter) are applied by the caller.
void apply_view(View& v, const b3settings::Settings& s);
}  // namespace b3replay
namespace b3gfx { struct Options; }
namespace b3replay {
// The texture filter row into the device options (applies when the device is made).
void filter_options(b3settings::Filter f, b3gfx::Options& o);
// RENDER SCALE into the device options (the percent of the settings)
void scale_options(const b3settings::Settings& s, b3gfx::Options& o);
// d3d12: GRAPHICS API's device name for b3gfx::Options::driver: "" (Auto: Vulkan, then Direct3D 12), "vulkan" or
// "direct3d12"; "" off Windows (SDL's choice: Vulkan on Linux, Metal on macOS)
std::string graphics_api_driver(const b3settings::Settings& s);

}  // namespace b3replay

#endif
