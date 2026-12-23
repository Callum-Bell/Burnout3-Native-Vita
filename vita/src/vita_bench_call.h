// The nested-call micro-benchmark (vita_bench.cpp's "call" section; portable). One nested call native -> native through
// b3host's dispatch, on a private override table and NativeBackend (the previous binding and table restored after). 1M calls:
//   direct      call_guest<void>(A, ptr_arg(obj), f): a generated member stub (this in guest RAM, one float)
//   guest_fn    guest_fn<void(Obj*, float), A>::call(obj, f): a C name
//   virtual     vcall_this<void>(obj, 0, vslot(0), f): through a vtable in guest RAM
//   fnptr       gfn<void(Obj*, float)>(obj, f): a guest function pointer
//   window      call_guest<void>(B, ptr_arg(&host_local)): a host local, so a bounce window per call
//   ptr_arg     a PtrArg alone: a guest pointer (the fast path), then a host local (a window, no call)
//   host_thread one b3host::host_thread() access (on the Vita the TLS slot), through a call
// ns a call and cycles at 444 MHz. The bench item runs alone.
#ifndef B3VITA_BENCH_CALL_H
#define B3VITA_BENCH_CALL_H

#include "b3host/call.h"
#include "b3host/native_backend.h"

#include <atomic>
#include <cstdint>
#include <cstdio>

namespace b3vita::callbench {

struct Obj {
    std::uint32_t vptr;   // a guest vtable address (vcall_this, slot 0 at +8)
    float x;
};
inline volatile std::uint32_t g_sink = 0;
inline void fn_obj(Obj* self, float f) { g_sink = g_sink + self->vptr + static_cast<std::uint32_t>(f); }
inline void fn_ptr(int* p) { g_sink = g_sink + static_cast<std::uint32_t>(*p); }

// one host_thread() access (the TLS slot read on the Vita), as a call so the loop cannot keep it
[[gnu::noinline]] inline unsigned read_host_thread() { return b3host::host_thread()->depth; }

inline constexpr b3host::gaddr kA = 0x00200000u, kB = 0x00200010u;   // in the generated table's code range
inline constexpr b3host::gaddr kObj = 0x00300000u, kVtable = 0x00300100u;

template <class F>
double time_ns(int n, F&& f, std::uint64_t (*now_us)()) {
    const std::uint64_t t0 = now_us();
    for (int i = 0; i < n; ++i) f();
    return double(now_us() - t0) * 1000.0 / n;
}

inline void run(std::uint64_t (*now_us)(), int n = 1000000) {
    using namespace b3host;
    static NativeBackend be;   // 32 MB of guest RAM: made once
    std::size_t old_n = 0;
    const NativeOverride* old_table = native_overrides(old_n);
    BackendScope scope(be);
    be.set_stack_pointer(0x01F00000u);
    static std::atomic<bool> on{true};
    static std::atomic<std::uint64_t> nested[2];
    static const NativeOverride rows[] = {
        {kA, &traced_entry<kA, &native_entry<&fn_obj>>, 10, &on, &nested[0]},
        {kB, &traced_entry<kB, &native_entry<&fn_ptr>>, 10, &on, &nested[1]},
    };
    set_native_overrides(rows, 2);
    store<std::uint32_t>(kObj, kVtable);
    store<std::uint32_t>(kVtable + vslot(0), kA);
    Obj* obj = static_cast<Obj*>(host_pointer(kObj, sizeof(Obj)));
    const gfn<void(Obj*, float)> fp = gfn<void(Obj*, float)>::from_raw(kA);
    int local = 3;
    const auto report = [](const char* what, double ns) {
        std::printf("[bench] call %-34s %8.1f ns  (%.0f cycles at 444 MHz)\n", what, ns, ns * 0.444);
    };
    const std::uint64_t cost0 = be.cost(), nested0 = nested[0].load() + nested[1].load();
    report("direct (member stub, ptr_arg this)", time_ns(n, [&] { call_guest<void>(kA, ptr_arg(obj), 1.0f); }, now_us));
    report("guest_fn (C name)", time_ns(n, [&] { guest_fn<void(Obj*, float), kA>::call(obj, 1.0f); }, now_us));
    report("virtual (vcall_this)", time_ns(n, [&] { vcall_this<void>(obj, 0, vslot(0), 1.0f); }, now_us));
    report("function pointer (gfn)", time_ns(n, [&] { fp(obj, 1.0f); }, now_us));
    report("ptr_arg window (host local)", time_ns(n, [&] { call_guest<void>(kB, ptr_arg(&local)); }, now_us));
    report("ptr_arg alone, guest pointer", time_ns(n, [&] { const PtrArg<Obj> p(obj); g_sink = g_sink + p.raw; }, now_us));
    report("ptr_arg alone, host local (window)", time_ns(n, [&] { const PtrArg<int> p(&local); g_sink = g_sink + p.raw; }, now_us));
    report("host_thread() (a call + the access)", time_ns(n, [&] { g_sink = g_sink + read_host_thread(); }, now_us));
    const bool ok = be.cost() - cost0 == std::uint64_t(10) * 5 * n && nested[0].load() + nested[1].load() - nested0 <= std::uint64_t(5) * n &&
                    be.stack_pointer() == 0x01F00000u;
    std::printf("[bench] call checks: cost %llu (want %llu), sp %08X: %s\n",
                static_cast<unsigned long long>(be.cost() - cost0), static_cast<unsigned long long>(std::uint64_t(10) * 5 * n),
                be.stack_pointer(), ok ? "ok" : "WRONG");
    set_native_overrides(old_table, old_n);
}

}  // namespace b3vita::callbench

#endif
