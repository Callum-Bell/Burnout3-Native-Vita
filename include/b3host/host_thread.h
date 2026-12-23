// b3host/host_thread.h -- the call path's per-host-thread state in one struct.
// The nested-call path keeps host bookkeeping per host thread: the innermost override's entry registers (call.h
// IncomingScope), the native call chain, the routed definition's depth (hook_route.h), the open ptr_arg bounce windows and
// their pool, the thread's stack range. VitaSDK's GCC emulates thread_local (every access an __emutls_get_address call),
// so they are fields of one HostThread, reached by host_thread():
//   - off the Vita: a thread_local HostThread (trivial, zero-initialised: no TLS init function, MinGW);
//   - on the PS Vita: a pointer in TLS key slot 0x8C, read inline (TPIDRURO - 2048 + 4 * 0x8C: the kernel's
//     sceKernelGetTLSAddr layout, vita_tls.cpp), made (calloc) at the thread's first use and freed at its exit.
//     vita_main.cpp calls host_thread_init() first: it turns the slot on only when the computed address is the kernel's
//     and the slot reads 0; otherwise every thread takes the thread_local path (logged). A thread started through the
//     pthread_create wrap checks its slot is 0 (fatal if not). VitaSDK's newlib uses slot 0x89, vita_tls 0x8B.
// Nothing here is guest-visible: every field is host bookkeeping (all zero at a thread's start).
#ifndef B3HOST_HOST_THREAD_H
#define B3HOST_HOST_THREAD_H

#include "b3host/ps2types.h"

#include <cstdint>

namespace b3host {

struct CallArgs;

namespace detail {
// one open ptr_arg bounce window (call.h PtrArg)
struct BounceWindow {
    const std::uint8_t* host;   // the window's first host byte
    std::uint32_t size;         // its bytes
    gaddr raw;                  // its guest frame (the window at raw, its canary after)
    bool write_back;            // some non-const pointer used it
    // what the owner closes it with
    std::uint8_t heap;          // bit 0: `before` from the heap, bit 1: `under` (else the pool, call.h bounce_pool)
    gaddr saved_sp;             // the guest sp before its frame
    std::uint8_t* before;       // the host bytes as the window opened (size)
    std::uint8_t* under;        // the guest bytes the window and its canary covered (under_n)
    std::uint32_t under_n;
};
inline constexpr unsigned kMaxBounceWindows = 64;
}  // namespace detail
namespace native_chain {
inline constexpr unsigned kMax = 256;
}

struct HostThread {   // all fields zero at a thread's start; no initialisers (trivial: see above)
    const CallArgs* incoming;       // call.h IncomingScope / do_call's pass-through
    unsigned depth;                 // native_chain depth
    unsigned route_taken;           // hook_route.h
    unsigned bounce_n;              // open bounce windows
    std::uint8_t* bounce_pool;      // call.h bounce_pool
    const std::uint8_t* stack_lo;   // host.cpp thread_stack()'s cache (Linux, macOS, the Vita)
    const std::uint8_t* stack_hi;
    bool stack_known;
    // this thread's b3asm::State (eeasm.h state(): the thread_local's own address, cached at its first use, so the
    // translated asm reaches it without an emulated-TLS call); null until then
    void* asm_state;
#if defined(B3NM_MEM) && B3NM_MEM
    // Native mode: this thread's slice of the host-local arena (host.h kArenaBase; call.h ArenaLocal), taken at its first
    // arena local (host.cpp arena_slice): the next free byte and the slice's end. LIFO, as the locals' scopes.
    std::uint8_t* arena_top;
    std::uint8_t* arena_end;
#endif
    gaddr chain[native_chain::kMax];                         // was native_chain::t_chain
    detail::BounceWindow bounce[detail::kMaxBounceWindows];   // was detail::t_bounce
};

#if defined(__vita__)
namespace detail {
inline constexpr int kHostThreadSlot = 0x8C;
// true once host_thread_init() found the slot usable (main thread, start-up); false: the thread_local path
inline bool g_host_slot = false;
HostThread* host_thread_slow();   // host.cpp: the thread's first use (or the thread_local path)
inline HostThread** host_slot() {
    std::uintptr_t tp;
    __asm__("mrc p15, 0, %0, c13, c0, 3" : "=r"(tp));   // TPIDRURO: constant for the thread, so not volatile
    return reinterpret_cast<HostThread**>(tp - 2048 + 4 * kHostThreadSlot);
}
}  // namespace detail
inline HostThread* host_thread() {
    if (detail::g_host_slot) [[likely]] {
        if (HostThread* h = *detail::host_slot()) [[likely]] return h;
    }
    return detail::host_thread_slow();
}
// vita_main.cpp, first thing in main (before any other thread): checks the slot (its address against
// sceKernelGetTLSAddr, its value 0) and turns it on; false (with `why`): the thread_local path for every thread
bool host_thread_init(const char** why);
// a new thread (the pthread_create wrap's trampoline), before anything else runs on it: its slot must read 0
void host_thread_start();
#else
namespace detail {
inline thread_local HostThread t_host_thread;   // trivial: zero-initialised, no TLS init function
}
inline HostThread* host_thread() { return &detail::t_host_thread; }
#endif

}  // namespace b3host

#endif
