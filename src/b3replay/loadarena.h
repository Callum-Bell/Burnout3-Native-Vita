// B3NATIVE_LOAD_ARENA, default 0; the Vita only; MEM-PLAN F6 / F11. Why: the newlib heap (224 MB, one reserve)
// fragments over races.
#ifndef B3REPLAY_LOADARENA_H
#define B3REPLAY_LOADARENA_H

#include <cstddef>
#include <cstdlib>

#if defined(__vita__)
// vita/src/vita_loadarena.cpp (weak: a build without it has no arena)
extern "C" int b3vita_arena_on(void) __attribute__((weak));
// the calling thread's arena (0 load, 1 route, 2 the heap explicitly, -1 none); returns the one before
extern "C" int b3vita_arena_scope(int kind) __attribute__((weak));
extern "C" int b3vita_arena_kind(void) __attribute__((weak));   // the calling thread's (-1 none)
// out[16]: 0 size, 1 used, 2 peak (all time), 3 live blocks, 4 allocations, 5 to the heap (full), 6 their bytes, 7 the
// largest hole, 8 holes, 9 bad frees, 10 peak since the mark, 11 allocations since, 12 to the heap since
extern "C" int b3vita_arena_stats(int kind, unsigned long long* out) __attribute__((weak));
extern "C" void b3vita_arena_mark(int kind) __attribute__((weak));
// the largest hole of `kind`'s arena (-1: the calling thread's scope); ~0: the thread is in no arena (or none is on)
extern "C" unsigned long long b3vita_arena_room(int kind) __attribute__((weak));
// the bytes the arenas took out of the newlib heap at the start (B3NATIVE_LOAD_ARENA 1; 0 otherwise): mallinfo counts
// them in use
extern "C" unsigned long long b3vita_arena_carved(void) __attribute__((weak));
// vita_loadarena.cpp, B3NATIVE_TOP_BIG_KB: the bytes the top region's blocks hold (0: off); mallinfo leaves them out
extern "C" unsigned long long b3vita_top_inuse(void) __attribute__((weak));
#endif

namespace b3replay {
namespace loadarena {

enum Kind : int { kNone = -1, kLoad = 0, kRoute = 1, kHeap = 2 };

inline bool on() {
#if defined(__vita__)
    return b3vita_arena_on && b3vita_arena_on();
#else
    return false;
#endif
}

// the calling thread's large allocations into `kind`'s arena until the scope's end (nested scopes: the innermost wins)
class Scope {
public:
    explicit Scope(int kind) {
#if defined(__vita__)
        if (on()) { prev_ = b3vita_arena_scope(kind); set_ = true; }
#else
        (void)kind;
#endif
    }
    ~Scope() {
#if defined(__vita__)
        if (set_) b3vita_arena_scope(prev_);
#endif
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    int prev_ = -1;
    bool set_ = false;
};

// the calling thread's arena (kNone: none, or no arena on)
inline int kind_now() {
#if defined(__vita__)
    return on() && b3vita_arena_kind ? b3vita_arena_kind() : int(kNone);
#else
    return kNone;
#endif
}

// the bytes taken from the newlib heap (subtract from mallinfo's in-use to get the heap the rest of the program has)
inline std::size_t carved() {
#if defined(__vita__)
    return b3vita_arena_carved ? std::size_t(b3vita_arena_carved()) : 0;
#else
    return 0;
#endif
}

// the heap's bytes in MEM-TOP's blocks (the top of the heap memblock; 0 with MEM-TOP off or not the Vita): add to
// mallinfo's in-use for the heap the program holds. B3NATIVE_FAST_ROUTE_TOP=1 (default 0: 0, the bound blind to it)
inline std::size_t top_inuse() {
#if defined(__vita__)
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_FAST_ROUTE_TOP"); return e && *e && *e != '0'; }();
    return on && b3vita_top_inuse ? std::size_t(b3vita_top_inuse()) : 0;
#else
    return 0;
#endif
}

// fastroute2's bound on an arena thread: 1 the calling thread's arena has a hole of `bytes`, 0 it has not, -1 the
// thread is in no arena
inline int room_ok(std::size_t bytes) {
#if defined(__vita__)
    if (!on() || !b3vita_arena_room) return -1;
    const unsigned long long r = b3vita_arena_room(-1);
    if (r == ~0ull) return -1;
    return r >= bytes ? 1 : 0;
#else
    (void)bytes;
    return -1;
#endif
}

struct Stats {
    unsigned long long v[16] = {};
    double mb(int i) const { return double(v[i]) / 1048576.0; }
};
inline bool stats(int kind, Stats& s) {
#if defined(__vita__)
    return on() && b3vita_arena_stats && b3vita_arena_stats(kind, s.v);
#else
    (void)kind;
    (void)s;
    return false;
#endif
}
// the "since" counters of `kind` restarted (a load's start)
inline void mark(int kind) {
#if defined(__vita__)
    if (on() && b3vita_arena_mark) b3vita_arena_mark(kind);
#else
    (void)kind;
#endif
}

}  // namespace loadarena
}  // namespace b3replay

#endif
