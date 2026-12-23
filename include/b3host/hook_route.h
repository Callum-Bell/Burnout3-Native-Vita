// b3host/hook_route.h -- the prologue decomp2host puts at the top of each definition listed in config/mod_hooks.txt
// (docs/modding/hooks.md "What a hook sees").
// A hook on the native table runs for calls that go through dispatch, but a generated unit calling a C++ function another
// unit defines links to it directly. For a listed function the generator adds, as the first statements of its definition,
//     b3host::RouteScope b3_route_scope;
//     if (b3host::route_call<0xADDR>(b3_route_scope)) return b3host::call_guest<R>(0xADDR, <this, arguments>);
// route_call is false unless a hook sits on ADDR. With a hook: if dispatch reached the definition through the row's
// traced_entry (which pushed ADDR on the native chain) the body runs; any other way in goes through dispatch, so the hook
// layers run and their bottom `next` comes back here through the row. Unhooked cost: one load and branch. A chain deeper
// than native_chain::kMax runs the body.
#ifndef B3HOST_HOOK_ROUTE_H
#define B3HOST_HOOK_ROUTE_H

#include "b3host/native_backend.h"

#include <cstdint>

namespace b3host {

inline constexpr gaddr kRouteLo = 0x00100000u, kRouteHi = 0x00600000u;   // the retail code range (and the libraries')
// One bit per 4-byte code address from kRouteLo: a hook is above the row (the hook table sets it; null: no hooks)
inline const std::uint64_t* g_route_bits = nullptr;
// The native chain depth whose dispatched entry a routed definition has taken (0: none): HostThread::route_taken
// (b3host/host_thread.h)

inline bool route_hooked(gaddr a) {
    if (g_route_bits == nullptr || a < kRouteLo || a >= kRouteHi || (a & 3u) != 0) return false;
    const std::uint32_t i = (a - kRouteLo) >> 2;
    return ((g_route_bits[i >> 6] >> (i & 63)) & 1u) != 0;
}

struct RouteScope {
    unsigned saved = 0;
    bool active = false;
    RouteScope() = default;
    RouteScope(const RouteScope&) = delete;
    RouteScope& operator=(const RouteScope&) = delete;
    ~RouteScope() {
        if (active) host_thread()->route_taken = saved;
    }
};

// true: the caller returns call_guest's result (the call goes through dispatch); false: run the body
template <gaddr A>
inline bool route_call(RouteScope& s) {
    if (!route_hooked(A)) [[likely]] return false;
    HostThread& t = *host_thread();
    const unsigned d = t.depth;
    if (d == 0) return true;
    if (d > native_chain::kMax) return false;
    if (t.chain[d - 1] == A && t.route_taken != d) {   // dispatch's entry, not taken yet
        s.saved = t.route_taken;
        s.active = true;
        t.route_taken = d;
        return false;
    }
    return true;
}

}  // namespace b3host

#endif
