#pragma once
// The render thread's position marks for the Vita's marker sampler (B3VITA_RPROF, vita/src/vita_main.cpp). A mark is a byte
// on a small stack the sampler thread (another core) reads every ~1 ms with the render thread's state and b3perf's current
// stage. Off (no sampler, the PC builds) a mark is one load and compare. Only the thread the sampler names (its TPIDRURO)
// writes; marks from any other thread do nothing.
#include <cstdint>

namespace b3rmark {

enum Mark : std::uint8_t {
    kNone = 0,
    // b3gfx_gxm.cpp: draw_frame
    kFrameTop, kAdopt, kLog, k2dClassify, kSceneSetup, kBegin3d, kScene3d, kSceneSky, kSceneEnd, kOverlay, kEndScene,
    kPresent, kPresentBegin, kPresentEnd, kDisplayQueue, kFrameStats, kFrameTail,
    // draw_item / draw_car
    kDiEntry, kDiPre, kDiSelect, kDiState, kDiUni, kDiDraw, kDcSelect, kDcState, kDcUni, kDcDraw, kDcUb, kDiUb,
    // uploads
    kUpload, kUploadCopy,
    // b3replay/live.cpp: the frame loop
    kLoopTop, kLoopEvents, kLoopFeed, kLoopMid, kLoopUpdate, kLoopDrawlist, kLoopInterp, kLoopWorld, kLoopHud, kLoopOverlays,
    kLoopDrawFrame, kLoopOut,
    // b3view: draw_list
    kViewStatic, kViewCars, kViewCoronas, kViewEffects, kViewPopcorn, kViewTrails, kViewParticles, kViewSort, kViewOther,
    // inside view_cars (a vehicle's pose / model lookup, add_car_draws, patch_car_draws, the tick record), view_sort
    // (static_join, the merge pass) and scene_3d (the car palette's gathering)
    kCarPose, kCarAdd, kCarPatch, kCarRec, kSortJoin, kSortMerge, kCpGather,
    // the popcorn helper (started; taken back and built here; waited for), the loop's unmarked steps (live.cpp),
    // dl_interp's parts and draw_frame's top steps (b3gfx_gxm.cpp)
    kPopKick, kPopTake, kPopWait, kLoopParams, kLoopHudArm, kLoopHudJoin, kLoopHudNext, kLoopTail, kInterpFrame, kInterpBlend,
    kC2dScan, kC2dRead, kSceneWalk,
    kMarkCount
};
inline const char* const kName[kMarkCount] = {
    "-",
    "frame_top", "adopt", "gfx_log", "2d_classify", "scene_setup", "begin_3d", "scene_3d", "scene_sky", "scene_end", "overlay", "end_scene",
    "present", "present_begin", "present_end", "display_queue", "frame_stats", "frame_tail",
    "di_entry", "di_pre", "di_select", "di_state", "di_uni", "di_draw", "dc_select", "dc_state", "dc_uni", "dc_draw", "dc_ub", "di_ub",
    "upload", "upload_copy",
    "loop_top", "loop_events", "loop_feed", "loop_mid", "loop_update", "loop_drawlist", "loop_interp", "loop_world", "loop_hud",
    "loop_overlays", "loop_draw_frame", "loop_out",
    "view_static", "view_cars", "view_coronas", "view_effects", "view_popcorn", "view_trails", "view_particles", "view_sort", "view_other",
    "car_pose", "car_add", "car_patch", "car_rec", "sort_join", "sort_merge", "cp_gather",
    "pop_kick", "pop_take", "pop_wait", "loop_params", "loop_hud_arm", "loop_hud_join", "loop_hud_next", "loop_tail", "interp_frame",
    "interp_blend", "c2d_scan", "c2d_read", "scene_walk",
};

constexpr unsigned kDepth = 16;
struct Stack {
    volatile std::uint8_t mark[kDepth] = {};
    volatile std::uint32_t depth = 0;
};
inline Stack g_stack;
inline volatile std::uintptr_t g_tp = 1;   // the marked thread's TPIDRURO (1: none; set by the sampler's start)
// the render thread's frame kind for the sampler (live.cpp sets it once the frame is known): 0 other (front end, 30
// mode, split screen), 1 a 60-mode tick frame, 2 a 60-mode in-between frame drawn whole, 3 a reprojected in-between
// frame
inline volatile std::uint8_t g_kind = 0;
// B3VITA_PROF_CTX=1|<VBlanks> (a measurement): the race context both samplers file their samples under. native_play's VBlank
// hook sets g_ctx while g_ctx_on (from the player's crash byte, the race test, the VBlank count, the crash sub-step calls):
//   0 other (front end, loading), 1 race, 2 start (the race's first B3VITA_PROF_CTX VBlanks, default 3600, nobody crashed),
//   3 crash (the player's car crashed), 4 wreck (other wrecks stepped in the last 30 VBlanks, the player not crashed)
inline volatile int g_ctx_on = 0;
inline volatile std::uint8_t g_ctx = 0;
inline volatile std::uint32_t g_wreck_calls = 0;   // crashsub.cpp: CB3VehiclePhysics::Update hook calls while g_ctx_on
constexpr unsigned kCtxCount = 5;
inline const char* const kCtxName[kCtxCount] = {"other", "race", "start", "crash", "wreck"};

inline std::uintptr_t tp() {
#if defined(__vita__) || defined(__arm__)
    std::uintptr_t v;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
    return v;
#else
    return 0;
#endif
}
inline bool mine() { return tp() == g_tp; }

// the sampler follows the render pipe's submitter instead of the loop thread. vita_main sets g_follow before the
// sampler starts; the submitter calls follow_here() once it runs (renderpipe.h place()): its marks (draw_item's /
// draw_car's di_* / dc_*, draw_frame's) are then the ones written, and the sampler reads that thread's state (g_uid).
// The loop thread's own marks stop.
inline volatile int g_follow = 0;
inline volatile std::int32_t g_uid = -1;   // the followed thread's UID (-1: the sampler's own thread choice)
inline void follow_here(std::int32_t uid) {
    if (!g_follow) return;
    g_tp = tp();
    g_uid = uid;
}

// A nested mark: the place until the scope's end (then the outer one again).
struct M {
    bool on;
    explicit M(Mark m) : on(mine()) {
        if (!on) return;
        const std::uint32_t d = g_stack.depth;
        if (d < kDepth) g_stack.mark[d] = m;
        g_stack.depth = d + 1;
    }
    void to(Mark m) {   // the same level, a new place (a sequence of steps)
        if (!on) return;
        const std::uint32_t d = g_stack.depth;
        if (d && d <= kDepth) g_stack.mark[d - 1] = m;
    }
    ~M() {
        if (on) g_stack.depth = g_stack.depth - 1;
    }
    M(const M&) = delete;
    M& operator=(const M&) = delete;
};

}  // namespace b3rmark
