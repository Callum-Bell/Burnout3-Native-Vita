// b3host/native_backend.h -- the native backend (docs/standalone.md §8): b3host on its own.
// - Guest memory is an arena: 32 MB main RAM at guest physical 0 and the 16 KB scratchpad at 0x70000000, published as
//   b3host windows. Each sits in the middle of a reserved no-access region (GuardedRegion: up to 4 GB either side of RAM,
//   64 KB around the scratchpad), so host code running past a window faults at once into the crash report.
// - The retail ELF is read at run time from the user's install (load_elf) as data only: its PT_LOAD bytes are copied to
//   their addresses, the rest of memsz zeroed. Nothing in it is executed.
// - A guest call dispatch cannot resolve to an enabled NativeOverride reaches NativeBackend::call, which throws
//   MissingNative (unless `fallback` is set); an access outside the windows throws NativeFault. No interpreter: the first
//   missing function ends the run with a report (address, decomp name, arguments, the native call chain).
// - The native call chain: table entries are wrapped by traced_entry<addr, entry>, which pushes each native function's
//   guest address. Direct C++ links between generated units are not on the chain.
// Tags: [C] confirmed from a cited source, [L] likely, [G] guess.
#ifndef B3HOST_NATIVE_BACKEND_H
#define B3HOST_NATIVE_BACKEND_H

#include "b3host/dataflow.h"   // B3_DATAFLOW (off: nothing)
#include "b3host/host.h"
#include "b3host/watch.h"

#include <cstdint>
#include <functional>
#include <string>
#include <new>
#include <vector>

