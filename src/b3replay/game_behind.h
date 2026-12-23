// game_behind.h -- slowcpu (issue #15): the game behind real time (native_play's pacer, tools/native/fast_load.h
// BehindWatch, through b3r_game_behind in src/b3replay/inproc.cpp), and the frame limit the renderer holds to
// meanwhile.
#ifndef B3REPLAY_GAME_BEHIND_H
#define B3REPLAY_GAME_BEHIND_H

#include <atomic>

namespace b3replay {

inline std::atomic<bool>& game_behind() {
    static std::atomic<bool> v{false};
    return v;
}

constexpr double kBehindFps = 60.0;   // the game's own rate (59.94 VBlanks a second), as FRAME RATE LIMIT's 60

// The frame limit in effect: `max_fps` the player's (0: none), `behind` the game's state
inline double behind_limit(double max_fps, bool behind) {
#if defined(__vita__)
    (void)behind;
    return max_fps;   // the Vita's renderer is paced by its present modes; no hold while the game is behind
#endif
    if (!behind) return max_fps;
    return max_fps > 0 && max_fps < kBehindFps ? max_fps : kBehindFps;
}

}  // namespace b3replay

#endif
