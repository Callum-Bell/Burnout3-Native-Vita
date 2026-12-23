// What the game shows, for the sound's output queue (src/native/audio_device.cpp): the sound goes late (faded out and in)
// mostly over the race's pause menu / settings page (a race view behind them keeps the race's queue) and during the player's
// crash (game speed below 1). The game thread notes both here (native_play.cpp: the pause page's Update; takedown_log.h: the
// player's crash flag, read only); the audio device reads them at each push. Header only; the game reads nothing back.
#ifndef B3LIVE_AUDIO_SCENE_H
#define B3LIVE_AUDIO_SCENE_H

#include <atomic>

namespace b3live {
namespace audio_scene {

// the race's pause menu is up (its PC SETTINGS page included: the pause page stays up under it)
inline std::atomic<bool>& paused() {
    static std::atomic<bool> s{false};
    return s;
}

// the player's crash is on (takedown_log.h's crash flag: from its first stage update with the flag to the flag's end)
inline std::atomic<bool>& crash() {
    static std::atomic<bool> s{false};
    return s;
}

}  // namespace audio_scene
}  // namespace b3live

#endif