namespace b3host {

// a guest window as pointer + size (data, size, [], begin / end). Not std::span: generated units define macros named
// first / last before they include this header, which <span> cannot survive.
struct GuestBytes {
    std::uint8_t* ptr;
    std::size_t len;
    std::uint8_t* data() const { return ptr; }
    std::size_t size() const { return len; }
    std::uint8_t& operator[](std::size_t k) const { return ptr[k]; }
    std::uint8_t* begin() const { return ptr; }
    std::uint8_t* end() const { return ptr + len; }
};

// `size` bytes of zeroed read-write memory with `guard` bytes of reserved no-access address space on either side
// (POSIX: mmap PROT_NONE + mprotect; Windows: VirtualAlloc MEM_RESERVE PAGE_NOACCESS + MEM_COMMIT), registered for the
// crash report. When the reservation fails (a very low ulimit -v) the block has no guards (guard() == 0).
class GuardedRegion {
public:
    // `growable`: that many bytes more reserved right after `size`, no-access (a guard) until grow() commits them
    GuardedRegion(std::size_t size, std::size_t guard, const char* name, std::size_t growable = 0);
    // MORE RIVALS: the growable bytes read-write and part of the region (zeroed); false when there are none
    bool grow();
    ~GuardedRegion();
    GuardedRegion(const GuardedRegion&) = delete;
    GuardedRegion& operator=(const GuardedRegion&) = delete;
    std::uint8_t* data() const { return data_; }
    std::size_t size() const { return size_; }
    std::size_t guard() const { return guard_; }   // the guard on each side (rounded up to pages)
    GuestBytes bytes() const { return {data_, size_}; }
private:
    std::uint8_t* base_ = nullptr;   // the start of the reservation
    std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0, guard_ = 0, growable_ = 0, total_ = 0;
    int slot_ = -1;
};
// if host address `p` lies in a guard of a live GuardedRegion, writes "guest memory overrun: ..." (which region, how
// far before its start / past its end) to `out` and returns true. Async-signal-safe enough for the crash handler (no
// allocation, no locks).
bool guard_overrun(const void* p, char* out, std::size_t out_size);

// One retail function, from the decomp (tools/native/gen_table.py). kind: game, crt0, runtime, rw, rwa, sce, lg, ea;
// c: matched, draft, none.
struct FunctionInfo {
    gaddr address;
    std::uint32_t size;
    const char* kind;
    const char* c;
    const char* name;
};
// The table reports use (sorted by address). Not owned.
void set_function_info(const FunctionInfo* table, std::size_t count);
const FunctionInfo* function_at(gaddr entry);          // exact entry, or null
const FunctionInfo* function_containing(gaddr address); // the function whose code holds `address`, or null
// "name [kind, c]" or "unknown"
std::string describe_function(gaddr address);

// The chain of native functions entered through dispatch (outermost first), on the thread running guest code.
// Guest RAM and the scratchpad are 64-byte aligned on the host: guest objects sit at their guest alignment (16 for the
// EE's quadwords) and the compiler may rely on it (32-bit ARM NEON stores with a :128 hint fault otherwise); newlib's
// malloc gives only 8. The windows are GuardedRegions (page-aligned; the Vita: a 64-byte aligned block); GuestBuffer keeps
// an aligned vector for host copies of guest memory.
template <class T> struct GuestAlignedAllocator {
    using value_type = T;
    static constexpr std::size_t kAlign = 64;
    GuestAlignedAllocator() = default;
    template <class U> GuestAlignedAllocator(const GuestAlignedAllocator<U>&) {}
    T* allocate(std::size_t n) { return static_cast<T*>(::operator new(n * sizeof(T), std::align_val_t(kAlign))); }
    void deallocate(T* p, std::size_t) { ::operator delete(p, std::align_val_t(kAlign)); }
    template <class U> bool operator==(const GuestAlignedAllocator<U>&) const { return true; }
};
using GuestBuffer = std::vector<std::uint8_t, GuestAlignedAllocator<std::uint8_t>>;

// HostThread::chain / depth (b3host/host_thread.h; kMax there too), were the thread_locals t_chain / t_depth. depth()
// and chain() read the calling thread's.
namespace native_chain {
inline unsigned depth() { return host_thread()->depth; }
inline const gaddr* chain() { return host_thread()->chain; }
// the old names, for code that still reads them (as values only: t_depth, t_chain[k]; not to printf or take an address)
struct DepthView { operator unsigned() const { return depth(); } };
struct ChainView { gaddr operator[](unsigned k) const { return chain()[k]; } };
inline constexpr DepthView t_depth{};
inline constexpr ChainView t_chain{};
struct Scope {
    HostThread& h;
#if B3_DATAFLOW   // the PC dataflow tracker (b3host/dataflow.h): compiled out of every normal build
    Scope(HostThread& t, gaddr a) : h(t) { if (t.depth < kMax) t.chain[t.depth] = a; ++t.depth; ::b3dataflow::enter(a, t.depth); }
    ~Scope() { ::b3dataflow::leave(h.depth); --h.depth; }
#else
    Scope(HostThread& t, gaddr a) : h(t) { if (t.depth < kMax) t.chain[t.depth] = a; ++t.depth; }
    ~Scope() { --h.depth; }
#endif
    explicit Scope(gaddr a) : Scope(*host_thread(), a) {}   // the calling thread's (native_fallback.h)
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};
std::vector<gaddr> snapshot();
std::string format(const std::vector<gaddr>& chain);
}  // namespace native_chain

// the oracle hook (g_oracle_hook / g_oracle_targets / oracle_wants) lives in b3host/watch.h

// observers of a SET of functions (the game view's hook points, docs/native-renderer.md §32): b3host/watch.h
// (g_watch_hook, g_watch_bits, watched<A>(): false for the functions decomp2host's prologue reports itself). Off
// (null) by default; the oracle hook above is independent of it.

template <gaddr A, void (*Entry)(const CallArgs&, CallResult&)>
void traced_entry(const CallArgs& a, CallResult& r) {
    native_chain::Scope s(*host_thread(), A);
    if (!self_reporting<A>() && oracle_wants(A)) [[unlikely]] {   // a self-reporting definition reports itself
        if (watched<A>()) g_watch_hook(A, a, nullptr);
        g_oracle_hook(A, a, nullptr);
        Entry(a, r);
        g_oracle_hook(A, a, &r);
        if (watched<A>()) g_watch_hook(A, a, &r);
        return;
    }
    if (watched<A>()) [[unlikely]] {
        g_watch_hook(A, a, nullptr);
        Entry(a, r);
        g_watch_hook(A, a, &r);
        return;
    }
    Entry(a, r);
}

// A call landed on an address with no native function.
struct MissingNative : HostError {
    gaddr address;
    CallArgs args;
    std::vector<gaddr> chain;
    MissingNative(gaddr address, const CallArgs& args);
};
// An access outside the windows (MMIO, VU memory, past RAM).
struct NativeFault : HostError {
    gaddr address;
    std::uint32_t len;
    bool write;
    std::vector<gaddr> chain;
    NativeFault(gaddr address, std::uint32_t len, bool write);
};

class NativeBackend final : public Backend {
public:
    // `guards_off` (e.g. "safe mode") allocates guest RAM and the scratchpad without the guards; so does the
    // environment variable B3_GUEST_GUARDS=0 (the workaround for a "guest memory overrun" crash while it is fixed)
    explicit NativeBackend(const char* guards_off = nullptr);

    // The retail ELF image (its PT_LOAD segments, zero-filled to memsz). False with `error` set on failure.
    bool load_elf(const std::string& path, std::string& error);
    // the same from the file's bytes (the caller read them: a disc folder or a disc image, b3asset/discfs.h); `name`
    // for the messages
    bool load_elf_bytes(const std::vector<std::uint8_t>& elf, const std::string& name, std::string& error);
    // Clears RAM and the scratchpad.
    void clear();

