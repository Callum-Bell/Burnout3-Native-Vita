// b3gfx_dynbuf.h -- which memory a dynamic buffer's update goes to (B3VITA_GXM_DYNBUF), plain C++ tested on the PC
// (vita/tools/dynbuf_test.cpp). A buffer has `n` copies (1: its own memory alone; 2 / 3: more of the same size from the
// device's pool), each remembering the frame it was last written for. An update for frame `tag` rewrites the current copy
// when it was written for this same frame (the last bytes win) or never; else it moves to the next copy, which may be
// written only once the frame that last drew from it (`wait_for`, always already submitted) is done on the GPU: the caller
// waits for the device's frame fence (g_frame_shown), bounded. n = 1 is the plain fence. Nothing the GPU reads is ever
// written while a frame that reads it may still be on the GPU (after the wait).
#ifndef B3GFX_DYNBUF_H
#define B3GFX_DYNBUF_H

#include <cstdint>

namespace b3gfx {

struct DynCopies {
    static constexpr int kMax = 3;
    int n = 1;                       // copies in use
    int cur = 0;                     // the copy the buffer's memory is now
    std::uint64_t tag[kMax] = {};    // the frame each copy was last written for (0: never)
    std::uint64_t until[kMax] = {};  // the last frame that may read each copy (set when the buffer moves off it; 0: none)
    // the copy for an update for frame `tag_now` (frames count up from 1); `wait_for`: the frame that must be done on the
    // GPU before the copy is written (0: none). A copy stays the buffer's memory for every frame recorded until the next
    // update moves off it, so it may be read by frames tag .. tag_now - 1: that is its `until` when it is left.
    int pick(std::uint64_t tag_now, std::uint64_t& wait_for) {
        wait_for = 0;
        if (tag[cur] == 0 || tag[cur] == tag_now) {   // never written, or this frame's own bytes again
            tag[cur] = tag_now;
            return cur;
        }
        until[cur] = tag_now - 1;   // (the frames recorded since: tag[cur] .. tag_now - 1)
        const int m = n < 1 ? 1 : n > kMax ? kMax : n;
        const int nx = (cur + 1) % m;
        wait_for = until[nx] < tag_now ? until[nx] : 0;   // (an older frame's: submitted already)
        cur = nx;
        tag[cur] = tag_now;
        until[cur] = 0;
        return cur;
    }
};

}  // namespace b3gfx

#endif
