// b3host/dataflow.h -- the hook points of the PC dataflow tracker (B3_DATAFLOW; tools/native/dataflow.h has the tracker
// and how to build it). Compiled out unless B3_DATAFLOW=1: every macro below is empty and no declaration is used, so a
// normal build (the shipped game, the Vita, the tests) is unchanged. Never on the Vita.
//
// The tracker sees every load and store of guest RAM, the scratchpad and the VU0 state through GCC's ThreadSanitizer
// instrumentation (the build's -fsanitize=thread, linked without its runtime: each memory access of instrumented code
// calls __tsan_readN / __tsan_writeN, which the tracker defines). Here only what the rest of the native code must tell it:
//   - native_chain::Scope (native_backend.h): each dispatched guest function's entry and exit (the regions, the reader);
//   - B3_DATAFLOW_DETACH: platform-delivered work (VBlank, alarms, DMAC and SIF interrupts) runs outside whatever guest
//     function it interrupted -- its accesses are no region's (src/native/platform_time.cpp);
//   - B3_DATAFLOW_SUSPEND: a host copy that is not a guest access (Vu0Unit's register copies in and out of a launch:
//     the tracker moves the shadow itself, b3dataflow::vu0_regs_in / vu0_regs_out).
// Observers only: nothing here writes guest memory or charges cost.
#ifndef B3HOST_DATAFLOW_H
#define B3HOST_DATAFLOW_H

#ifndef B3_DATAFLOW
#define B3_DATAFLOW 0
#endif

#if B3_DATAFLOW
#if defined(__vita__)
#error "B3_DATAFLOW is the PC analysis build only"
#endif

#include <cstdint>

namespace b3dataflow {
// a dispatched guest function entered / left (`depth`: HostThread::depth with the function counted)
void enter(std::uint32_t b3df_fn, unsigned b3df_depth);
void leave(unsigned b3df_depth);
// platform-delivered work: no region, no reader function above it, until the scope ends
void detach_begin();
void detach_end();
struct Detach {
    Detach() { detach_begin(); }
    ~Detach() { detach_end(); }
    Detach(const Detach&) = delete;
    Detach& operator=(const Detach&) = delete;
};
// the accesses of this thread ignored until the scope ends
void suspend_begin();
void suspend_end();
struct Suspend {
    Suspend() { suspend_begin(); }
    ~Suspend() { suspend_end(); }
    Suspend(const Suspend&) = delete;
    Suspend& operator=(const Suspend&) = delete;
};
// Vu0Unit's register copies (src/native/vu0_unit.cpp regs_in / regs_out): the shadow of the b3asm::State's VF / VI /
// ACC / I / Q / R moved to the launch's vu0aot::Core and back, as the values are (VF0 / VI0: no writer)
void vu0_regs_in(void* b3df_core, const void* b3df_state);
void vu0_regs_out(const void* b3df_core, void* b3df_state);
}  // namespace b3dataflow

#define B3_DATAFLOW_DETACH ::b3dataflow::Detach b3_dataflow_detach_
#define B3_DATAFLOW_SUSPEND ::b3dataflow::Suspend b3_dataflow_suspend_
#define B3_DATAFLOW_DO(...) (__VA_ARGS__)
#else
#define B3_DATAFLOW_DETACH ((void)0)
#define B3_DATAFLOW_SUSPEND ((void)0)
#define B3_DATAFLOW_DO(...) ((void)0)
#endif

#endif