    Windows windows() override;
    bool grow_ram() override;   // MORE RIVALS: the reserved 33 MB after guest RAM committed, the windows re-bound
    [[noreturn]] void read_slow(gaddr address, void* dst, std::uint32_t len) override;
    [[noreturn]] void write_slow(gaddr address, const void* src, std::uint32_t len) override;
    void record_store(gaddr, std::uint32_t) override {}
    gaddr stack_pointer() override { return sp_; }
    void set_stack_pointer(gaddr sp) override { sp_ = sp; }
    // A guest call with no native function: `fallback` when set (tools/native/native_fallback.h; native_boot installs it
    // unless B3NATIVE_STRICT=1), else MissingNative
    void call(gaddr function, const CallArgs& args, CallResult& result) override;
    std::function<void(gaddr, const CallArgs&, CallResult&)> fallback;
    void add_cost(std::uint32_t instructions) override {
        cost_ += instructions;
        if (cost_ >= time_event_ && on_time) on_time();   // virtual EE time (the platform's VBlanks)
    }
    // B3NATIVE_COSTSINK (host.h CostSink): cost_, time_event_ and sp_ as plain memory; fire_time is add_cost's event
    CostSink cost_sink() override { return {&cost_, &time_event_, &fire_time, this, &sp_}; }
    static void fire_time(Backend* b) {
        NativeBackend* const nb = static_cast<NativeBackend*>(b);
        if (nb->on_time) nb->on_time();
    }
    // on_time runs when the cost counter reaches time_event (the platform sets both: its next VBlank)
    std::function<void()> on_time;
    std::uint64_t time_event_ = ~0ull;
    // hardware registers go to the platform's model (src/native/platform_hw.cpp); none set: fatal (NativeFault)
    struct HwModel {
        virtual ~HwModel() = default;
        virtual void write(gaddr address, unsigned width, const void* data) = 0;
        virtual void read(gaddr address, unsigned width, void* data) = 0;
    };
    void set_hw_model(HwModel* model) { hw_model_ = model; }
    void hw_write(gaddr address, unsigned width, const void* data) override;
    void hw_read(gaddr address, unsigned width, void* data) override;
    // COP0 Status.EIE as ei / di leave it; the platform's frame scheduler delivers interrupts only when set
    void set_interrupts_enabled(bool enabled) override {
        const bool was = interrupts_enabled_;
        interrupts_enabled_ = enabled;
        if (enabled && !was && on_interrupts_enabled) on_interrupts_enabled();   // pending interrupts
    }
    std::function<void()> on_interrupts_enabled;
    bool interrupts_enabled() const override { return interrupts_enabled_; }
    // COP0 Count = the low 32 bits of the platform's virtual EE cycles (the platform sets virtual_cycles;
    // docs/audio.md §5: the standalone's timer is virtual EE time, never host time); none set: fatal
    std::function<std::uint64_t()> virtual_cycles;
    std::uint32_t cop0_count() override {
        if (!virtual_cycles) b3host::fatal("native backend: COP0 Count read with no virtual clock (set virtual_cycles)");
        return static_cast<std::uint32_t>(virtual_cycles());
    }

    // Runs the function at `function` natively (an enabled NativeOverride), as guest code calling it would, with sp
    // = args.sp. Throws MissingNative if there is none. `result` keeps what the function does not set.
    void run(gaddr function, const CallArgs& args, CallResult& result);

    // the windows as pointer + size (guarded regions, not vectors: never resized or reassigned)
#if defined(B3NM_MEM) && B3NM_MEM
    GuestBytes ram() { return {ram_.data(), kMainRamSize}; }   // main RAM alone (the region also holds the native-mode arena)
#else
    GuestBytes ram() { return ram_.bytes(); }
#endif
    GuestBytes scratchpad() { return spr_.bytes(); }
    std::size_t ram_guard() const { return ram_.guard(); }   // 4 GB, less under an address-space limit, 0: none
    // "guest RAM guards: 4096 MB each, scratchpad 64 KB" / "guest RAM guards: off (B3_GUEST_GUARDS=0)" (native_play logs it)
    std::string guard_text() const;
    std::uint64_t cost() const { return cost_; }

private:
    std::string guards_off_;   // why the guards are off (empty: on); before ram_ / spr_, which it sizes
    GuardedRegion ram_;
    GuardedRegion spr_;
    gaddr sp_ = 0;
    std::uint64_t cost_ = 0;
    HwModel* hw_model_ = nullptr;
    bool interrupts_enabled_ = true;   // [L] crt0 runs `ei` before main (crt0.s 0x1001F8)
};

}  // namespace b3host

#endif
