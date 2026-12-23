// sampler.h -- slowcpu (issue #15): an in-process sampling profiler of the game's own work, for a machine where the
// game runs slower than real time.
//   B3_SAMPLE=<file>        on: the table is written to <file> when the game ends
//   B3_SAMPLE_FROM=<VBlank> sample from that VBlank on (default 0; a race: after its loading screen)
//   B3_SAMPLE_US=<us>       the interval (default 1000, at least 200)
#ifndef B3NATIVE_SAMPLER_H
#define B3NATIVE_SAMPLER_H

#include <cstdint>

namespace b3native::sampler {

bool on();                      // B3_SAMPLE was set at start()
void start();                   // the game thread, once, before the game runs: reads the environment, registers it
void register_this_thread();    // a guest thread's host thread, at its start (no-op when off)
void unregister_this_thread();  // the same thread before it ends (its thread-local slots go with it)
void vblank(std::uint64_t v);   // each VBlank (the game thread): sampling begins at B3_SAMPLE_FROM
void idle(bool waiting);        // the game thread around its pacing wait
void stop_and_write();          // the game thread, when the game ends: the timer stops and the file is written

}  // namespace b3native::sampler

namespace b3native::platform {
// for the sampler (platform_threads.cpp): the calling thread's host-context slot, the main context, the baton holder
const void* const* host_ctx_slot();
const void* host_ctx_main();
const void* host_baton();
}  // namespace b3native::platform

#endif
