// b3host/fenv.h -- host FP environment for native game code: the EE's rounding for plain C float arithmetic.
// Game code outside GtMath uses ordinary C float operators. On the EE those are COP1 instructions that round toward zero
// and treat denormals as zero [C EE Core User's Manual v6.0 8.1 p161, 8.7 p164]. Running native code under MXCSR RZ + FTZ +
// DAZ gets the host close to that:
//   - add/sub/mul: IEEE round-toward-zero of the exact result: equal to the PS2 float model except for its double staging
//     (D3) and its clamping of exponent-255 inputs (D1);
//   - div/sqrt: RZ, where the float model rounds to nearest (D4);
//   - x/0 still gives Inf and 0/0 NaN (the EE gives +-Fmax); such sites need b3fp::div. Compile game code with
//     -ffp-contract=off: the EE has no fused multiply-add.
// Use: `b3host::Ps2FloatEnv env;` at the entry of a native override.
// AArch64: FPCR RMode = 0b11 (round toward zero) + FZ. With FPCR.AH = 0 FZ flushes denormal inputs and outputs, i.e. x86's
// FTZ + DAZ [L Arm ARM DDI0487]. Arm tests tininess before rounding, x86 after; under round-toward-zero the two agree.
// Checked by tests/test_fenv.cpp against b3fp::ref.
#ifndef B3HOST_FENV_H
#define B3HOST_FENV_H

#if defined(__SSE__) || defined(_M_X64)
#include <xmmintrin.h>
#define B3HOST_HAVE_PS2_FLOAT_ENV 1

namespace b3host {

class Ps2FloatEnv {
public:
    static constexpr unsigned kRoundTowardZero = 0x6000;   // MXCSR RC = 11
    static constexpr unsigned kFlushToZero = 0x8000;       // FTZ
    static constexpr unsigned kDenormalsAreZero = 0x0040;  // DAZ
    // compiler barriers on both sides of the MXCSR write (with -frounding-math on the units that compute under it:
    // the float operations then cannot be scheduled across it either)
    Ps2FloatEnv() : saved_(_mm_getcsr()) {
        __asm__ __volatile__("" ::: "memory");
        _mm_setcsr((saved_ & ~0x6000u) | kRoundTowardZero | kFlushToZero | kDenormalsAreZero);
        __asm__ __volatile__("" ::: "memory");
    }
    ~Ps2FloatEnv() {
        __asm__ __volatile__("" ::: "memory");
        _mm_setcsr(saved_);
        __asm__ __volatile__("" ::: "memory");
    }
    Ps2FloatEnv(const Ps2FloatEnv&) = delete;
    Ps2FloatEnv& operator=(const Ps2FloatEnv&) = delete;
private:
    unsigned saved_;
};
// the host's default environment (round to nearest, no FTZ / DAZ) inside a Ps2FloatEnv scope -- for the few reference
// operations whose double staging assumes it (b3fp::hw::vu_div / vu_sqrt, ps2float_hw.h)
class DefaultFloatEnv {
public:
    DefaultFloatEnv() : saved_(_mm_getcsr()) {
        __asm__ __volatile__("" ::: "memory");
        _mm_setcsr(saved_ & ~(0x6000u | 0x8000u | 0x0040u));
        __asm__ __volatile__("" ::: "memory");
    }
    ~DefaultFloatEnv() {
        __asm__ __volatile__("" ::: "memory");
        _mm_setcsr(saved_);
        __asm__ __volatile__("" ::: "memory");
    }
    DefaultFloatEnv(const DefaultFloatEnv&) = delete;
    DefaultFloatEnv& operator=(const DefaultFloatEnv&) = delete;
private:
    unsigned saved_;
};
// the PS2 environment for the rest of the calling thread (RC = RZ, FTZ, DAZ: the ARM FPSCR's RZ + FZ): native mode's
// game threads (B3NM_FLOATS, b3host/ps2float.h). Same names as the vita-rz branch's B3_FP_THREAD_RZ.
inline void enter_ps2_float_env_for_thread() { _mm_setcsr((_mm_getcsr() & ~0x6000u) | 0x6000u | 0x8000u | 0x0040u); }
inline bool in_ps2_float_env() {
    const unsigned v = _mm_getcsr();
    return (v & 0x6000u) == 0x6000u && (v & 0x8000u) != 0;
}
// the calling thread's cumulative exception flags, read and cleared: bit 0 invalid operation (a NaN made), bit 1
// division by zero, bit 2 overflow (native mode's float watchdog, platform_threads.cpp)
inline unsigned take_float_exception_flags() {
    const unsigned v = _mm_getcsr();   // IE bit 0, ZE bit 2, OE bit 3
    _mm_setcsr(v & ~0x3Fu);
    return (v & 1u) | ((v >> 1) & 2u) | ((v >> 1) & 4u);
}

}  // namespace b3host
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
#include <cstdint>
#define B3HOST_HAVE_PS2_FLOAT_ENV 1

