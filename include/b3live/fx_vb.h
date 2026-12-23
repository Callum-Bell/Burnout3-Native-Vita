#pragma once
// The effects' vertex buffers for the GPU class split's effect sub-classes (b3gfx_gxm_crashgpu.inc,
// B3VITA_GPU_CRASHSPLIT_FX=1 with B3VITA_GPU_CRASHSPLIT=1). Effects notes each buffer's id where it puts it in a DrawItem
// (ids are kept: update_vertex_buffer keeps them); the GXM backend's cg_class compares a draw's vertex buffer with them to
// split the effect classes into popcorn, particles / smoke, sparks and the flash. Off: one cached flag load a note.
// Measurement only.
#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace b3live {

enum FxVb : int { kFxVbPopcorn = 0, kFxVbParticles, kFxVbSparks, kFxVbSparksHalf, kFxVbFlash, kFxVbCount };
inline std::atomic<std::uint32_t> g_fx_vb[kFxVbCount] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};   // (b3gfx::kNone: none yet)

// also on with B3NATIVE_FX_HALFRES > 0 (its layer picks the post-fog effects by these buffers); the notes are a store
// of an id each, nothing else changes
inline bool fx_vb_on() {
    static const bool on = [] {
        const char* a = std::getenv("B3VITA_GPU_CRASHSPLIT");
        const char* b = std::getenv("B3VITA_GPU_CRASHSPLIT_FX");
        const char* h = std::getenv("B3NATIVE_FX_HALFRES");
        return (a && *a == '1' && b && *b == '1') || (h && std::atoi(h) > 0);
    }();
    return on;
}
inline void fx_vb_note(int k, std::uint32_t vb) {
    if (fx_vb_on()) g_fx_vb[k].store(vb, std::memory_order_relaxed);
}

}  // namespace b3live
