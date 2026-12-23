// vu0_aot_rt.h -- the runtime of the generated VU0 microprograms (vu0 lane). A generated program is retail's VU0 micro
// code translated pair by pair into C++ (gen/native/vu0/vu0_aot_gen.cpp, committed; `make vu0-aot` regenerates it).
//   - each pair commits what became visible at its cycle first
//   - a conditional branch reading a VI the previous pair wrote sees the value before that write (Vu1's branch_vi);
//   - E bit: the next pair runs, then the launch ends; branches take effect after their delay slot.
#ifndef B3NATIVE_VU0_AOT_RT_H
#define B3NATIVE_VU0_AOT_RT_H

#include "b3host/host.h"
#include "b3host/ps2float.h"
#include "b3host/ps2float_hw.h"

#include <cmath>
#include <cstdint>
#include <cstring>

namespace b3native::vu0aot {

// The settled VU0 state between two launches, which is all that crosses a launch boundary: b3asset::Vu1's architectural
// fields under the same names (VF / VI / ACC / I / Q / P / R, the flags, TPC)
struct Core {
    std::uint32_t vf[32][4] = {{0, 0, 0, 0x3F800000u}};
    std::uint16_t vi[16] = {};
    std::uint32_t acc[4] = {}, I = 0, Q = 0, P = 0, R = 0x3F800000u;
    std::uint32_t mac = 0, status = 0, clip = 0;
    std::uint32_t tpc = 0;
    struct Stats {
        std::uint64_t pairs = 0, cycles = 0, q_read_pending = 0, p_read_pending = 0, branch_vi_backup = 0;
        std::uint64_t flag_reads_prelaunch = 0;
    } stats;
};

// the STATUS flag register is computed only where something can read it.
#ifndef B3_VU0_STATUS
#if B3_VU0_INTERP || (!defined(__vita__) && !B3_DATAFLOW)   // (B3_DATAFLOW, the PC analysis build: no STATUS writes to track)
#define B3_VU0_STATUS 1
#else
#define B3_VU0_STATUS 0
#endif
#endif
// the MAC updates no instruction can see (tools/native/vu0_aot.py dead_pushes: replaced before they are read, none near
// a program end) are left out of the generated code where STATUS is not modelled
#ifndef B3_VU0_DEAD_FLAGS
#define B3_VU0_DEAD_FLAGS (!B3_VU0_STATUS)
#endif

namespace fr = b3fp::vufast;   // hw under Ps2FloatEnv (Vu0Unit sets it), or ref with B3_VU0_FLOAT=ref (ps2float_hw.h)
// vu0_aot.py fold_op: ref's results of an FMAC lane with a VF0 operand. +0 + x: a zero x (exponent 0) gives +0,
// exponent 255 the signed Fmax, else x. +0 - x: a zero x gives +0, else -clamp(x).
[[gnu::always_inline]] inline std::uint32_t fold_addz(std::uint32_t x) {
    const std::uint32_t e = x & 0x7F800000u;
    return e == 0 ? 0u : (e == 0x7F800000u ? (x & 0x80000000u) | 0x7F7FFFFFu : x);
}
[[gnu::always_inline]] inline std::uint32_t fold_negz(std::uint32_t x) {
    const std::uint32_t e = x & 0x7F800000u;
    return e == 0 ? 0u : (e == 0x7F800000u ? (x & 0x80000000u) | 0x7F7FFFFFu : x) ^ 0x80000000u;
}

// the same as src/b3asset/vu1.cpp's (anonymous namespace there); vita1: branch-free (the same bits)
inline std::uint32_t lane_mac(std::uint32_t v, int lane) {
    return ((v >> 31) << (7 - lane)) | (std::uint32_t((v << 1) == 0u) << (3 - lane));
}
inline std::uint32_t mac_to_status(std::uint32_t mac) {
    std::uint32_t s = 0;
    if (mac & 0x000F) s |= 1;
    if (mac & 0x00F0) s |= 2;
    if (mac & 0x0F00) s |= 4;
    if (mac & 0xF000) s |= 8;
    return s;
}
inline std::uint32_t ftoi(std::uint32_t b, int frac) {
    const double v = double(b3fp::flt(fr::clamp(b))) * double(1 << frac);
    if (v >= 2147483647.0) return 0x7FFFFFFFu;
    if (v <= -2147483648.0) return 0x80000000u;
    return std::uint32_t(std::int32_t(std::trunc(v)));
}
inline std::uint32_t itof(std::uint32_t b, int frac) { return fr::chop(double(std::int32_t(b)) / double(1 << frac)); }

// one upper FMAC op over the lanes in M (bit l = lane l), as the generator emits it for two or more lanes: K = 0 add, 1
// sub, 2 madd, 3 msub, 6 mul (vu0_aot.py's kinds); a and acc per lane
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
template <int K, int BS>
[[gnu::noinline, gnu::cold]] void fmac4_fix(std::uint32_t* u, const std::uint32_t* acc, const std::uint32_t* a, const std::uint32_t* b,
                                           unsigned bad) {
    namespace hw = b3fp::hw;
    for (unsigned l = 0; l < 4; ++l) {
        if (!(bad & (1u << l))) continue;
        const std::uint32_t x = a[l], y = b[l * BS];
        const std::uint32_t ex = hw::exp_field(x), ey = hw::exp_field(y);
        if constexpr (K == 0) u[l] = hw::zeros_ok(ex, ey) ? u[l] : hw::add_slow(x, y);
        else if constexpr (K == 1) u[l] = hw::zeros_ok(ex, ey) ? u[l] : hw::sub_slow(x, y);
        else if constexpr (K == 6) u[l] = hw::mul_slow(x, y);
        else {
            const std::uint32_t z = acc[l];
            if (!hw::zeros_ok(hw::exp_field(z), ex, ey)) u[l] = K == 2 ? hw::madd_slow(z, x, y) : hw::msub_slow(z, x, y);
        }
    }
}
#endif
template <int K, unsigned M, int BS>
[[gnu::always_inline]] inline void fmac4(std::uint32_t* u, const std::uint32_t* acc, const std::uint32_t* a, const std::uint32_t* b) {
    static_assert(K == 0 || K == 1 || K == 2 || K == 3 || K == 6);
#if defined(B3HOST_HAVE_PS2_FLOAT_ENV)
    if (fr::kHw) {
        namespace hw = b3fp::hw;
        float r[4];
        unsigned bad = 0;
        _Pragma("GCC unroll 4")
        for (unsigned l = 0; l < 4; ++l) {
            if (!(M & (1u << l))) continue;
            const std::uint32_t x = a[l], y = b[l * BS];
            const std::uint32_t ex = hw::exp_field(x), ey = hw::exp_field(y);
            unsigned ok;   // hw::add_near / no255 / fma_near, as one expression without branches
            if constexpr (K == 0 || K == 1) {
                r[l] = K == 0 ? b3fp::flt(x) + b3fp::flt(y) : b3fp::flt(x) - b3fp::flt(y);
                ok = unsigned(((ex + 1u) | (ey + 1u)) < 256u) & unsigned(ex - ey + 28u <= 56u);
            } else if constexpr (K == 6) {
                r[l] = b3fp::flt(x) * b3fp::flt(y);
                ok = unsigned(((ex + 1u) | (ey + 1u)) < 256u);
            } else {
                const std::uint32_t z = acc[l];
                r[l] = K == 2 ? b3fp::flt(z) + b3fp::flt(x) * b3fp::flt(y) : b3fp::flt(z) - b3fp::flt(x) * b3fp::flt(y);
                const std::uint32_t ez = hw::exp_field(z), s = ex + ey;
                ok = unsigned(((ez + 1u) | (ex + 1u) | (ey + 1u)) < 256u) & unsigned(s - 128u <= 252u) & unsigned(ez + 154u - s <= 55u);
            }
            bad |= (ok ^ 1u) << l;
        }
        _Pragma("GCC unroll 4")
        for (unsigned l = 0; l < 4; ++l)
            if (M & (1u << l)) u[l] = b3fp::bits(r[l]);
        if (bad) [[unlikely]] fmac4_fix<K, BS>(u, acc, a, b, bad);
        return;
    }
#endif
    _Pragma("GCC unroll 4")
    for (unsigned l = 0; l < 4; ++l) {
        if (!(M & (1u << l))) continue;
        const std::uint32_t x = a[l], y = b[l * BS];
        if constexpr (K == 0) u[l] = fr::add(x, y);
        else if constexpr (K == 1) u[l] = fr::sub(x, y);
        else if constexpr (K == 6) u[l] = fr::mul(x, y);
        else if constexpr (K == 2) u[l] = fr::madd(acc[l], x, y);
        else u[l] = fr::msub(acc[l], x, y);
    }
}

// the diagnostic counters (flag updates made visible, for Core::Stats::flag_reads_prelaunch) only where the statistics
// are read (dev builds); the Vita build skips the counting
#ifndef B3_VU0_STATS
#define B3_VU0_STATS B3_VU0_STATUS
#endif

struct Rt {
    Core& c;
    std::uint32_t* mem;   // VU0 data memory, 256 qwords
    // the per-launch cycle counters are 32-bit (a launch stops at kMaxPairs = 2^18 pairs; 64-bit arithmetic costs two
    // or more instructions an operation on a 32-bit host, and these run every pair)
    std::uint32_t now = 0;
    std::uint32_t flag_commits = 0;
    // the pending flag updates, one word a slot: 0 = none, else kPend | MAC (MAC uses 16 bits); STATUS beside them
    // where it is computed. One load and one test a pair when nothing is due.
    static constexpr std::uint32_t kPend = 0x80000000u;
    std::uint32_t flm[4] = {};
    std::uint32_t fst[4] = {};
    struct Clip { bool v; std::uint32_t bits; } cl[4] = {};
    // Q / P / CLIP pending: adjacent bytes, read as one word by commit() (one test a pair when none is pending, the
    // usual case: retail's programs never set P or CLIP). The generated code sets qp / pp itself; clp is push_clip's.
    alignas(4) bool qp = false;
    bool pp = false, clp = false, pad_ = false;
    std::uint32_t qr = 0, pr = 0;
    std::uint32_t qn = 0, qs = 0, pn = 0;
    // the last 8 VI writes, a ring (vh[k & 7], k < nvh), for branch_vi
    struct ViWrite { std::uint32_t cycle; std::uint8_t reg; std::uint16_t before; bool eligible; } vh[8] = {};
    unsigned nvh = 0;

