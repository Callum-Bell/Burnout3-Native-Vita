// src/native/ram_hash_ignore.h -- RACE-PACK P3: ranges of guest RAM that the B3VITA_RAM_HASH lines
// (tools/native/native_play.cpp replay_ram_hash(masked = true), and the B3VITA_RAM_HASH_BLOCKS lines) hash as zero
#pragma once

#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace b3native {

struct RamHashIgnore {
    std::mutex m;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
    unsigned version = 0;   // + 1 at each new range (readers keep a merged copy and rebuild it when this moves)
};

inline RamHashIgnore& ram_hash_ignore() {
    static RamHashIgnore r;
    return r;
}

inline void ram_hash_ignore_add(std::uint32_t lo, std::uint32_t hi) {
    if (hi <= lo) return;
    RamHashIgnore& r = ram_hash_ignore();
    const std::lock_guard<std::mutex> lock(r.m);
    for (const auto& x : r.ranges)
        if (x.first == lo && x.second == hi) return;
    r.ranges.emplace_back(lo, hi);
    ++r.version;
}

// The runtime ranges and their version, copied under the lock.
inline unsigned ram_hash_ignore_snapshot(std::vector<std::pair<std::uint32_t, std::uint32_t>>& out) {
    RamHashIgnore& r = ram_hash_ignore();
    const std::lock_guard<std::mutex> lock(r.m);
    out = r.ranges;
    return r.version;
}

inline unsigned ram_hash_ignore_version() {
    RamHashIgnore& r = ram_hash_ignore();
    const std::lock_guard<std::mutex> lock(r.m);
    return r.version;
}

}  // namespace b3native
