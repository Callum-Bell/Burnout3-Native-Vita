// ram-hash: native_play's guest RAM hashes (replay_ram_hash: B3VITA_RAM_HASH / the replay checkpoints;
// B3NATIVE_RAM_HASH: one per MB) read in place.
#ifndef B3NATIVE_RAM_HASH_H
#define B3NATIVE_RAM_HASH_H

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace b3ramhash {

using Ranges = std::vector<std::pair<std::uint32_t, std::uint32_t>>;   // [lo, hi) guest addresses
inline constexpr std::uint32_t kMB = 0x100000u;
inline constexpr std::uint64_t kBasis = 0xCBF29CE484222325ull, kPrime = 0x100000001B3ull;

// h continued over the kMB bytes at p (guest address `base`), `ignore`'s bytes as zero
inline std::uint64_t fnv_mb(std::uint64_t h, const std::uint8_t* p, std::uint32_t base, const Ranges& ignore) {
    // the ranges inside this MB as offsets, sorted and merged (zeroing is their union)
    std::pair<std::uint32_t, std::uint32_t> iv[16];
    std::size_t n = 0;
    bool many = false;
    for (const auto& [ilo, ihi] : ignore) {
        const std::uint32_t lo = std::max(ilo, base), hi = std::min<std::uint32_t>(ihi, base + kMB);
        if (lo >= hi) continue;
        if (n == 16) { many = true; break; }
        iv[n++] = {lo - base, hi - base};
    }
    if (many) {   // (never in practice) each byte against every range
        for (std::uint32_t k = 0; k < kMB; k += 8) {
            std::uint8_t b[8];
            std::memcpy(b, p + k, 8);
            for (std::uint32_t j = 0; j < 8; ++j)
                for (const auto& [ilo, ihi] : ignore)
                    if (base + k + j >= ilo && base + k + j < ihi) b[j] = 0;
            std::uint64_t w;
            std::memcpy(&w, b, 8);
            h = (h ^ w) * kPrime;
        }
        return h;
    }
    std::sort(iv, iv + n);
    std::size_t m = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (m && iv[i].first <= iv[m - 1].second) iv[m - 1].second = std::max(iv[m - 1].second, iv[i].second);
        else iv[m++] = iv[i];
    }
    auto clean = [&](std::uint32_t a, std::uint32_t b) {
        for (std::uint32_t k = a; k < b; k += 8) {
            std::uint64_t w;
            std::memcpy(&w, p + k, 8);
            h = (h ^ w) * kPrime;
        }
    };
    std::uint32_t pos = 0;   // the words below pos are hashed
    for (std::size_t i = 0; i < m; ++i) {
        std::uint32_t ws = iv[i].first & ~7u;
        const std::uint32_t we = (iv[i].second + 7u) & ~7u;
        if (ws < pos) ws = pos;   // its first word shared with the previous range's last one: hashed with that one
        clean(pos, ws);
        for (std::uint32_t k = ws; k < we; k += 8) {
            if (k >= iv[i].first && k + 8 <= iv[i].second) {
                h *= kPrime;   // (h ^ 0) * prime
                continue;
            }
            std::uint8_t b[8];
            std::memcpy(b, p + k, 8);
            for (std::uint32_t j = 0; j < 8; ++j)
                for (std::size_t r = 0; r < m; ++r)
                    if (k + j >= iv[r].first && k + j < iv[r].second) b[j] = 0;
            std::uint64_t w;
            std::memcpy(&w, b, 8);
            h = (h ^ w) * kPrime;
        }
        if (we > pos) pos = we;
    }
    clean(pos, kMB);
    return h;
}

// the computation fnv_mb replaces: copy, zero the ranges' bytes, hash the copy
inline std::uint64_t fnv_mb_copy(std::uint64_t h, const std::uint8_t* p, std::uint32_t base, const Ranges& ignore) {
    static std::vector<std::uint8_t> buf(kMB);
    std::memcpy(buf.data(), p, kMB);
    for (const auto& [ilo, ihi] : ignore)
        for (std::uint32_t a = std::max(ilo, base); a < std::min<std::uint32_t>(ihi, base + kMB); ++a) buf[a - base] = 0;
    for (std::size_t k = 0; k < buf.size(); k += 8) {
        std::uint64_t w;
        std::memcpy(&w, buf.data() + k, 8);
        h = (h ^ w) * kPrime;
    }
    return h;
}

}  // namespace b3ramhash

#endif
