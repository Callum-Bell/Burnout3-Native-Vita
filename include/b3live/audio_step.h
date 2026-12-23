#pragma once
// The guest step's serial for the lagged IOP's join (B3NATIVE_AUDIO_STEP_JOIN; platform_rwa.cpp AsyncRwa::vblank). Bumped
// once a guest step by the game view's poll (gameview_native.cpp b3gv_native::poll: every UpdatePort(0) poll, a catch-up
// frame's later steps too); 0 = never bumped (no game view: the plain join). Game thread only.
#include <cstdint>

namespace b3live {
inline std::uint64_t g_audio_step = 0;
}  // namespace b3live