namespace b3host {

class Ps2FloatEnv {
public:
    static constexpr std::uint64_t kRModeMask = std::uint64_t{3} << 22;
    static constexpr std::uint64_t kRoundTowardZero = std::uint64_t{3} << 22;   // FPCR RMode = 11 (RZ)
    static constexpr std::uint64_t kFlushToZero = std::uint64_t{1} << 24;      // FPCR FZ (inputs and outputs, AH = 0)
    static std::uint64_t read() { std::uint64_t v; __asm__ __volatile__("mrs %0, fpcr" : "=r"(v) : : "memory"); return v; }
    static void write(std::uint64_t v) { __asm__ __volatile__("msr fpcr, %0" : : "r"(v) : "memory"); }
    Ps2FloatEnv() : saved_(read()) { write((saved_ & ~kRModeMask) | kRoundTowardZero | kFlushToZero); }
    ~Ps2FloatEnv() { write(saved_); }
    Ps2FloatEnv(const Ps2FloatEnv&) = delete;
    Ps2FloatEnv& operator=(const Ps2FloatEnv&) = delete;
private:
    std::uint64_t saved_;
};
// see the x86 DefaultFloatEnv: FPCR RMode = 00 (nearest), FZ = 0
class DefaultFloatEnv {
public:
    DefaultFloatEnv() : saved_(Ps2FloatEnv::read()) { Ps2FloatEnv::write(saved_ & ~(Ps2FloatEnv::kRModeMask | Ps2FloatEnv::kFlushToZero)); }
    ~DefaultFloatEnv() { Ps2FloatEnv::write(saved_); }
    DefaultFloatEnv(const DefaultFloatEnv&) = delete;
    DefaultFloatEnv& operator=(const DefaultFloatEnv&) = delete;
private:
    std::uint64_t saved_;
};
// see the x86 enter_ps2_float_env_for_thread: FPCR RMode = RZ, FZ
inline void enter_ps2_float_env_for_thread() {
    Ps2FloatEnv::write((Ps2FloatEnv::read() & ~Ps2FloatEnv::kRModeMask) | Ps2FloatEnv::kRoundTowardZero | Ps2FloatEnv::kFlushToZero);
}
inline bool in_ps2_float_env() {
    const std::uint64_t v = Ps2FloatEnv::read();
    return (v & Ps2FloatEnv::kRModeMask) == Ps2FloatEnv::kRoundTowardZero && (v & Ps2FloatEnv::kFlushToZero) != 0;
}
inline unsigned take_float_exception_flags() {   // FPSR: IOC bit 0, DZC bit 1, OFC bit 2
    std::uint64_t v;
    __asm__ __volatile__("mrs %0, fpsr" : "=r"(v) : : "memory");
    __asm__ __volatile__("msr fpsr, %0" : : "r"(v & ~std::uint64_t{0x9F}) : "memory");
    return static_cast<unsigned>(v & 7u);
}

}  // namespace b3host
#elif defined(__arm__) && defined(__ARM_FP) && (defined(__GNUC__) || defined(__clang__))
// 32-bit ARM (the PS Vita's Cortex-A9, VFPv3): FPSCR has AArch64 FPCR's RMode (bits 23:22) and FZ (bit 24). Scalar
// VFP honours them; NEON (Advanced SIMD) always flushes and rounds to nearest, and GCC never vectorises float code
// onto NEON without -funsafe-math-optimizations, so the generated code's scalar float ops follow FPSCR.
#include <cstdint>
#define B3HOST_HAVE_PS2_FLOAT_ENV 1

namespace b3host {

class Ps2FloatEnv {
public:
    static constexpr std::uint32_t kRModeMask = std::uint32_t{3} << 22;
    static constexpr std::uint32_t kRoundTowardZero = std::uint32_t{3} << 22;   // FPSCR RMode = 11 (RZ)
    static constexpr std::uint32_t kFlushToZero = std::uint32_t{1} << 24;       // FPSCR FZ
    static std::uint32_t read() { std::uint32_t v; __asm__ __volatile__("vmrs %0, fpscr" : "=r"(v) : : "memory"); return v; }
    static void write(std::uint32_t v) { __asm__ __volatile__("vmsr fpscr, %0" : : "r"(v) : "memory"); }
    Ps2FloatEnv() : saved_(read()) { write((saved_ & ~kRModeMask) | kRoundTowardZero | kFlushToZero); }
    ~Ps2FloatEnv() { write(saved_); }
    Ps2FloatEnv(const Ps2FloatEnv&) = delete;
    Ps2FloatEnv& operator=(const Ps2FloatEnv&) = delete;
private:
    std::uint32_t saved_;
};
class DefaultFloatEnv {
public:
    DefaultFloatEnv() : saved_(Ps2FloatEnv::read()) { Ps2FloatEnv::write(saved_ & ~(Ps2FloatEnv::kRModeMask | Ps2FloatEnv::kFlushToZero)); }
    ~DefaultFloatEnv() { Ps2FloatEnv::write(saved_); }
    DefaultFloatEnv(const DefaultFloatEnv&) = delete;
    DefaultFloatEnv& operator=(const DefaultFloatEnv&) = delete;
private:
    std::uint32_t saved_;
};
// see the x86 enter_ps2_float_env_for_thread: FPSCR RMode = RZ (bits 23:22), FZ (bit 24), DN (bit 25) left as it is
// (0x01C00000 over the default); in_ps2_float_env: native mode's per-tick check that nothing reset it
inline void enter_ps2_float_env_for_thread() {
    Ps2FloatEnv::write((Ps2FloatEnv::read() & ~Ps2FloatEnv::kRModeMask) | Ps2FloatEnv::kRoundTowardZero | Ps2FloatEnv::kFlushToZero);
}
inline bool in_ps2_float_env() {
    const std::uint32_t v = Ps2FloatEnv::read();
    return (v & Ps2FloatEnv::kRModeMask) == Ps2FloatEnv::kRoundTowardZero && (v & Ps2FloatEnv::kFlushToZero) != 0;
}
inline unsigned take_float_exception_flags() {   // FPSCR: IOC bit 0, DZC bit 1, OFC bit 2 (UFC 3, IXC 4, IDC 7)
    const std::uint32_t v = Ps2FloatEnv::read();
    Ps2FloatEnv::write(v & ~0x9Fu);
    return v & 7u;
}

}  // namespace b3host
#endif

#endif