    Rt(Core& core, std::uint32_t* data) : c(core), mem(data) {}

    std::uint32_t* qw(std::uint32_t a) { return mem + (a & 255u) * 4; }
    void commit_q() {
        c.Q = qn;
        if constexpr (B3_VU0_STATUS) c.status = (c.status & ~0x30u) | qs | (qs << 6);
        qp = false;
    }
    void commit_flag(unsigned k) {
        const std::uint32_t f = flm[k];
        if (f) {
            c.mac = f & 0xFFFFu;
            if constexpr (B3_VU0_STATUS) c.status = (c.status & ~0xFu) | fst[k] | (fst[k] << 6);
            flm[k] = 0;
            if constexpr (B3_VU0_STATS) ++flag_commits;
        }
    }
    [[gnu::noinline]] void commit_other() {
        Clip& k = cl[now & 3];
        if (k.v) {
            c.clip = ((c.clip << 6) | k.bits) & 0xFFFFFFu;
            k.v = false;
            clp = cl[0].v || cl[1].v || cl[2].v || cl[3].v;
        }
        if (qp && qr <= now) commit_q();
        if (pp && pr <= now) { c.P = pn; pp = false; }
    }
    void commit() {
        commit_flag(now & 3);
        std::uint32_t pend;
        std::memcpy(&pend, &qp, sizeof pend);   // qp, pp, clp, pad_
        if (pend) [[unlikely]] commit_other();
    }
    // vu0_aot.py commit_needs: the pending half alone (no flag push can be due at this pair)
    void commit_pending() {
        std::uint32_t pend;
        std::memcpy(&pend, &qp, sizeof pend);
        if (pend) [[unlikely]] commit_other();
    }
    void push_flags(std::uint32_t m) {
        flm[now & 3] = kPend | m;
        if constexpr (B3_VU0_STATUS) fst[now & 3] = mac_to_status(m);
    }
    void push_clip(std::uint32_t bits) { cl[now & 3] = {true, bits}; clp = true; }
    void clear_clip() { for (Clip& k : cl) k.v = false; clp = false; }
    // the end of the launch: Vu1::settle's commit(~0): flags in order, then CLIP in order, then Q, then P
    void finish() {
        for (unsigned k = 0; k < 4; ++k) commit_flag((now + k) & 3);
        for (unsigned k = 0; k < 4; ++k) {
            Clip& q = cl[(now + k) & 3];
            if (q.v) { c.clip = ((c.clip << 6) | q.bits) & 0xFFFFFFu; q.v = false; }
        }
        clp = false;
        if (qp) commit_q();
        if (pp) { c.P = pn; pp = false; }
        c.stats.pairs += now;
        c.stats.cycles += now;
    }
    void write_vi(int r, std::uint16_t v, bool eligible) {
        r &= 15;
        if (r == 0) return;
        vh[nvh++ & 7u] = {now, std::uint8_t(r), c.vi[r], eligible};
        c.vi[r] = v;
    }
    std::uint16_t branch_vi(int r, bool in_delay) {
        r &= 15;
        std::uint16_t v = c.vi[r];
        if (r == 0 || in_delay || nvh == 0) return v;
        const ViWrite& n = vh[(nvh - 1) & 7u];
        if (n.cycle + 1 != now || n.reg != r || !n.eligible) return v;
        const unsigned oldest = nvh > 8 ? nvh - 8 : 0;
        for (unsigned k = nvh; k-- > oldest;) {
            const ViWrite& w = vh[k & 7u];
            if (now - w.cycle > 4) break;
            if (w.reg == r) {
                if (!w.eligible) break;
                v = w.before;
            }
        }
        if (v != c.vi[r]) ++c.stats.branch_vi_backup;
        return v;
    }
    void flag_read(std::uint64_t base) {
        if constexpr (B3_VU0_STATS) { if (flag_commits == base) ++c.stats.flag_reads_prelaunch; }
        else (void)base;
    }
    std::uint32_t qread() { if (qp) ++c.stats.q_read_pending; return c.Q; }
};

// One generated image: its loaded pair range, the SHA-256 of those pairs' words (lower then upper word per pair,
// little-endian; tools/native/vu0_aot_images.sha256), which Vu0Unit matches the micro memory against, and its program.
struct Image {
    const char* name;
    std::uint32_t pairs;                 // pairs 0 .. pairs-1
    const char* sha256;                  // 64 lower-case hex digits
    bool (*run)(Core& c, std::uint32_t* data, std::uint32_t entry);   // false: entry outside the image
};
const Image* images(unsigned* n);   // gen/native/vu0/vu0_aot_gen.cpp

}  // namespace b3native::vu0aot

#endif
