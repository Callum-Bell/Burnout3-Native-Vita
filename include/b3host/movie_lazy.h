// movie_lazy.h -- the movie pictures' copy into the guest's slot deferred to the next read of guest RAM that could see it.
// B3NATIVE_MOVIE_LAZYGUEST=1 (exact): platform_movie.cpp write_picture records a converted picture as the slot's pending
// bytes instead of copying 900 KB on the game thread; the copy is made at a fence before anything that reads the slot:
// sceMpegCreate / Delete / Reset, the capture's observe_video when it reads the slot, RAM hashes and dumps, replay
// checkpoints and the run's end. A picture replaced before any fence is never copied. No guest code reads the slot's bytes
// (the renderer takes the picture by reference), so every hash, dump and capture read sees the eager copy's bytes.
// Only under B3NATIVE_MOVIE_NOGUEST's preconditions; off with B3NATIVE_MOVIE_NOGUEST, B3NATIVE_HOT_CHECK,
// B3_FEED_MOVIE_LINEAR_CHECK or a backend that records stores.
// =2 the check: at every fence the slot's guest bytes are compared with a shadow of the bytes last written there.
// B3_LAZYGUEST_TRAP=1 (PC, Linux only): a pending slot's inner pages are mprotect'ed PROT_NONE until its flush; any other
// access faults once (counted).
// Header-only and host-free: the platform installs the flush (movie_guest_flush_fn) when the switch is on; the readers call
// movie_guest_flush.
#ifndef B3HOST_MOVIE_LAZY_H
#define B3HOST_MOVIE_LAZY_H

#include <atomic>
#include <cstdint>

namespace b3host {

// the platform's flush: the pending pictures overlapping [addr, addr + bytes) (cached mirror) copied into guest RAM;
// bytes 0: every pending picture. `why`: the fence's name (a string literal) for the counts.
using MovieGuestFlushFn = void (*)(std::uint32_t addr, std::uint32_t bytes, const char* why);
inline std::atomic<MovieGuestFlushFn>& movie_guest_flush_fn() {
    static std::atomic<MovieGuestFlushFn> f{nullptr};
    return f;
}
// true once the platform installed its flush (B3NATIVE_MOVIE_LAZYGUEST on: a reader's flush may then have work)
inline bool movie_guest_lazy() { return movie_guest_flush_fn().load(std::memory_order_acquire) != nullptr; }
inline void movie_guest_flush(std::uint32_t addr, std::uint32_t bytes, const char* why) {
    if (const MovieGuestFlushFn f = movie_guest_flush_fn().load(std::memory_order_acquire)) f(addr, bytes, why);
}
inline void movie_guest_flush_all(const char* why) { movie_guest_flush(0, 0, why); }

}  // namespace b3host

#endif
