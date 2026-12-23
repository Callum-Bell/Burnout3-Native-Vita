// skiphint.h -- the video skip hint of the native window: while a movie the port's skip would end is playing
// (native_play, tools/native/movie_skip.h)
#ifndef B3REPLAY_SKIPHINT_H
#define B3REPLAY_SKIPHINT_H

#include <cstdint>
#include <vector>

#include "b3gfx/b3gfx.h"
#include "prompts.h"   // PromptDevice (nativepad.h NativePad::device: the last one used), the button glyphs

namespace b3replay {

class SkipHint {
public:
    // The hint's draw item in window pixels (`w` x `h`) at `opacity` 0..1 (nothing at 0), appended to `out`.
    void draw_list(b3gfx::Device& dev, int w, int h, float opacity, PromptDevice d, std::vector<b3gfx::DrawItem>& out);
    // The hint's picture for a window `window_h` pixels high: straight RGBA rows, `w` x `h`; for tests and draw_list.
    static void picture(PromptDevice d, int window_h, int& w, int& h, std::vector<std::uint8_t>& rgba);
    // Where draw_list puts a `pw` x `ph` picture in a `w` x `h` window: its top left pixel (the bottom right corner of
    // the window's centred 16:9 part, a margin of 5 % of the height inside it).
    static void place(int w, int h, int pw, int ph, int& x, int& y);

private:
    b3gfx::TextureId tex_ = b3gfx::kNone;
    b3gfx::BufferId vb_ = b3gfx::kNone, ib_ = b3gfx::kNone;
    b3gfx::ResourceEpoch epoch_;   // a track load clears the ids above (Device::resource_epoch)
    int built_h_ = -1, tex_w_ = 0, tex_h_ = 0;
    PromptDevice built_d_ = PromptDevice::kKeyboard;
};

}  // namespace b3replay

#endif
