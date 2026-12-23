// records_guard.h -- a race that keeps no game records (raceopts' races with their options, elim1's Single Event
// Eliminator, heavyseries' heavyweight races, gameopts' mirrored / Crashbreaker races)
#ifndef B3NATIVE_RECORDS_GUARD_H
#define B3NATIVE_RECORDS_GUARD_H

#include "b3host/call.h"
#include "b3host/host.h"

#include <cstdint>

namespace b3native {

constexpr b3host::gaddr kRecordsUpdate = 0x003D1090u;                          // CB3Records::Update(kinds, flag)
constexpr b3host::gaddr kRecordsLastType = 0x004E2EE0u, kRecordsLastTrack = 0x004E2EE8u, kRecordsLastCrash = 0x004E2EF0u;
constexpr b3host::gaddr kRecordsCurrentStage = 0x0051BA88u;                    // the current stage record's pointer

// Calls `next` (the layer below on 0x3D1090) with no record kinds; returns the kinds the game asked for
inline std::uint64_t records_without_kinds(void (*next)(const b3host::CallArgs&, b3host::CallResult&),
                                           const b3host::CallArgs& a, b3host::CallResult& r) {
    const std::uint64_t kinds = a.gpr[1].w[0] | (std::uint64_t(a.gpr[1].w[1]) << 32);
    if (kinds == 0) {   // none asked for: the game's own call, untouched
        next(a, r);
        return 0;
    }
    b3host::CallArgs b = a;
    b.gpr[1] = u_long128{};
    next(b, r);
    const b3host::gaddr stage = b3host::load<std::uint32_t>(kRecordsCurrentStage) & 0x01FFFFFFu;
    if (kinds & 0x30u) {   // a crash junction's
        b3host::store<std::uint32_t>(kRecordsLastType, (kinds & 0x10u) ? 1u : 2u);
        if (stage) b3host::store<std::uint64_t>(kRecordsLastCrash, b3host::load<std::uint64_t>(stage + 0x68u));
        return kinds;
    }
    b3host::store<std::uint32_t>(kRecordsLastType, 0);
    if (stage) b3host::store<std::uint64_t>(kRecordsLastTrack, b3host::load<std::uint64_t>(stage));
    return kinds;
}

}  // namespace b3native

#endif
