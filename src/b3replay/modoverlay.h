// modoverlay.h -- the code mods' 2D over the game (mod kit Phase 2b, docs/modding/DESIGN.md overlays)
#ifndef B3REPLAY_MODOVERLAY_H
#define B3REPLAY_MODOVERLAY_H

#include "b3gfx/b3gfx.h"
#include "b3mod/overlay_record.h"

#include <cstdint>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace b3replay {

class ModOverlay {
public:
    static ModOverlay& instance();
    // Any thread: a mod's texture (straight-alpha RGBA rows), made on the device at its first use; 0 x 0 without
    // pixels: drop it (its mod stopped; the copy kept for a device clear goes, the device's texture is shrunk to 1 x 1)
    void add_texture(std::uint32_t id, std::uint32_t w, std::uint32_t h, const std::uint8_t* rgba);
    // Render thread: the list's draw items for a `w` x `h` window, appended to `out` (one per texture); the number of
    // items drawn
    std::size_t draw_list(b3gfx::Device& dev, int w, int h, const b3mod::OverlayList& list, std::vector<b3gfx::DrawItem>& out);
    // The box the 640 x 448 screen takes in a w x h window (x, y, width, height); for tests
    static void box(int w, int h, float& x, float& y, float& bw, float& bh);

private:
    struct Pending {
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint8_t> rgba;
    };
    std::mutex m_;
    std::map<std::uint32_t, Pending> pending_;
    std::vector<std::uint32_t> dropped_;   // (under m_) ids to drop at the next draw_list
    std::map<std::uint32_t, b3gfx::TextureId> textures_;
    b3gfx::TextureId white_ = b3gfx::kNone;
    b3gfx::ResourceEpoch epoch_;   // a track load clears every id above (Device::resource_epoch)
    std::map<std::uint32_t, Pending> kept_;   // the mods' pictures as given, to upload them again after a clear
    std::vector<std::pair<b3gfx::BufferId, b3gfx::BufferId>> buffers_;   // one pair per draw item of a frame
    // the last frame's runs (one texture's quads each), kept with what they were built from: the same items (field by
    // field, floats by their bits), window size, device, white texture and texture generation build the same runs
    struct Run {
        b3gfx::TextureId tex = b3gfx::kNone;
        std::vector<b3gfx::Vertex> vs;
        std::vector<std::uint32_t> is;
    };
    void build_runs(int w, int h, const b3mod::OverlayList& list);
    std::vector<Run> runs_;
    std::size_t runs_drawn_ = 0;
    bool runs_valid_ = false;
    const b3gfx::Device* runs_dev_ = nullptr;
    int runs_w_ = 0, runs_h_ = 0;
    b3gfx::TextureId runs_white_ = b3gfx::kNone;
    std::uint64_t runs_gen_ = 0;
    std::vector<b3mod::OverlayItem> runs_items_;
    std::uint64_t tex_gen_ = 0;   // bumped whenever textures_ may have changed (a track load, textures given)
};

}  // namespace b3replay

#endif
