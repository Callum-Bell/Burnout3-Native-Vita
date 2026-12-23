// b3host/leaf_param.h -- a parameter accessor that is a leaf, called directly.
// RWA's handle accessors (src/libs/rwa/rwaintf.cpp: RwaObjHandleSetParamReal / UInt32 / Int32, GetParamInt32) call the
// object's accessor through a guest function pointer with the address of a host local (`&value`): through the call path
// that is a PtrArg bounce window, dispatch, traced_entry and native_entry. For the SPU2 voice's accessors
// (rwaspu2outint.cpp, 0x2B08B0-0x2B0B30: one 4-byte read or write through `value`, no calls, no guest stack) that wrapper
// is almost all of the call's time.
// leaf_param() calls such an accessor's C function directly with the host pointer and charges the same cost, only when
// that is indistinguishable from the call path:
// - the target is a registered leaf (set_leaf_params: src/native/rwa_leaf.cpp),
// - its native override exists, is enabled and is still the generated entry it was registered with,
// - no watch / oracle hook observes it,
// - the cost added runs no timed event (cost_fits: on the call path an event would run with the window open),
// - `value` is not inside an open bounce window's host bytes.
// Then the guest-visible results equal the call path's. Only diagnostics differ: the kStat* call statistics do not count
// the direct call; nested_calls does, as dispatch.
#ifndef B3HOST_LEAF_PARAM_H
#define B3HOST_LEAF_PARAM_H

#include "b3host/call.h"
#include "b3host/host.h"
#include "b3host/host_thread.h"
#include "b3host/watch.h"

#include <cstddef>
#include <cstdint>

namespace b3host {

// One leaf accessor: its guest address, the table entry it must still have, and its C function in the call path's
// conversions: (the object's guest address, the parameter index, the value's host pointer) -> the result's guest
// address (the generated wrapper's gp<void> result).
struct LeafParam {
    gaddr address;
    void (*entry)(const CallArgs&, CallResult&);
    gaddr (*fn)(gaddr obj, std::uint32_t index, void* value);
};
namespace detail {
inline const LeafParam* g_leaf_params = nullptr;   // sorted by address
inline std::uint32_t g_leaf_param_n = 0;
inline gaddr g_leaf_param_lo = 0, g_leaf_param_span = 0;   // [lo, lo + span): the first and past the last address
inline std::uint64_t g_leaf_param_direct = 0;              // diagnostics: the direct calls made
inline bool (*g_leaf_cost_fits)(std::uint32_t instructions) = nullptr;   // add_cost(instructions) would run no event
}  // namespace detail
// The leaves (null / 0: none) and the backend's test that add_cost(k) now would run no timed event (null: none taken).
// Set before the game runs.
inline void set_leaf_params(const LeafParam* table, std::uint32_t n, bool (*cost_fits)(std::uint32_t)) {
    if (!cost_fits) n = 0;
    detail::g_leaf_cost_fits = cost_fits;
    detail::g_leaf_params = n ? table : nullptr;
    detail::g_leaf_param_n = n;
    detail::g_leaf_param_lo = n ? table[0].address : 0;
    detail::g_leaf_param_span = n ? table[n - 1].address + 1u - table[0].address : 0;
}
inline std::uint64_t leaf_param_direct_calls() { return detail::g_leaf_param_direct; }

// true: `f` was called directly and `r` holds its result as `f(obj, index, value)` would have returned it; false:
// nothing was done.
template <class R, class S, class O, class V>
inline bool leaf_param(gfn<S> f, gp<O> obj, std::uint32_t index, V* value, R& r) {
    const gaddr a = f.raw;
    if (a - detail::g_leaf_param_lo >= detail::g_leaf_param_span) [[likely]] return false;   // also: none registered
    const LeafParam* p = nullptr;
    for (std::uint32_t k = 0; k < detail::g_leaf_param_n; ++k)
        if (detail::g_leaf_params[k].address == a) { p = &detail::g_leaf_params[k]; break; }
    if (!p) return false;
    const NativeOverride* n = native_override(a);   // enabled, else null
    if (!n || n->entry != p->entry) return false;
    if (oracle_wants(a) || (g_watch_hook != nullptr && a >= kWatchLo && a < kWatchHi && watch_bit(a))) return false;
    if (!detail::g_leaf_cost_fits(n->cost)) return false;
    const HostThread& t = *host_thread();
    const auto* h = reinterpret_cast<const std::uint8_t*>(value);
    for (unsigned k = 0; k < t.bounce_n; ++k)
        if (h < t.bounce[k].host + t.bounce[k].size && h + sizeof(V) > t.bounce[k].host) return false;
    // as dispatch
#if defined(__vita__)
    ++g_nested_calls_any;
#else
    n->nested_calls->fetch_add(1, std::memory_order_relaxed);
#endif
    const gaddr g = p->fn(obj.raw, index, static_cast<void*>(value));
    if (n->cost != 0) add_cost(n->cost);   // as dispatch
    ++detail::g_leaf_param_direct;
    CallResult res{};
    detail::store_result<gp<void>>(res, gp<void>::from_raw(g));
    r = detail::convert_result<R>(res);
    return true;
}

}  // namespace b3host

// The port-track spelling (src/libs/rwa/rwaintf.cpp): `if (!B3HOST_LEAF_PARAM(e->setFunc, handle->obj, e->paramIndex,
// &value, r)) r = e->setFunc(handle->obj, e->paramIndex, &value);`
#define B3HOST_LEAF_PARAM(f, obj, index, value, r) ::b3host::leaf_param((f), (obj), (index), (value), (r))

#endif
