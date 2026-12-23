// b3host/plain_row.h -- whether a call to a guest function would run its plain generated native entry, unobserved, so a
// caller may do that entry's work inline instead of dispatching.
// plain_row<A, Fn>() returns the native table row dispatch (call.h) would use for a call to A when all of these hold at
// the time of the call, else null:
// - the row exists and is enabled (native_override: read live, also after a table republish),
// - its entry is still the generated traced_entry<A, native_entry<Fn>> (no mod hook relinked it, no override replaced it),
// - no oracle hook and no watch hook observes A.
// The caller then does exactly what that entry does and the bookkeeping dispatch does around it (count_native_call
// before, the row's cost through add_cost after, `if (cost != 0)`). Host-only checks: nothing guest-visible.
#ifndef B3HOST_PLAIN_ROW_H
#define B3HOST_PLAIN_ROW_H

#include "b3host/call.h"
#include "b3host/host.h"
#include "b3host/native_backend.h"   // traced_entry
#include "b3host/watch.h"

namespace b3host {

template <gaddr A, auto Fn>
inline constexpr NativeEntry kPlainRowEntry = &traced_entry<A, &native_entry<Fn>>;

template <gaddr A, auto Fn>
inline const NativeOverride* plain_row() {
    const NativeOverride* n = native_override(A);   // enabled, else null
    if (n == nullptr || n->entry != kPlainRowEntry<A, Fn>) [[unlikely]] return nullptr;
    if (oracle_wants(A) || watched<A>()) [[unlikely]] return nullptr;
    return n;
}

// dispatch's own count of a call that reached a native override (call.h, dispatch: the call statistics, then the
// per-override count or the Vita's plain counter)
inline void count_native_call(const NativeOverride& n) {
    detail::call_stat(detail::kStatCalls);
    detail::call_stat(detail::kStatNative);
#if defined(__vita__)
    ++g_nested_calls_any;
#else
    n.nested_calls->fetch_add(1, std::memory_order_relaxed);
#endif
}

// ---- native mode (B3NM_CALLS): direct calls ----
// call_direct<R, A, Fn>(v...) is call_guest<R>(A, v...) for a site whose callee A has the generated wrapper Fn. It is
// do_call (call.h) line for line (the same guest stack frame, register image and result conversion) except for dispatch:
// when plain_row's conditions hold it does the row's entry inline (dispatch's counts, the native chain entry,
// native_entry<Fn> with its IncomingScope, the cost), saving the table lookup and two indirect calls. The row is looked up
// once per table generation (host.h g_table_generation); `enabled` / `entry` are read live on every call. Otherwise
// (no B3NM_CALLS, B3NATIVE_DIRECT=0, a row that is not plain): dispatch. The register image is kept so callees that read
// registers their sites never set see dispatch's pass-through.
#if defined(B3NM_CALLS) && B3NM_CALLS
namespace detail {
template <gaddr A, auto Fn>
struct DirectRow {   // one per callee and wrapper, program-wide; relaxed: written only at the first call after a table
                     // (re)publish (boot, hook attach), when a stale pair is the old table's row, still valid memory
    static inline std::atomic<const NativeOverride*> row{nullptr};
    static inline std::atomic<std::uint32_t> gen{~0u};
};
}  // namespace detail
template <gaddr A, auto Fn>
inline const NativeOverride* direct_row() {
    using C = detail::DirectRow<A, Fn>;
    const std::uint32_t g = g_table_generation;
    if (C::gen.load(std::memory_order_relaxed) != g) [[unlikely]] {
        C::row.store(direct_calls_enabled() ? native_row(A) : nullptr, std::memory_order_relaxed);
        C::gen.store(g, std::memory_order_relaxed);
    }
    const NativeOverride* n = C::row.load(std::memory_order_relaxed);
    if (n == nullptr || !n->enabled->load(std::memory_order_relaxed) || n->entry != kPlainRowEntry<A, Fn>) [[unlikely]]
        return nullptr;
    if (oracle_wants(A) || watched<A>()) [[unlikely]] return nullptr;
    return n;
}
namespace detail {
// dispatch(A, a, r) (call.h) with Fn's plain row taken inline when it is the row dispatch would run
template <gaddr A, auto Fn>
inline void dispatch_direct(const CallArgs& a, CallResult& r) {
    if (const NativeOverride* n = direct_row<A, Fn>()) [[likely]] {
        call_stat(kStatNative);   // dispatch's counts (do_call counted the call)
#if defined(__vita__)
        ++g_nested_calls_any;
#else
        n->nested_calls->fetch_add(1, std::memory_order_relaxed);
#endif
        if constexpr (B3HOST_CALL_STATS != 0) {
            if (g_call_stats_on) [[unlikely]] g_direct_calls_stat.fetch_add(1, std::memory_order_relaxed);
        }
        {
            native_chain::Scope s(*host_thread(), A);   // traced_entry's (its hooks: none, direct_row checked)
            native_entry<Fn>(a, r);
        }
        if (n->cost != 0) b3host::add_cost(n->cost);
        return;
    }
    dispatch(A, a, r);
}
}  // namespace detail
#endif

template <class R, gaddr A, auto Fn, class... V>
inline R call_direct(const V&... v) {
#if defined(B3NM_CALLS) && B3NM_CALLS
    // call.h do_call, its dispatch step replaced (keep the two in step)
    using namespace detail;
    using P = Plan<returns_indirect<R>, ret_size<R>(), bare<V>...>;
    constexpr const auto& L = P::layout;
    call_stat(kStatCalls);
    auto run = [&](gaddr base) -> R {
        B3_UNINIT CallArgsStorage as;
        CallArgs& a = as.a;
        const CallArgs* in = host_thread()->incoming;
        copy_arg_regs(a, in ? *in : kZeroArgs);
        a.n_gpr = L.n_gpr;
        a.n_fpr = L.n_fpr;
        a.sp = base;
        if constexpr (returns_indirect<R>) a.gpr[0] = gpr64(sext32(base + L.result_offset));
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            (put(a, base, L.slots[I], v), ...);
        }(std::index_sequence_for<V...>{});
        B3_UNINIT CallResultStorage rs;
        CallResult& r = rs.r;
        zero_result(r);
        dispatch_direct<A, Fn>(a, r);
        if constexpr (returns_indirect<R>) return load<bare<R>>(base + L.result_offset);
        else return convert_result<R>(r);
    };
    if constexpr (L.frame_bytes == 0) {
        return run(guest_sp());
    } else {
        GuestStackFrame frame(L.frame_bytes);
        return run(frame.addr());
    }
#else
    return call_guest<R>(A, v...);
#endif
}

// guest_fn (call.h) for a C name whose callee has the wrapper Fn: the macro decomp2host --mode native defines for it
template <class Sig, gaddr Addr, auto Fn> struct guest_fn_direct;
template <class R, class... A, gaddr Addr, auto Fn>
struct guest_fn_direct<R(A...), Addr, Fn> {
    static R call(A... a) {
        (void)reg;
        detail::call_stat(detail::kStatGuestFn);
        return call_direct<R, Addr, Fn>(stub_arg<A>(a)...);
    }
    static inline const bool reg = register_code(reinterpret_cast<const void*>(&call), Addr);   // as guest_fn's
};

}  // namespace b3host

#endif
