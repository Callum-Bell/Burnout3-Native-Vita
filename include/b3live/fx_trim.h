#pragma once
// The particle sprites trimmed to their texture's visible alpha (b3replay sparks.h B3VITA_FX_TRIM / B3VITA_FX_FILL,
// effects.cpp) and its byte check in the GXM backend (b3gfx_gxm_crashgpu.inc, B3VITA_FX_TRIM_VERIFY). All default off. The
// backend sets g_fx_trim_dead when a checked frame's two pictures differ: later builds are not trimmed. FX_TRIM also cuts the
// strip quads (the crash smoke's TRISTRIP billboards; sparks.cpp fx_trim_quad) against each particle's own vertex alpha.
#include <algorithm>
#include <atomic>
#include <cstdlib>

namespace b3live {

inline std::atomic<bool> g_fx_trim_dead{false};

// B3VITA_FX_TRIM=1. (review) Off where the masks' assumptions fail: B3VITA_3D_SCALE below 600 wide (the mip estimate takes
// the native pixel as >= 0.75 of the PS2's: 600 x 340 against 640 x 448) and B3VITA_GPU_PALMIP=1 (generated levels snapped
// to the nearest palette colour: a texel the masks hold at alpha 0 may take a colour with alpha > 0).
inline bool fx_trim_on() {
    static const bool on = [] {
        const char* e = std::getenv("B3VITA_FX_TRIM");
        if (!(e && *e == '1')) return false;
        const char* s = std::getenv("B3VITA_3D_SCALE");
        const int w = s && *s ? std::atoi(s) : 960;
        if (w >= 320 && w < 600) return false;
        const char* pm = std::getenv("B3VITA_GPU_PALMIP");
        return !(pm && *pm == '1');
    }();
    return on;
}
inline bool fx_fill_on() {   // B3VITA_FX_FILL=1
    static const bool on = [] { const char* e = std::getenv("B3VITA_FX_FILL"); return e && *e == '1'; }();
    return on;
}
inline int fx_trim_verify_every() {   // B3VITA_FX_TRIM_VERIFY=<n> (with FX_TRIM 1): every n-th particle build checked; 0 none
    static const int n = [] {
        const char* e = std::getenv("B3VITA_FX_TRIM_VERIFY");
        return e && *e && fx_trim_on() ? std::max(0, std::atoi(e)) : 0;
    }();
    return n;
}
// B3VITA_FX_SMOKE_CAP=<n> (1..1000; a picture change, default off; sparks.h FxCapStats): each particle build's fill capped at
// n / 100 screens, the faintest / most distant particles left out first. 0: off.
inline float fx_smoke_cap() {
    static const float cap = [] {
        const char* e = std::getenv("B3VITA_FX_SMOKE_CAP");
        const int n = e && *e ? std::atoi(e) : 0;
        return n > 0 ? float(std::min(n, 1000)) / 100.0f : 0.0f;
    }();
    return cap;
}

}  // namespace b3live
