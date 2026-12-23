// catchup_shared.h -- CATCHUP (tools/native/catchup.h): the state the game view's poll (gameview_native.cpp) shares
// with the catch-up controller. No dependencies, game thread only.
#ifndef B3NATIVE_CATCHUP_SHARED_H
#define B3NATIVE_CATCHUP_SHARED_H

#include <cstdint>

namespace b3native {

struct CatchupShared {
    bool skip = false;          // this frame is a catch-up frame: its polls after the first make no record
    int span = 1;               // the frame's steps in units of the minimum (1..4): its record's stamp span
    int poll_idx = 0;           // polls of this frame so far
    bool hooked = false;        // the controller ran since the last present (state 5): keep skip / span
    // F4 SPAN_PREV (catchup.h, B3NATIVE_REALTIME_SPAN_PREV=1): the next record's stamp span is the units of the frame
    // that produced its state (the frame just simulated), not the next frame's own; 0: unused
    int stamp_span = 0;
    std::uint64_t polls_skipped = 0, records = 0;
};
inline CatchupShared& catchup_shared() {
    static CatchupShared s;
    return s;
}
// gameview_native's poll: true = skip this poll (a later step of a catch-up frame)
inline bool catchup_poll_skip() {
    CatchupShared& c = catchup_shared();
    const int k = c.poll_idx++;
    if (c.skip && k > 0) { ++c.polls_skipped; return true; }
    ++c.records;
    return false;
}
// the span this poll's record carries (1: an ordinary frame)
inline int catchup_span() {
    const CatchupShared& c = catchup_shared();
    if (c.stamp_span > 0) return c.stamp_span;   // F4 SPAN_PREV
    return c.skip ? c.span : 1;
}
// gameview_native's PresentDrawBuffer return (every frame's end, any state): the next poll is a frame's first; a frame
// the controller did not see (left state 5) ends the catch-up
inline void catchup_frame_end() {
    CatchupShared& c = catchup_shared();
    if (!c.hooked) { c.skip = false; c.span = 1; c.stamp_span = 0; }
    c.hooked = false;
    c.poll_idx = 0;
}

}  // namespace b3native

#endif
