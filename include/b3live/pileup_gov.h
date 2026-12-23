// b3live/pileup_gov.h -- the Crash Mode pile-up governor's "over budget" state (tools/native/pileup_opts.h
// B3NATIVE_PILEUP_GOV: the crash steps' wall-time EMA above <ms>) for other game-thread code: B3NATIVE_CRASH_SUBSTEP_GOV=1
// (native_hot/crashsub.cpp) takes the 2-step branch only while the governor is not over. Game thread only; false with the
// governor off or outside a crash.
#ifndef B3LIVE_PILEUP_GOV_H
#define B3LIVE_PILEUP_GOV_H

#include <atomic>

namespace b3live {

inline std::atomic<bool>& pileup_gov_over() {
    static std::atomic<bool> v{false};
    return v;
}

}  // namespace b3live

#endif
