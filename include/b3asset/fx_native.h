// b3asset/fx_native.h -- the effect programs (popcorn, particles, sparks) in the host's own floats: round to nearest, no
// Ps2FloatEnv switch, no PS2 clamp / far-apart tests. They feed only the renderer (no game state); the picture is equal to the
// eye (a few ulp apart; a sprite exactly on a clip edge may cull the other way).
// B3NATIVE_FX_NEON=<bits> (0: the exact paths): 1 popcorn (a NEON kernel, popcornshade.cpp), 2 particles (the generated VU1
// program on host floats: particleshade.cpp), 4 sparks (sparkshade.cpp); 7 all.
// B3NATIVE_FX_NEON_CHECK=<n>: every n-th call also runs the exact path and compares (structure and ulp per field); the exact
// result is drawn. Totals every 600 checks and at exit.
#ifndef B3ASSET_FX_NATIVE_H
#define B3ASSET_FX_NATIVE_H

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "b3host/ps2float.h"

namespace b3asset {
namespace fxn {

enum : unsigned { kPopcorn = 1u, kParticles = 2u, kSparks = 4u };

inline unsigned mode() {
    static const unsigned v = [] {
        const char* e = std::getenv("B3NATIVE_FX_NEON");
        return e && *e ? unsigned(std::strtoul(e, nullptr, 0)) & 7u : 0u;
    }();
    return v;
}
inline bool on(unsigned part) { return (mode() & part) != 0; }
inline unsigned check_every() {
    static const unsigned v = [] {
        const char* e = std::getenv("B3NATIVE_FX_NEON_CHECK");
        return e && *e ? unsigned(std::strtoul(e, nullptr, 0)) : 0u;
    }();
    return v;
}

// the operations, on float bits (the programs' operands are words), the default environment
struct NativeOps {
    [[gnu::always_inline]] static float f(std::uint32_t b) { float x; std::memcpy(&x, &b, 4); return x; }
    [[gnu::always_inline]] static std::uint32_t u(float x) { std::uint32_t b; std::memcpy(&b, &x, 4); return b; }
    [[gnu::always_inline]] static std::uint32_t add(std::uint32_t a, std::uint32_t b) { return u(f(a) + f(b)); }
    [[gnu::always_inline]] static std::uint32_t sub(std::uint32_t a, std::uint32_t b) { return u(f(a) - f(b)); }
    [[gnu::always_inline]] static std::uint32_t mul(std::uint32_t a, std::uint32_t b) { return u(f(a) * f(b)); }
    // (the product rounded, then the sum: as the VU, not fused; the units are built with -ffp-contract=off)
    [[gnu::always_inline]] static std::uint32_t madd(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return u(f(c) + f(a) * f(b)); }
    [[gnu::always_inline]] static std::uint32_t msub(std::uint32_t c, std::uint32_t a, std::uint32_t b) { return u(f(c) - f(a) * f(b)); }
    [[gnu::always_inline]] static std::uint32_t max(std::uint32_t a, std::uint32_t b) { return b3fp::ref::max(a, b); }   // (integer)
    [[gnu::always_inline]] static std::uint32_t min(std::uint32_t a, std::uint32_t b) { return b3fp::ref::min(a, b); }
    // a zero divisor keeps the PS2's result (signed Fmax: no Inf / NaN into the vertices)
    static std::uint32_t vu_div(std::uint32_t n, std::uint32_t d) {
        if ((d & 0x7F800000u) == 0) return b3fp::ref::vu_div(n, d);
        return u(f(n) / f(d));
    }
    static std::uint32_t vu_sqrt(std::uint32_t x) { return u(std::sqrt(std::fabs(f(x)))); }
    static std::uint32_t vu_rsqrt(std::uint32_t n, std::uint32_t d) {
        if ((d & 0x7F800000u) == 0) return b3fp::ref::vu_rsqrt(n, d);
        return u(f(n) / std::sqrt(std::fabs(f(d))));
    }
    static std::int32_t ftoi(std::uint32_t b, int frac) {   // FTOIn: truncation, saturating
        const float v = f(b) * float(1 << frac);
        if (!(v == v)) return 0;
        if (v >= 2147483648.0f) return 0x7FFFFFFF;
        if (v <= -2147483648.0f) return std::int32_t(0x80000000u);
        return std::int32_t(v);
    }
    static std::uint32_t ftoi4(std::uint32_t b) { return std::uint32_t(ftoi(b, 4)); }
    static std::uint32_t itof(std::uint32_t b, int frac) { return u(float(std::int32_t(b)) / float(1 << frac)); }
};

// the distance in ulp between two float bit patterns (0: equal; signed zeros equal)
inline std::uint64_t ulp(std::uint32_t a, std::uint32_t b) {
    auto key = [](std::uint32_t x) -> std::int64_t {
        const std::int64_t m = std::int64_t(x & 0x7FFFFFFFu);
        return (x & 0x80000000u) ? -m : m;
    };
    const std::int64_t d = key(a) - key(b);
    return std::uint64_t(d < 0 ? -d : d);
}

// a part's check totals (B3NATIVE_FX_NEON_CHECK)
struct Check {
    const char* part;
    const char* fields;   // the names of the value fields, comma separated (at most 4)
    std::atomic<unsigned long long> calls{0}, checked{0}, items{0}, structure{0};
    std::atomic<unsigned long long> maxulp[4] = {};
    std::atomic<unsigned long long> big[4] = {};   // values more than 16 ulp apart
    Check(const char* p, const char* f) : part(p), fields(f) {}
    // true: this call is checked
    bool take() {
        const unsigned n = check_every();
        return n && calls.fetch_add(1, std::memory_order_relaxed) % n == 0;
    }
    void value(int field, std::uint32_t a, std::uint32_t b) {
        const std::uint64_t d = ulp(a, b);
        unsigned long long cur = maxulp[field].load(std::memory_order_relaxed);
        while (d > cur && !maxulp[field].compare_exchange_weak(cur, d, std::memory_order_relaxed)) {
        }
        if (d > 16) big[field].fetch_add(1, std::memory_order_relaxed);
    }
    void done(unsigned long long n_items, bool structure_same) {
        items.fetch_add(n_items, std::memory_order_relaxed);
        if (!structure_same) structure.fetch_add(1, std::memory_order_relaxed);
        if (checked.fetch_add(1, std::memory_order_relaxed) % 600 == 599) totals();
    }
    void totals() const {
        std::fprintf(stderr, "[b3live] WP-3 fx native check %s (B3NATIVE_FX_NEON %u): %llu calls, %llu checked (%llu items), %llu structure differ; "
                             "max ulp (%s) %llu %llu %llu %llu; over 16 ulp %llu %llu %llu %llu\n",
                     part, mode(), calls.load(), checked.load(), items.load(), structure.load(), fields, maxulp[0].load(), maxulp[1].load(),
                     maxulp[2].load(), maxulp[3].load(), big[0].load(), big[1].load(), big[2].load(), big[3].load());
    }
    ~Check() {
        if (checked.load()) totals();
    }
};

}  // namespace fxn
}  // namespace b3asset

#endif
