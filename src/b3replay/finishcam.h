// finishcam.h -- FINISH CAMERA: when the player crosses the finish line the race view cycles through 12 "set pieces" of
// camera angles round the finish line, 5 s each, instead of the game's one trackside shot (remaster-features).
#ifndef B3REPLAY_FINISHCAM_H
#define B3REPLAY_FINISHCAM_H

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "capture.h"

namespace b3replay {

struct FinishShots {
    static constexpr int kSetPieces = 12;
    static constexpr int kShots = 36;
    static constexpr float kSetPieceSeconds = 5.0f;
    static const std::uint32_t kShotKeys[kShots];         // the VDB.XML keys of the shots' camera offsets
    static const std::uint8_t kSetPieceShots[kSetPieces];  // shots per set piece (sum kShots)
    float offset[kShots][3] = {};   // read from VDB.XML: x across the car, y up, z along its heading (metres)
    int found = 0;                  // how many of kShotKeys the file has (kShots: usable)
    bool ok() const { return found == kShots; }
    // Read the offsets from VDB.XML's bytes (the tuning file's value records, docs/modding/file-formats/vdb.md)
    bool parse(const std::vector<std::uint8_t>& vdb);
    // The shot at `t` seconds into the sequence: the set piece (0-11, round again after the 12th), the shot (0-35) and
    // the seconds into that shot
    static void at(float t, int& set_piece, int& shot, float& into);
};

// One player's finish camera: stepped per tick with the car's frame and the game time since the last tick.
struct FinishView {
    static constexpr float kAim = 0.6f;          // the aim this far above the car's origin / the line (m)
    static constexpr float kFollow = 100.0f;     // the car followed while this near the line (m, level)
    static constexpr float kAimRate = 4.0f;      // the aim eases towards its point at this rate (1/s)
    static constexpr float kZoomFrom = 12.0f;    // the view zooms in past this distance (m) ...
    static constexpr float kMinZoom = 0.3f;      // ... to at most this share of the game's view width
    bool on = false;
    float t = 0;            // seconds since the finish (game time)
    int shot = -1;          // the shot drawn (cuts when it changes)
    float eye[3] = {}, look[3] = {};
    float zoom = 1.0f;      // the view window's share of the game's
    float start[3] = {};    // where the car crossed the line
    float ax[3] = {1, 0, 0}, az[3] = {0, 0, 1};   // across and along its heading then, level
    float roam = 0;         // how far the car is from the line now (m, level)
    // a point-to-point race (the line far from the start): the cars do not come round again, so each shot follows the
    // car instead of watching the line
    bool follow = false;
    void reset() { *this = FinishView{}; }
    // One tick: dt seconds of game time, the car's frame (rows X, Y, Z, position)
    void step(const FinishShots& shots, float dt, const Mat34& car);
    // a race is point-to-point when its finish is this far (level) from where the player's car waited for the start (a
    // circuit's grid is within a few car lengths of its line)
    static constexpr float kPointToPoint = 300.0f;
    // on a point-to-point track the route ends soon after its line (the world modelled beyond it is a few hundred
    // metres at most: the US/P2_V2 shots past ~250 m showed the void)
    static constexpr float kFollowEnd = 200.0f;
};

// The drawn camera `c` (the game's finish shot) from a FinishView's eye, aim and zoom
void finish_camera(Camera& c, const float eye[3], const float look[3], float zoom);

class FinishCam {
public:
    static FinishCam& instance();
    // PC SETTINGS > FINISH CAMERA (0 Game, 1 Set pieces); $B3_FINISH_CAMERA wins
    void set_level(int level);
    int level() const { return level_.load(); }
    // The disc's DATA/VDB.XML (the disc folder or image `game`), once
    void load(const std::string& game);
    void load_vdb(const std::vector<std::uint8_t>& vdb);   // (load's parse; a made-up file)
    bool ready() const { return shots_.ok(); }
    // render thread (LiveFeed::push, every tick in order): Tick::finish_cam
    void on_tick(Tick& t);

private:
    FinishCam() = default;
    std::atomic<int> level_{0};
    bool loaded_ = false;
    FinishShots shots_;
    FinishView view_;
    float prev_now_ = 0;
    bool have_start_ = false;   // the player's car at the countdown (the point-to-point test)
    bool p2p_done_ = false;     // a point-to-point finish handed back to the game's shot (kFollowEnd)
    float start_pos_[3] = {};
    int logged_shot_ = -1;
};

}  // namespace b3replay

#endif
