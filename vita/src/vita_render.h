// the renderer's C ABI (src/b3replay/inproc.cpp's b3r_* functions) on the Vita, linked into the eboot and found by
// name through vita/src/vita_dl.cpp's dlsym. Headless for now: no picture; the pad is the Vita's own controls
// (sceCtrl) composed with native_play's scripted keys (--keys, through src/native/input_keys.h's KeyPad).
#ifndef B3_VITA_RENDER_H
#define B3_VITA_RENDER_H

#include <cstdint>

namespace b3vita {
// native_play asked to end at its next VBlank (b3r_quit_requested), as Start + Select held (MEM-GUARD's clean end)
void request_quit();
// The b3r_* function of that name, or nullptr.
void* render_symbol(const char* name);
// B3VITA_RENDER=1: the in-process renderer's function of that name (vita_render_live.cpp), or nullptr
void* render_live_symbol(const char* name);
// The game's polls handed to the renderer so far (b3r_submit calls; 0 headless) and whether the run has ended
std::uint64_t render_closed();
}  // namespace b3vita

#endif
