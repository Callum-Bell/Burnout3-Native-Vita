// Memory placement for the route load and big host buffers: operator new / delete replaced, newlib's sbrk replaced.
// B3NATIVE_LOAD_ARENA=1: one block of B3NATIVE_LOAD_ARENA_MB (40) + B3NATIVE_ROUTE_ARENA_MB (16) taken from the heap at
// start (=2: from a user memblock while B3NATIVE_LOAD_ARENA_KEEP_MB stays free). Two best-fit arenas (64-byte blocks,
// 16-byte header, a lock each); only operator new inside a b3vita_arena_scope with >= B3NATIVE_LOAD_ARENA_MIN_KB (32)
// comes here; a full arena falls back to the heap. delete returns a pointer to its arena, else to free().
// B3NATIVE_NEW_OVERFLOW=1: an operator new the heap cannot serve gets its own user memblock while
// B3NATIVE_NEW_OVERFLOW_KEEP_MB (16) stays free; =2: also every new >= B3NATIVE_NEW_OVERFLOW_BIG_KB (1024) goes to a memblock
// first while B3NATIVE_NEW_OVERFLOW_BIG_KEEP_MB (32) stays. Host buffers only (guest RAM uses the aligned new).
// B3VITA_NEW_TRACK_KB=<n>: every new of n KB or more is tracked by call site; the census's "new:" line lists the 10 biggest.
// B3NATIVE_TOP_BIG_KB=<n>: every new of n KB or more is served from the TOP of newlib's heap memblock, growing down while
// newlib's arena grows up (a two-ended heap), so big transients do not fragment the small long-lived blocks. The region
// grows only into memory newlib never reached (sbrk's limit is lowered) and gives back free space beyond
// B3NATIVE_TOP_KEEP_MB (24); when malloc fails the bottom free extent is handed back and malloc retried.
// B3NATIVE_BIG_KEEP_MB=<n>: a new of B3NATIVE_BIG_KEEP_MIN_MB (8) to n MB is served from one block kept forever, so the
// route decode's big join always finds room.
// B3NATIVE_BIG_NOBRK=1: a big new TOP refused is tried in TOP again (64 KB steps, B3NATIVE_BIG_NOBRK_GUARD_KB above the
// break), then in malloc with the break held; =2 also a memblock. Keeps the break from being pinned high.
// B3NATIVE_FEED_REC_OVF (default 1): the in-process feed's records the heap refuses go to a memblock (b3vita_rec_ovf_alloc).
// Operator new failures are always logged with the request, thread and caller.
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#include <malloc.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <cerrno>
#include <cstddef>
#include <reent.h>

// ---- newlib's sbrk (replacing libc's lib_a-sbrk.o: _sbrk_r, _init_vita_heap, _free_vita_heap, _get_vita_heap_size; the
// same memblock type 0x0C20D060), its limit movable by nh_set_end. All four symbols are defined here so the linker does
// not take libc's object. POD statics only: _init_vita_heap runs before main and before any constructor.
extern "C" unsigned int _newlib_heap_size_user __attribute__((weak));
namespace {
SceUID g_nh_block = 0;
unsigned g_nh_size = 0;
char* g_nh_base = nullptr;
char* g_nh_end = nullptr;    // sbrk's limit (TOP lowers it; never above g_nh_top)
char* g_nh_cur = nullptr;
char* g_nh_top = nullptr;    // the memblock's end
SceKernelLwMutexWork g_nh_mutex;
// threads whose newlib malloc may not grow the break now (B3NATIVE_BIG_NOBRK's held malloc); a slot each, 0 = free.
// g_nh_hold_n counts the slots taken (0: sbrk never looks)
constexpr int kNhHold = 8;
std::atomic<unsigned> g_nh_hold[kNhHold];
std::atomic<int> g_nh_hold_n{0};
bool nh_held_self() {
    const unsigned tid = unsigned(sceKernelGetThreadId());
    for (int i = 0; i < kNhHold; ++i)
        if (g_nh_hold[i].load(std::memory_order_acquire) == tid) return true;
    return false;
}
}  // namespace
extern "C" void* _sbrk_r(struct _reent* reent, ptrdiff_t incr) {
    if (incr > 0 && g_nh_hold_n.load(std::memory_order_acquire) > 0 && nh_held_self()) {   // held
        reent->_errno = ENOMEM;
        return reinterpret_cast<void*>(-1);
    }
    if (sceKernelLockLwMutex(&g_nh_mutex, 1, nullptr) < 0) {
        reent->_errno = ENOMEM;
        return reinterpret_cast<void*>(-1);
    }
    if (!g_nh_base || g_nh_cur + incr >= g_nh_end) {
        sceKernelUnlockLwMutex(&g_nh_mutex, 1);
        reent->_errno = ENOMEM;
        return reinterpret_cast<void*>(-1);
    }
    char* const prev = g_nh_cur;
    g_nh_cur += incr;
    sceKernelUnlockLwMutex(&g_nh_mutex, 1);
    return prev;
}
extern "C" void _init_vita_heap(void) {
    bool ok = sceKernelCreateLwMutex(&g_nh_mutex, "sbrk mutex", 0, 0, nullptr) >= 0;
    if (ok) {
        g_nh_size = &_newlib_heap_size_user ? _newlib_heap_size_user : 128u * 1024u * 1024u;
        g_nh_block = sceKernelAllocMemBlock("Newlib heap", 0x0c20d060, g_nh_size, nullptr);
        ok = g_nh_block >= 0 && sceKernelGetMemBlockBase(g_nh_block, reinterpret_cast<void**>(&g_nh_base)) >= 0;
    }
    if (!ok) {
        g_nh_block = 0;
        g_nh_base = nullptr;
        g_nh_cur = nullptr;
        return;
    }
    g_nh_end = g_nh_top = g_nh_base + g_nh_size;
    g_nh_cur = g_nh_base;
}
extern "C" void _free_vita_heap(void) {
    sceKernelDeleteLwMutex(&g_nh_mutex);
    sceKernelFreeMemBlock(g_nh_block);
    g_nh_block = 0;
    g_nh_base = nullptr;
    g_nh_cur = nullptr;
}
extern "C" unsigned _get_vita_heap_size(void) { return g_nh_size; }
namespace {
// sbrk's limit set to e when newlib's break stays at least `guard` below it and e is inside the memblock
constexpr std::size_t kNhGuard = 1u << 20;
bool nh_set_end(char* e, std::size_t guard = kNhGuard) {
    if (!g_nh_base) return false;
    sceKernelLockLwMutex(&g_nh_mutex, 1, nullptr);
    const bool ok = e <= g_nh_top && e >= g_nh_cur + guard;
    if (ok) g_nh_end = e;
    sceKernelUnlockLwMutex(&g_nh_mutex, 1);
    return ok;
}
// the region [g_top_lo, g_nh_top); free extents sorted by address; a 64-byte header before each block
std::atomic<int> g_top_on{0};
std::size_t g_top_min = ~std::size_t(0), g_top_keep = 24u << 20;
std::atomic<char*> g_top_lo{nullptr};
SceKernelLwMutexWork g_top_mx;
struct TopExt {
    char* p;
    std::size_t n;
};
constexpr int kTopExt = 1024;
TopExt g_top_free[kTopExt];
int g_top_nfree = 0;
constexpr std::size_t kTopHdr = 64, kTopGrain = 1u << 20;
constexpr std::uint32_t kTopMagic = 0x544F5048u;   // "TOPH"
struct TopHdr {
    std::uint32_t magic;
    std::uint32_t pad;
    std::size_t size;   // the whole block (header included)
};
std::size_t g_top_inuse = 0, g_top_peak_region = 0, g_top_blocks = 0;   // (g_top_mx)
std::atomic<unsigned long long> g_top_made{0}, g_top_freed{0}, g_top_noroom{0}, g_top_notable{0}, g_top_given{0}, g_top_regrow{0},
    g_top_small{0};   // (newlib's malloc failed: served by TOP whatever its size)
// B3NATIVE_BIG_NOBRK's mode (0 off), smallest request, the relaxed grow's guard; its counts
std::atomic<int> g_nobrk{0};
std::size_t g_nobrk_min = 1u << 20, g_nobrk_guard = 512u << 10;
constexpr std::size_t kTopGrainRelaxed = 64u << 10;
std::atomic<unsigned long long> g_nobrk_seen{0}, g_nobrk_top{0}, g_nobrk_held{0}, g_nobrk_ovf{0}, g_nobrk_fell{0}, g_nobrk_noslot{0};
struct TopLock {
    TopLock() { sceKernelLockLwMutex(&g_top_mx, 1, nullptr); }
    ~TopLock() { sceKernelUnlockLwMutex(&g_top_mx, 1); }
    TopLock(const TopLock&) = delete;
    TopLock& operator=(const TopLock&) = delete;
};
void top_erase(int i) {
    for (int j = i; j + 1 < g_top_nfree; ++j) g_top_free[j] = g_top_free[j + 1];
    --g_top_nfree;
}
bool top_insert(int i, char* p, std::size_t n) {
    if (g_top_nfree >= kTopExt) return false;
    for (int j = g_top_nfree; j > i; --j) g_top_free[j] = g_top_free[j - 1];
    g_top_free[i] = TopExt{p, n};
    ++g_top_nfree;
    return true;
}
// the bottom free extent given back to newlib down to `keep` bytes (under g_top_mx); bytes given
std::size_t top_give_locked(std::size_t keep) {
    char* lo = g_top_lo.load(std::memory_order_relaxed);
    if (g_top_nfree == 0 || g_top_free[0].p != lo || g_top_free[0].n <= keep) return 0;
    std::size_t give = (g_top_free[0].n - keep) & ~(kTopGrain - 1);
    if (give == 0 || !nh_set_end(lo + give)) return 0;
    g_top_lo.store(lo + give, std::memory_order_release);
    g_top_free[0].p += give;
    g_top_free[0].n -= give;
    if (g_top_free[0].n == 0) top_erase(0);
    g_top_given.fetch_add(give, std::memory_order_relaxed);
    return give;
}
// relaxed (B3NATIVE_BIG_NOBRK): the grow-down in 64 KB steps down to g_nobrk_guard above newlib's break
void* top_new(std::size_t n, bool relaxed = false) {
    const std::size_t need = (n + kTopHdr + 63u) & ~std::size_t(63u);
    if (need < n) return nullptr;
    TopLock l;
    // Best fit pinned the region's bottom with long-lived blocks (127 MB region, 80 MB of it free in extents up to
    // 43 MB, nothing to give back while newlib starved): the highest extent that fits, so the bottom drains first
    int best = -1;
    for (int i = g_top_nfree - 1; i >= 0; --i)
        if (g_top_free[i].n >= need) {
            best = i;
            break;
        }
    if (best < 0) {   // grow down into what newlib never reached
        char* lo = g_top_lo.load(std::memory_order_relaxed);
        const std::size_t bottom = g_top_nfree > 0 && g_top_free[0].p == lo ? g_top_free[0].n : 0;
        const std::size_t grain = relaxed ? kTopGrainRelaxed : kTopGrain;
        const std::size_t grow = (need - bottom + grain - 1) & ~(grain - 1);
        if (std::size_t(lo - g_nh_base) < grow || !(relaxed ? nh_set_end(lo - grow, g_nobrk_guard) : nh_set_end(lo - grow))) {
            if (!relaxed) g_top_noroom.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        if (bottom) {
            g_top_free[0].p = lo - grow;
            g_top_free[0].n += grow;
        } else if (!top_insert(0, lo - grow, grow)) {
            if (relaxed) nh_set_end(lo, 0);   // (the table full: the limit back)
            else nh_set_end(lo);
            g_top_notable.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        g_top_lo.store(lo - grow, std::memory_order_release);
        g_top_peak_region = std::max(g_top_peak_region, std::size_t(g_nh_top - (lo - grow)));
        best = 0;
    }
    TopExt& e = g_top_free[best];
    char* const blk = e.p + e.n - need;   // from the extent's high end
    e.n -= need;
    if (e.n == 0) top_erase(best);
    TopHdr* const h = reinterpret_cast<TopHdr*>(blk);
    h->magic = kTopMagic;
    h->pad = 0;
    h->size = need;
    g_top_inuse += need;
    ++g_top_blocks;
    g_top_made.fetch_add(1, std::memory_order_relaxed);
    return blk + kTopHdr;
}
// a TOP block: p inside [lo, top) (newlib's chunks are always below lo, TOP's blocks always at or above it)
inline bool top_owns(const void* p) {
    const char* c = static_cast<const char*>(p);
    return c >= g_top_lo.load(std::memory_order_acquire) && c < g_nh_top;
}
void top_delete(void* p) {
    char* const blk = static_cast<char*>(p) - kTopHdr;
    TopHdr* const h = reinterpret_cast<TopHdr*>(blk);
    if (h->magic != kTopMagic) return;   // (not ours: never freed to newlib either)
    const std::size_t n = h->size;
    h->magic = 0;
    TopLock l;
    int i = 0;
    while (i < g_top_nfree && g_top_free[i].p < blk) ++i;
    const bool join_prev = i > 0 && g_top_free[i - 1].p + g_top_free[i - 1].n == blk;
    const bool join_next = i < g_top_nfree && blk + n == g_top_free[i].p;
    if (join_prev && join_next) {
        g_top_free[i - 1].n += n + g_top_free[i].n;
        top_erase(i);
    } else if (join_prev) {
        g_top_free[i - 1].n += n;
    } else if (join_next) {
        g_top_free[i].p = blk;
        g_top_free[i].n += n;
    } else if (!top_insert(i, blk, n)) {
        g_top_notable.fetch_add(1, std::memory_order_relaxed);   // (lost to the region until the end: counted)
    }
    g_top_inuse -= n;
    --g_top_blocks;
    g_top_freed.fetch_add(1, std::memory_order_relaxed);
    top_give_locked(g_top_keep);
}
}  // namespace

namespace {

constexpr std::size_t kGran = 64;         // a block's size step and alignment
constexpr std::size_t kHdr = 16;          // its header (the pointer handed out is 16-aligned)
constexpr std::size_t kSplitMin = 4096;   // a hole's rest smaller than this goes with the block (no slivers)
constexpr std::uint32_t kLive = 0xB3A1A11Cu;

struct Hdr {
    std::uint32_t size;    // the block's bytes (header included)
    std::uint32_t magic;   // kLive while handed out (a hole's `next` overlays it)
    std::uint32_t req;     // the bytes asked for
    std::uint32_t pad;
};
static_assert(sizeof(Hdr) == kHdr, "header");
struct Hole {
    std::uint32_t size;
    Hole* next;            // the next hole by address
};

struct Arena {
    char* lo = nullptr;
    char* hi = nullptr;
    std::mutex mu;
    Hole* head = nullptr;
    std::size_t used = 0, peak = 0, live = 0, mpeak = 0;
    unsigned long long allocs = 0, frees = 0, fails = 0, fail_bytes = 0, fail_max = 0, bad = 0;
    unsigned long long mallocs = 0, mfails = 0, mfail_bytes = 0;

    void init(char* b, std::size_t n) {
        lo = b;
        hi = b + n;
        head = reinterpret_cast<Hole*>(b);
        head->size = std::uint32_t(n);
        head->next = nullptr;
    }
    void note_fail(std::size_t n) {   // (mu held)
        ++fails;
        ++mfails;
        fail_bytes += n;
        mfail_bytes += n;
        if (n > fail_max) fail_max = n;
    }
    void* alloc(std::size_t n) {
        std::lock_guard<std::mutex> l(mu);
        if (n > std::size_t(hi - lo)) {
            note_fail(n);
            return nullptr;
        }
        const std::size_t need = (n + kHdr + kGran - 1) & ~(kGran - 1);
        Hole** best = nullptr;
        for (Hole** pp = &head; *pp; pp = &(*pp)->next) {
            if ((*pp)->size < need || (best && (*pp)->size >= (*best)->size)) continue;
            best = pp;
            if ((*pp)->size == need) break;
        }
        if (!best) {
            note_fail(n);
            return nullptr;
        }
        Hole* h = *best;
        std::size_t got = h->size;
        if (got - need >= kSplitMin) {   // the block at the hole's start, the rest stays a hole
            Hole* rest = reinterpret_cast<Hole*>(reinterpret_cast<char*>(h) + need);
            rest->size = std::uint32_t(got - need);
            rest->next = h->next;
            *best = rest;
            got = need;
        } else {
            *best = h->next;
        }
        Hdr* b = reinterpret_cast<Hdr*>(h);
        b->size = std::uint32_t(got);
        b->magic = kLive;
        b->req = std::uint32_t(n);
        b->pad = 0;
        used += got;
        ++live;
        ++allocs;
        ++mallocs;
        if (used > peak) peak = used;
        if (used > mpeak) mpeak = used;
        return reinterpret_cast<char*>(b) + kHdr;
    }
    void release(void* p) {
        char* c = static_cast<char*>(p) - kHdr;
        Hdr* b = reinterpret_cast<Hdr*>(c);
        std::lock_guard<std::mutex> l(mu);
        if (c < lo || (std::size_t(c - lo) % kGran) != 0 || b->magic != kLive || b->size < kGran || b->size > std::size_t(hi - c)) {
            ++bad;   // not a block handed out (a double delete, a stray pointer): left alone, counted
            return;
        }
        const std::size_t size = b->size;
        b->magic = 0;
        used -= size;
        --live;
        ++frees;
        Hole* h = reinterpret_cast<Hole*>(c);
        h->size = std::uint32_t(size);
        Hole* prev = nullptr;
        Hole* cur = head;
        while (cur && cur < h) {
            prev = cur;
            cur = cur->next;
        }
        h->next = cur;
        if (cur && reinterpret_cast<char*>(h) + h->size == reinterpret_cast<char*>(cur)) {
            h->size += cur->size;
            h->next = cur->next;
        }
        if (prev) {
            prev->next = h;
            if (reinterpret_cast<char*>(prev) + prev->size == reinterpret_cast<char*>(h)) {
                prev->size += h->size;
                prev->next = h->next;
            }
        } else {
            head = h;
        }
    }
    std::size_t largest(std::size_t* holes = nullptr) {   // (mu held)
        std::size_t m = 0, k = 0;
        for (Hole* h = head; h; h = h->next) {
            ++k;
            if (h->size > m) m = h->size;
        }
        if (holes) *holes = k;
        return m > kHdr ? m - kHdr : 0;
    }
};

Arena g_arena[2];
std::atomic<bool> g_on{false};
std::size_t g_min = 32u << 10;
char* g_lo = nullptr;   // the whole block (both arenas): set once at the start, before any scope
char* g_hi = nullptr;
unsigned long long g_carved = 0;
thread_local int t_kind = -1;

// ---- overflow memblocks / tracking (see the top) ----
extern "C" int b3vita_thread_label_self(char* out, unsigned cap) __attribute__((weak));   // vita_main.cpp
SceKernelLwMutexWork g_nlock;                   // the overflow table and the tracker (made in b3vita_new_init)
std::atomic<int> g_ext{0};                      // 1: overflow or tracking on (the delete's slow path)
std::atomic<int> g_ovf_mode{0};
std::atomic<int> g_rec_ovf{0};                  // 1 = the feed's refused records to memblocks (the lock made)
std::size_t g_ovf_keep = 16u << 20, g_ovf_big_keep = 32u << 20, g_ovf_big_min = 1u << 20;
std::uintptr_t g_heap_lo = 0, g_heap_hi = 0;    // newlib's heap memblock (every malloc'd pointer is inside it)
struct OvfBlock {
    char* base;
    SceUID uid;
    std::uint32_t size, req;
    std::uintptr_t ra;
    int why;                                    // 0 the heap full, 1 big first, 2 NOBRK (B3NATIVE_BIG_NOBRK 2)
};
constexpr int kOvfMax = 1024;
OvfBlock g_ovf[kOvfMax];
int g_ovf_n = 0;                                // (g_nlock)
std::atomic<int> g_ovf_live{0};
unsigned long long g_ovf_bytes = 0, g_ovf_peak = 0, g_ovf_made_bytes = 0;   // (g_nlock)
std::atomic<unsigned long long> g_ovf_made[3] = {}, g_ovf_freed{0}, g_ovf_ref_floor{0}, g_ovf_ref_kernel{0}, g_ovf_ref_table{0};
// the tracker: sites by (caller, thread label), live blocks by pointer (open addressing, linear probes; g_nlock)
std::atomic<int> g_track_on{0};
std::size_t g_track_min = ~std::size_t(0);
struct Site {
    std::uintptr_t ra = 0;
    std::uint32_t lh = 0;                       // the label's hash
    char label[16] = {};
    std::uint32_t live_n = 0, made_n = 0, biggest = 0;
    unsigned long long live_b = 0, peak_b = 0, made_b = 0;
};
constexpr int kSites = 256;                     // (a power of two)
Site g_sites[kSites];
struct Live {
    std::uintptr_t p = 0;
    std::uint32_t size = 0;
    std::int32_t site = -1;
};
constexpr int kLiveN = 8192;                    // (a power of two)
Live g_live[kLiveN];
int g_live_n = 0;
unsigned long long g_untracked = 0;
// the request that failed (the new handler, vita_main.cpp's new_failed, reads it on the same thread). Review: no
// thread_local here -- the toolchain's emulated TLS mallocs (and aborts on failure) at a thread's first touch, and this
// path runs exactly when malloc failed: 64 slots by thread id instead (a slot another thread took: "not known")
struct Req {
    std::atomic<unsigned> tid{0};
    std::size_t n = 0;
    std::uintptr_t ra = 0;
};
constexpr int kReq = 64;
Req g_req[kReq];
Req& req_slot(unsigned tid) { return g_req[(tid * 2654435761u) >> 26]; }
// The kept big blocks (base set once, under g_nlock; read without it by the delete's check)
std::atomic<int> g_bk_on{0};
std::size_t g_bk_min = 8u << 20, g_bk_size = 0;
struct KeepBlock {
    std::atomic<char*> base{nullptr};
    std::size_t cap = 0, req = 0;   // (g_nlock)
    bool used = false;              // (g_nlock)
};
constexpr int kKeep = 1;   // one: transient big users borrow it, the race's join holds it while its route is loaded
KeepBlock g_keep[kKeep];
std::atomic<unsigned long long> g_bk_made{0}, g_bk_reused{0}, g_bk_miss{0}, g_bk_released{0}, g_bk_reused_bytes{0};
// the overflow's first and last heap-full blocks and the first big-first one (g_nlock), printed by the census (review: no
// print inside operator new: a caller may hold the run log's lock)
struct OvfEv {
    std::uint32_t n = 0, tid = 0;
    std::uintptr_t ra = 0;
    long long user_free = 0;
    char label[16] = {};
};
OvfEv g_ovf_first_full, g_ovf_last_full, g_ovf_first_big;

struct NLock {
    NLock() { sceKernelLockLwMutex(&g_nlock, 1, nullptr); }
    ~NLock() { sceKernelUnlockLwMutex(&g_nlock, 1); }
    NLock(const NLock&) = delete;
    NLock& operator=(const NLock&) = delete;
};
// the calling thread's label (vita_main.cpp's thread table; "?" when none or its lock is busy)
void self_label(char (&out)[16]) {
    out[0] = '?';
    out[1] = 0;
    if (b3vita_thread_label_self) b3vita_thread_label_self(out, sizeof out);
}
std::uint32_t label_hash(const char* s) {
    std::uint32_t h = 2166136261u;
    for (; *s; ++s) h = (h ^ std::uint8_t(*s)) * 16777619u;
    return h;
}
long long user_free() {
    SceKernelFreeMemorySizeInfo fm{};
    fm.size = sizeof fm;
    return sceKernelGetFreeMemorySize(&fm) >= 0 ? (long long)fm.size_user : -1;
}
// (g_nlock held) the site of (ra, the label); -1: the table full
int site_locked(std::uintptr_t ra, const char* label, std::uint32_t lh) {
    const std::uint32_t h = (std::uint32_t(ra) * 2654435761u) ^ lh;
    for (int k = 0; k < kSites; ++k) {
        const int i = int((h + std::uint32_t(k)) & (kSites - 1));
        Site& s = g_sites[i];
        if (s.ra == ra && s.lh == lh) return i;
        if (s.ra == 0) {
            s.ra = ra;
            s.lh = lh;
            std::snprintf(s.label, sizeof s.label, "%s", label);
            return i;
        }
    }
    return -1;
}
std::uint32_t ptr_slot(std::uintptr_t p) { return (std::uint32_t(p >> 4) * 2654435761u) & (kLiveN - 1); }
// (g_nlock held)
void track_add_locked(void* p, std::size_t n, std::uintptr_t ra, const char* label, std::uint32_t lh) {
    const int si = site_locked(ra ? ra : 1, label, lh);
    if (si < 0 || g_live_n >= kLiveN * 3 / 4) {
        ++g_untracked;
        return;
    }
    std::uint32_t i = ptr_slot(reinterpret_cast<std::uintptr_t>(p));
    while (g_live[i].p) i = (i + 1) & (kLiveN - 1);
    g_live[i].p = reinterpret_cast<std::uintptr_t>(p);
    g_live[i].size = std::uint32_t(n);
    g_live[i].site = si;
    ++g_live_n;
    Site& s = g_sites[si];
    ++s.live_n;
    ++s.made_n;
    s.live_b += n;
    s.made_b += n;
    if (s.live_b > s.peak_b) s.peak_b = s.live_b;
    if (n > s.biggest) s.biggest = std::uint32_t(n);
}
// (g_nlock held) p's entry removed (backward-shift deletion: no tombstones); false: not tracked
bool track_del_locked(std::uintptr_t p) {
    std::uint32_t i = ptr_slot(p);
    while (g_live[i].p && g_live[i].p != p) i = (i + 1) & (kLiveN - 1);
    if (!g_live[i].p) return false;
    Site& s = g_sites[g_live[i].site];
    --s.live_n;
    s.live_b -= g_live[i].size;
    --g_live_n;
    std::uint32_t hole = i;
    for (std::uint32_t j = (i + 1) & (kLiveN - 1); g_live[j].p; j = (j + 1) & (kLiveN - 1)) {
        const std::uint32_t home = ptr_slot(g_live[j].p);
        // j's entry stays when its home lies in (hole, j] (cyclically); otherwise it moves into the hole
        const bool stays = hole <= j ? (home > hole && home <= j) : (home > hole || home <= j);
        if (!stays) {
            g_live[hole] = g_live[j];
            hole = j;
        }
    }
    g_live[hole] = Live{};
    return true;
}
void* track_new(void* p, std::size_t n, std::uintptr_t ra) {
    char lb[16];
    self_label(lb);
    const char* label = lb;
    const std::uint32_t lh = label_hash(label);
    NLock l;
    track_add_locked(p, n, ra, label, lh);
    return p;
}
// a user memblock for n bytes (why 0: the heap full, 1: big first, 2: HEAP-GROW, at the heap-full floor); nullptr: refused
// (the floor, the kernel, the table)
void* ovf_alloc(std::size_t n, std::uintptr_t ra, int why) {
    const std::size_t sz = (n + 4095u) & ~std::size_t(4095u);
    if (sz < n) return nullptr;
    const long long fu = user_free();
    if (fu < 0 || fu - (long long)sz < (long long)(why == 1 ? g_ovf_big_keep : g_ovf_keep)) {
        g_ovf_ref_floor.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const SceUID uid = sceKernelAllocMemBlock("b3newovf", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, unsigned(sz), nullptr);
    void* base = nullptr;
    if (uid < 0 || sceKernelGetMemBlockBase(uid, &base) < 0 || !base) {
        if (uid >= 0) sceKernelFreeMemBlock(uid);
        g_ovf_ref_kernel.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const bool track = g_track_on.load(std::memory_order_relaxed) && n >= g_track_min;
    char lb[16];
    self_label(lb);
    const char* label = lb;
    const std::uint32_t lh = label_hash(label);
    int live = 0;
    unsigned long long bytes = 0;
    {
        NLock l;
        if (g_ovf_n >= kOvfMax) {
            live = -1;
        } else {
            g_ovf[g_ovf_n++] = OvfBlock{static_cast<char*>(base), uid, std::uint32_t(sz), std::uint32_t(n), ra, why};
            g_ovf_bytes += sz;
            g_ovf_made_bytes += sz;
            if (g_ovf_bytes > g_ovf_peak) g_ovf_peak = g_ovf_bytes;
            g_ovf_live.fetch_add(1, std::memory_order_relaxed);
            if (track) track_add_locked(base, n, ra, label, lh);
            OvfEv ev;
            ev.n = std::uint32_t(n);
            ev.tid = unsigned(sceKernelGetThreadId());
            ev.ra = ra;
            ev.user_free = fu;
            std::snprintf(ev.label, sizeof ev.label, "%s", label);
            if (why == 1) {
                if (!g_ovf_first_big.n) g_ovf_first_big = ev;
            } else if (why == 0) {
                if (!g_ovf_first_full.n) g_ovf_first_full = ev;
                g_ovf_last_full = ev;
            }
            live = g_ovf_n;
            bytes = g_ovf_bytes;
        }
    }
    if (live < 0) {
        sceKernelFreeMemBlock(uid);
        g_ovf_ref_table.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    g_ovf_made[why].fetch_add(1, std::memory_order_relaxed);
    return base;
}
// p one of the table's memblocks: untracked, given back to the kernel; false: not one
bool ovf_release(void* p) {
    SceUID uid = -1;
    {
        NLock l;
        for (int i = 0; i < g_ovf_n; ++i)
            if (g_ovf[i].base == p) {
                uid = g_ovf[i].uid;
                g_ovf_bytes -= g_ovf[i].size;
                g_ovf[i] = g_ovf[--g_ovf_n];
                g_ovf_live.fetch_sub(1, std::memory_order_relaxed);
                if (g_track_on.load(std::memory_order_relaxed)) track_del_locked(reinterpret_cast<std::uintptr_t>(p));
                break;
            }
    }
    if (uid < 0) return false;
    sceKernelFreeMemBlock(uid);
    g_ovf_freed.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// A kept block for a big request; nullptr: none fits (the normal path follows). malloc is called with the lock released
// (newlib's own lock is never taken under g_nlock)
void* bk_new(std::size_t n) {
    bool empty_slot = false;
    {
        NLock l;
        int best = -1;
        for (int i = 0; i < kKeep; ++i) {
            if (!g_keep[i].base.load(std::memory_order_relaxed)) {
                empty_slot = true;
                continue;
            }
            if (!g_keep[i].used && g_keep[i].cap >= n && (best < 0 || g_keep[i].cap < g_keep[best].cap)) best = i;
        }
        if (best >= 0) {
            g_keep[best].used = true;
            g_keep[best].req = n;
            g_bk_reused.fetch_add(1, std::memory_order_relaxed);
            g_bk_reused_bytes.fetch_add(n, std::memory_order_relaxed);
            return g_keep[best].base.load(std::memory_order_relaxed);
        }
    }
    if (!empty_slot) {
        g_bk_miss.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const std::size_t cap = g_bk_size;   // (n <= g_bk_size: heap_new's test)
    char* p = static_cast<char*>(std::malloc(cap));
    if (!p) {
        g_bk_miss.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    {
        NLock l;
        for (int i = 0; i < kKeep; ++i)
            if (!g_keep[i].base.load(std::memory_order_relaxed)) {
                g_keep[i].cap = cap;
                g_keep[i].req = n;
                g_keep[i].used = true;
                g_keep[i].base.store(p, std::memory_order_release);
                g_bk_made.fetch_add(1, std::memory_order_relaxed);
                return p;
            }
    }
    return p;   // (the slots filled meanwhile: an ordinary heap block, freed by free() as any other)
}
bool bk_release(void* p) noexcept {
    for (int i = 0; i < kKeep; ++i)
        if (g_keep[i].base.load(std::memory_order_acquire) == p) {
            NLock l;
            g_keep[i].used = false;
            g_bk_released.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    return false;
}

// A big request TOP refused, kept off newlib's break growth; nullptr: the normal path follows. Tracked here (ovf_alloc
// tracks its own blocks: heap_new must not add them twice)
void* nobrk_new(std::size_t n, std::uintptr_t ra) {
    g_nobrk_seen.fetch_add(1, std::memory_order_relaxed);
    if (void* p = top_new(n, true)) {   // (a) TOP, its grow-down relaxed
        g_nobrk_top.fetch_add(1, std::memory_order_relaxed);
        return g_track_on.load(std::memory_order_relaxed) && n >= g_track_min ? track_new(p, n, ra) : p;
    }
    const unsigned tid = unsigned(sceKernelGetThreadId());   // (b) newlib's free chunks only (the break held)
    int slot = -1;
    for (int i = 0; i < kNhHold && slot < 0; ++i) {
        unsigned expect = 0;
        if (g_nh_hold[i].compare_exchange_strong(expect, tid, std::memory_order_acq_rel)) slot = i;
    }
    if (slot >= 0) {
        g_nh_hold_n.fetch_add(1, std::memory_order_acq_rel);
        void* p = std::malloc(n);
        g_nh_hold_n.fetch_sub(1, std::memory_order_acq_rel);
        g_nh_hold[slot].store(0, std::memory_order_release);
        if (p) {
            g_nobrk_held.fetch_add(1, std::memory_order_relaxed);
            return g_track_on.load(std::memory_order_relaxed) && n >= g_track_min ? track_new(p, n, ra) : p;
        }
    } else {
        g_nobrk_noslot.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_nobrk.load(std::memory_order_relaxed) >= 2 && g_ovf_mode.load(std::memory_order_relaxed) >= 1)   // (c) a memblock
        if (void* p = ovf_alloc(n, ra, 2)) {
            g_nobrk_ovf.fetch_add(1, std::memory_order_relaxed);
            return p;
        }
    g_nobrk_fell.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}

inline void* heap_new(std::size_t n, std::uintptr_t ra) {
    if (n == 0) n = 1;
    if (g_top_on.load(std::memory_order_relaxed) && n >= g_top_min)
        if (void* p = top_new(n)) {
            if (g_track_on.load(std::memory_order_relaxed) && n >= g_track_min) return track_new(p, n, ra);
            return p;
        }
    if (g_nobrk.load(std::memory_order_relaxed) && n >= g_nobrk_min)
        if (void* p = nobrk_new(n, ra)) return p;                       // (tracked there)
    if (g_bk_on.load(std::memory_order_relaxed) && n >= g_bk_min && n <= g_bk_size)   // (bigger: never kept)
        if (void* p = bk_new(n)) return p;
    if (g_ext.load(std::memory_order_relaxed) && g_ovf_mode.load(std::memory_order_relaxed) == 2 && n >= g_ovf_big_min)
        if (void* p = ovf_alloc(n, ra, 1)) return p;
    for (;;) {
        if (void* p = std::malloc(n)) {
            if (g_track_on.load(std::memory_order_relaxed) && n >= g_track_min) return track_new(p, n, ra);
            return p;
        }
        if (g_top_on.load(std::memory_order_relaxed)) {   // newlib's arena out of room: TOP's spare bottom back, again
            std::size_t given = 0;
            {
                TopLock l;
                given = top_give_locked(0);
            }
            if (given) {
                g_top_regrow.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (void* p = top_new(n)) {   // a small request can fail while TOP's extents have room
                g_top_small.fetch_add(1, std::memory_order_relaxed);
                if (g_track_on.load(std::memory_order_relaxed) && n >= g_track_min) return track_new(p, n, ra);
                return p;
            }
        }
        if (g_ovf_mode.load(std::memory_order_relaxed) >= 1)
            if (void* p = ovf_alloc(n, ra, 0)) return p;
        {   // (PL-1's line names it)
            const unsigned tid = unsigned(sceKernelGetThreadId());
            Req& r = req_slot(tid);
            r.tid.store(0, std::memory_order_relaxed);
            r.n = n;
            r.ra = ra;
            r.tid.store(tid, std::memory_order_release);
        }
        std::new_handler h = std::get_new_handler();
        if (!h) throw std::bad_alloc();
        h();
    }
}
inline void* arena_new(std::size_t n, std::uintptr_t ra) {
    if (g_on.load(std::memory_order_relaxed) && n >= g_min) {
        const int k = t_kind;
        if (k == 0 || k == 1)
            if (void* p = g_arena[k].alloc(n)) return p;
    }
    return heap_new(n, ra);
}
inline void arena_delete(void* p) noexcept {
    char* c = static_cast<char*>(p);
    if (c >= g_lo && c < g_hi) {
        g_arena[c < g_arena[1].lo ? 0 : 1].release(p);
        return;
    }
    if (p && g_top_on.load(std::memory_order_relaxed) && top_owns(p)) {
        if (g_track_on.load(std::memory_order_relaxed)) {
            NLock l;
            track_del_locked(reinterpret_cast<std::uintptr_t>(p));
        }
        top_delete(p);
        return;
    }
    if (p && g_bk_on.load(std::memory_order_relaxed) && bk_release(p)) return;   // kept, not freed
    if (p && g_ext.load(std::memory_order_relaxed)) {
        const std::uintptr_t a = reinterpret_cast<std::uintptr_t>(p);
        if (a >= g_heap_lo && a < g_heap_hi) {   // the heap's: untracked before free lets the address go
            if (g_track_on.load(std::memory_order_relaxed)) {
                const std::size_t cs = reinterpret_cast<const std::size_t*>(p)[-1] & ~std::size_t(7);   // newlib's chunk size
                if (cs >= g_track_min) {
                    NLock l;
                    track_del_locked(a);
                }
            }
        } else if (g_ovf_live.load(std::memory_order_relaxed) > 0 && ovf_release(p)) {
            return;
        }
    }
    std::free(p);
}

int env_int(const char* name, int dflt) {
    const char* e = std::getenv(name);
    return e && *e ? std::atoi(e) : dflt;
}

}  // namespace

// ---- the replaced global operator new / delete (the plain and nothrow forms; the aligned ones stay libstdc++'s:
// memalign / free, never an arena) ----
#define B3_NEW_RA reinterpret_cast<std::uintptr_t>(__builtin_return_address(0))   // the call site
void* operator new(std::size_t n) { return arena_new(n, B3_NEW_RA); }
void* operator new[](std::size_t n) { return arena_new(n, B3_NEW_RA); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    try {
        return arena_new(n, B3_NEW_RA);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    try {
        return arena_new(n, B3_NEW_RA);
    } catch (...) {
        return nullptr;
    }
}
#undef B3_NEW_RA
void operator delete(void* p) noexcept { arena_delete(p); }
void operator delete[](void* p) noexcept { arena_delete(p); }
void operator delete(void* p, std::size_t) noexcept { arena_delete(p); }
void operator delete[](void* p, std::size_t) noexcept { arena_delete(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { arena_delete(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { arena_delete(p); }

// main (vita_main.cpp), after the run's switches are set and before the game: the block taken, the arenas made, one line
extern "C" void b3vita_load_arena_init(void) {
    const int mode = env_int("B3NATIVE_LOAD_ARENA", 0);
    if (mode <= 0) return;
    const int lmb = env_int("B3NATIVE_LOAD_ARENA_MB", 40), rmb = env_int("B3NATIVE_ROUTE_ARENA_MB", 16);
    const int min_kb = env_int("B3NATIVE_LOAD_ARENA_MIN_KB", 32);
    if (lmb < 1 || rmb < 1 || lmb + rmb > 160 || min_kb < 1) {
        std::printf("[vita] LOAD-ARENA (B3NATIVE_LOAD_ARENA %d): sizes %d + %d MB, smallest %d KB not usable: no arena\n", mode, lmb, rmb, min_kb);
        return;
    }
    const std::size_t lbytes = std::size_t(lmb) << 20, rbytes = std::size_t(rmb) << 20, total = lbytes + rbytes;
    char* base = nullptr;
    const char* from = "";
    if (mode == 2) {
        SceKernelFreeMemorySizeInfo fm{};
        fm.size = sizeof fm;
        const int keep = env_int("B3NATIVE_LOAD_ARENA_KEEP_MB", 44);
        const long long free_user = sceKernelGetFreeMemorySize(&fm) >= 0 ? (long long)fm.size_user : -1;
        if (free_user < 0 || free_user - (long long)total < ((long long)keep << 20)) {
            std::printf("[vita] LOAD-ARENA (B3NATIVE_LOAD_ARENA 2): a %d MB user memblock refused (user memory free %lld KB, %d MB must stay): "
                        "no arena\n", lmb + rmb, free_user >> 10, keep);
            return;
        }
        const SceUID uid = sceKernelAllocMemBlock("b3loadarena", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, unsigned(total), nullptr);
        void* m = nullptr;
        if (uid < 0 || sceKernelGetMemBlockBase(uid, &m) < 0 || !m) {
            std::printf("[vita] LOAD-ARENA (B3NATIVE_LOAD_ARENA 2): sceKernelAllocMemBlock(USER_RW, %d MB) failed (0x%08X): no arena\n", lmb + rmb,
                        unsigned(uid));
            if (uid >= 0) sceKernelFreeMemBlock(uid);
            return;
        }
        base = static_cast<char*>(m);
        from = "a user memblock (USER_RW)";
    } else {
        void* m = std::malloc(total + kGran);   // (newlib: from the heap's top, at the start: low, never freed)
        if (!m) {
            std::printf("[vita] LOAD-ARENA (B3NATIVE_LOAD_ARENA 1): %d MB not taken from the heap: no arena\n", lmb + rmb);
            return;
        }
        base = reinterpret_cast<char*>((reinterpret_cast<std::uintptr_t>(m) + kGran - 1) & ~std::uintptr_t(kGran - 1));
        g_carved = total + kGran;
        from = "the newlib heap (carved at the start; the heap's in-use figures below leave it out)";
    }
    g_arena[0].init(base, lbytes);
    g_arena[1].init(base + lbytes, rbytes);
    g_min = std::size_t(min_kb) << 10;
    g_lo = base;
    g_hi = base + total;
    g_on.store(true, std::memory_order_release);
    std::printf("[vita] LOAD-ARENA (B3NATIVE_LOAD_ARENA %d): %d MB from %s at %p: load arena %d MB (the route decode and its workers), "
                "route arena %d MB (the route's GPU half, the car set's models); operator new of %d KB or more on those threads goes there, "
                "a full arena to the heap (counted)\n", mode, lmb + rmb, from, static_cast<void*>(base), lmb, rmb, min_kb);
    std::fflush(stdout);
}

extern "C" int b3vita_arena_on(void) { return g_on.load(std::memory_order_relaxed) ? 1 : 0; }

extern "C" int b3vita_arena_scope(int kind) {
    const int prev = t_kind;
    t_kind = kind;
    return prev;
}

extern "C" int b3vita_arena_kind(void) { return t_kind; }

extern "C" int b3vita_arena_stats(int kind, unsigned long long* out) {
    if (!g_on.load(std::memory_order_relaxed) || kind < 0 || kind > 1 || !out) return 0;
    Arena& a = g_arena[kind];
    std::lock_guard<std::mutex> l(a.mu);
    std::size_t holes = 0;
    out[0] = std::size_t(a.hi - a.lo);
    out[1] = a.used;
    out[2] = a.peak;
    out[3] = a.live;
    out[4] = a.allocs;
    out[5] = a.fails;
    out[6] = a.fail_bytes;
    out[7] = a.largest(&holes);
    out[8] = holes;
    out[9] = a.bad;
    out[10] = a.mpeak;
    out[11] = a.mallocs;
    out[12] = a.mfails;
    out[13] = a.mfail_bytes;
    out[14] = a.fail_max;
    out[15] = a.frees;
    return 1;
}

extern "C" void b3vita_arena_mark(int kind) {
    if (!g_on.load(std::memory_order_relaxed) || kind < 0 || kind > 1) return;
    Arena& a = g_arena[kind];
    std::lock_guard<std::mutex> l(a.mu);
    a.mpeak = a.used;
    a.mallocs = a.mfails = a.mfail_bytes = 0;
}

extern "C" unsigned long long b3vita_arena_room(int kind) {
    if (!g_on.load(std::memory_order_relaxed)) return ~0ull;
    if (kind < 0) kind = t_kind;
    if (kind < 0 || kind > 1) return ~0ull;
    Arena& a = g_arena[kind];
    std::lock_guard<std::mutex> l(a.mu);
    return a.largest();
}

extern "C" unsigned long long b3vita_arena_carved(void) { return g_carved; }

// ---- overflow / tracking: main (vita_main.cpp), before the load arena; the switches read, one line ----
extern "C" void b3vita_new_init(void) {
    const int mode = env_int("B3NATIVE_NEW_OVERFLOW", 0);
    const int track_kb = env_int("B3VITA_NEW_TRACK_KB", 0);
    g_ovf_keep = std::size_t(std::max(8, env_int("B3NATIVE_NEW_OVERFLOW_KEEP_MB", 16))) << 20;
    g_ovf_big_keep = std::size_t(std::max(8, env_int("B3NATIVE_NEW_OVERFLOW_BIG_KEEP_MB", 32))) << 20;
    g_ovf_big_min = std::size_t(std::max(64, env_int("B3NATIVE_NEW_OVERFLOW_BIG_KB", 1024))) << 10;
    // newlib's heap: one memblock (sbrk inside it); a pointer malloc gave names it
    bool heap_ok = false;
    if (void* probe = std::malloc(16)) {
        SceKernelMemBlockInfo info{};
        info.size = sizeof info;
        if (sceKernelGetMemBlockInfoByAddr(probe, &info) >= 0 && info.mappedBase && info.mappedSize) {
            g_heap_lo = reinterpret_cast<std::uintptr_t>(info.mappedBase);
            g_heap_hi = g_heap_lo + info.mappedSize;
            heap_ok = true;
        }
        std::free(probe);
    }
    const int rec_ovf = env_int("B3NATIVE_FEED_REC_OVF", 1);
    const bool lock_ok = (mode > 0 || track_kb > 0 || rec_ovf > 0) && heap_ok && sceKernelCreateLwMutex(&g_nlock, "b3newovf", 0, 0, nullptr) >= 0;
    if (lock_ok) {
        if (track_kb > 0) {
            g_track_min = std::size_t(track_kb) << 10;
            g_track_on.store(1, std::memory_order_relaxed);
        }
        if (mode > 0) g_ovf_mode.store(mode >= 2 ? 2 : 1, std::memory_order_relaxed);
        if (rec_ovf > 0) g_rec_ovf.store(1, std::memory_order_release);
        if (mode > 0 || track_kb > 0) g_ext.store(1, std::memory_order_release);
    }
    {
        const int tk = env_int("B3NATIVE_TOP_BIG_KB", 0);
        g_top_keep = std::size_t(std::max(0, env_int("B3NATIVE_TOP_KEEP_MB", 24))) << 20;
        if (tk > 0 && g_nh_base && heap_ok && sceKernelCreateLwMutex(&g_top_mx, "b3memtop", 0, 0, nullptr) >= 0) {
            g_top_min = std::size_t(std::max(64, tk)) << 10;
            g_top_lo.store(g_nh_end, std::memory_order_release);
            g_top_on.store(1, std::memory_order_release);
        }
        // with TOP only
        const int nb = env_int("B3NATIVE_BIG_NOBRK", 0);
        g_nobrk_min = std::size_t(std::max(64, env_int("B3NATIVE_BIG_NOBRK_KB", 1024))) << 10;
        g_nobrk_guard = std::size_t(std::max(64, env_int("B3NATIVE_BIG_NOBRK_GUARD_KB", 512))) << 10;
        if (nb > 0 && g_top_on.load()) g_nobrk.store(nb >= 2 ? 2 : 1, std::memory_order_release);
        if (nb > 0)
            std::printf("[vita] HEAP-GROW (B3NATIVE_BIG_NOBRK %d): operator new of %u KB or more that TOP refused: TOP again (64 KB steps, "
                        "%u KB above the break), newlib with its break held%s, then as before%s\n",
                        nb, unsigned(g_nobrk_min >> 10), unsigned(g_nobrk_guard >> 10),
                        nb >= 2 ? ", a memblock (the overflow's heap-full floor)" : "", g_nobrk.load() ? "" : " -- NOT on (MEM-TOP off)");
        if (tk > 0)
            std::printf("[vita] MEM-TOP (B3NATIVE_TOP_BIG_KB %d, TOP_KEEP_MB %u): operator new of %u KB or more from the top of the heap "
                        "memblock %p..%p (growing down; newlib's arena from %p up, break %p)%s\n",
                        tk, unsigned(g_top_keep >> 20), unsigned(g_top_min >> 10), reinterpret_cast<void*>(g_nh_base),
                        reinterpret_cast<void*>(g_nh_top), reinterpret_cast<void*>(g_nh_base), reinterpret_cast<void*>(g_nh_cur),
                        g_top_on.load() ? "" : " -- NOT on (no heap block / lock)");
    }
    {
        const int bk = env_int("B3NATIVE_BIG_KEEP_MB", 0);
        g_bk_min = std::size_t(std::max(1, env_int("B3NATIVE_BIG_KEEP_MIN_MB", 8))) << 20;
        g_bk_size = std::size_t(std::max(0, bk)) << 20;
        const bool bk_lock = heap_ok && (lock_ok || ((mode > 0 || track_kb > 0 || rec_ovf > 0) ? false
                                                     : sceKernelCreateLwMutex(&g_nlock, "b3newovf", 0, 0, nullptr) >= 0));
        if (bk > 0 && bk_lock) g_bk_on.store(1, std::memory_order_release);
        if (bk > 0)
            std::printf("[vita] MEM-JOIN BIG-KEEP (B3NATIVE_BIG_KEEP_MB %d): operator new of %u MB or more up to %d MB from %d kept block (the "
                        "first such request takes it from the heap, never given back)%s\n",
                        bk, unsigned(g_bk_min >> 20), bk, kKeep, g_bk_on.load() ? "" : " -- NOT on (no lock / heap)");
    }
    std::printf("[vita] NEW-OVF anchor: b3vita_new_init at %p (an ELF address = a logged caller - this + the ELF's b3vita_new_init); "
                "heap memblock %p..%p%s | B3NATIVE_NEW_OVERFLOW %d%s (keep %u MB; big first %u KB and up, keep %u MB) | B3VITA_NEW_TRACK_KB %d%s\n",
                reinterpret_cast<void*>(&b3vita_new_init), reinterpret_cast<void*>(g_heap_lo), reinterpret_cast<void*>(g_heap_hi),
                heap_ok ? "" : " (not found: overflow and tracking off)", lock_ok ? g_ovf_mode.load() : 0,
                mode > 0 && !lock_ok ? " (asked, not available)" : "", unsigned(g_ovf_keep >> 20), unsigned(g_ovf_big_min >> 10),
                unsigned(g_ovf_big_keep >> 20), lock_ok ? track_kb : 0, track_kb > 0 && !lock_ok ? " (asked, not available)" : "");
    std::printf("[vita] FEED-GAP: the feed's records the heap refuses %s (B3NATIVE_FEED_REC_OVF %d; keep %u MB of user memory)\n",
                g_rec_ovf.load() ? "go to a memblock of their own" : "are dropped", rec_ovf, unsigned(g_ovf_keep >> 20));
    std::fflush(stdout);
}

// a feed record's block when the heap refused it; nullptr: off or refused (the floor, the kernel, the table). Any
// thread; never prints (the caller logs).
extern "C" void* b3vita_rec_ovf_alloc(std::size_t n) {
    if (!g_rec_ovf.load(std::memory_order_acquire) || n == 0) return nullptr;
    return ovf_alloc(n, reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)), 0);
}
extern "C" int b3vita_rec_ovf_free(void* p) {
    return p && ovf_release(p) ? 1 : 0;
}

// the plain operator new's request that failed (bytes, caller); 0: not one (the aligned new, or an allocation that
// did not come through here)
extern "C" int b3vita_new_request(unsigned long long* bytes, unsigned long long* caller) {
    const unsigned tid = unsigned(sceKernelGetThreadId());
    Req& r = req_slot(tid);
    if (r.tid.load(std::memory_order_acquire) != tid) return 0;
    const std::size_t n = r.n;
    const std::uintptr_t ra = r.ra;
    unsigned expect = tid;
    if (!r.tid.compare_exchange_strong(expect, 0u)) return 0;   // (taken meanwhile: not known)
    if (bytes) *bytes = n;
    if (caller) *caller = ra;
    return 1;
}

// the census's "new:" text (overflow blocks, the tracker's 10 biggest sites by live bytes); 0: nothing on
extern "C" int b3vita_new_census(char* out, unsigned cap) {
    if (!out || cap < 64 || !g_ext.load(std::memory_order_acquire)) return 0;
    int n = 0;
    auto put = [&](const char* f, auto... a) {
        if (n >= 0 && n < int(cap)) n += std::snprintf(out + n, cap - unsigned(n), f, a...);
    };
    NLock l;
    put("overflow (B3NATIVE_NEW_OVERFLOW %d): live %d blocks %llu KB (peak %llu KB), made %llu on a full heap + %llu big first "
        "(%llu KB in all), freed %llu; refused: user floor %llu, kernel %llu, table %llu",
        g_ovf_mode.load(), g_ovf_n, g_ovf_bytes >> 10, g_ovf_peak >> 10, g_ovf_made[0].load(), g_ovf_made[1].load(), g_ovf_made_bytes >> 10,
        g_ovf_freed.load(), g_ovf_ref_floor.load(), g_ovf_ref_kernel.load(), g_ovf_ref_table.load());
    auto ev = [&](const char* what, const OvfEv& e) {
        if (e.n)
            put("; %s %u bytes, thread 0x%08X (label %s), caller 0x%08X, user free %lld KB before", what, unsigned(e.n), unsigned(e.tid), e.label,
                unsigned(e.ra), e.user_free >> 10);
    };
    if (g_top_on.load(std::memory_order_relaxed)) {
        std::size_t largest = 0, freeb = 0, region = 0, inuse = 0, blocks = 0, peak = 0;
        int nfree = 0;
        char* brk = nullptr;
        {
            TopLock tl;
            for (int i = 0; i < g_top_nfree; ++i) {
                largest = std::max(largest, g_top_free[i].n);
                freeb += g_top_free[i].n;
            }
            nfree = g_top_nfree;
            region = std::size_t(g_nh_top - g_top_lo.load(std::memory_order_relaxed));
            inuse = g_top_inuse;
            blocks = g_top_blocks;
            peak = g_top_peak_region;
            brk = g_nh_cur;
        }
        put(" | TOP: region %u KB (peak %u KB), in use %u KB in %u blocks, free %u KB in %d extents (largest %u KB); newlib break +%u KB, "
            "room between %u KB; made %llu, freed %llu, no room %llu, table full %llu, given back %llu KB, malloc retries %llu, newlib-full requests served %llu",
            unsigned(region >> 10), unsigned(peak >> 10), unsigned(inuse >> 10), unsigned(blocks), unsigned(freeb >> 10), nfree,
            unsigned(largest >> 10), unsigned(std::size_t(brk - g_nh_base) >> 10),
            unsigned(std::size_t(g_top_lo.load(std::memory_order_relaxed) - brk) >> 10), g_top_made.load(), g_top_freed.load(),
            g_top_noroom.load(), g_top_notable.load(), g_top_given.load() >> 10, g_top_regrow.load(), g_top_small.load());
        if (g_nobrk.load(std::memory_order_relaxed))
            put("; NOBRK %d: %llu refused by TOP, then TOP relaxed %llu, newlib held %llu, memblock %llu, as before %llu (no slot %llu)",
                g_nobrk.load(), g_nobrk_seen.load(), g_nobrk_top.load(), g_nobrk_held.load(), g_nobrk_ovf.load(), g_nobrk_fell.load(),
                g_nobrk_noslot.load());
    }
    if (g_bk_on.load(std::memory_order_relaxed)) {
        put(" | BIG-KEEP: kept");
        for (int i = 0; i < kKeep; ++i)
            if (g_keep[i].base.load(std::memory_order_relaxed))
                put(" %u KB (%s, last %u KB)", unsigned(g_keep[i].cap >> 10), g_keep[i].used ? "in use" : "free", unsigned(g_keep[i].req >> 10));
        put("; made %llu, reused %llu (%llu KB), released %llu, missed %llu", g_bk_made.load(), g_bk_reused.load(),
            g_bk_reused_bytes.load() >> 10, g_bk_released.load(), g_bk_miss.load());
    }
    ev("first heap-full", g_ovf_first_full);
    ev("last heap-full", g_ovf_last_full);
    ev("first big-first", g_ovf_first_big);
    if (g_track_on.load(std::memory_order_relaxed)) {
        unsigned long long live = 0;
        for (const Site& s : g_sites) live += s.live_b;
        put(" | track (B3VITA_NEW_TRACK_KB %u): live %d blocks %llu KB, untracked %llu; sites by live KB (caller label live/n peak made/n biggest):",
            unsigned(g_track_min >> 10), g_live_n, live >> 10, g_untracked);
        bool used[kSites] = {};
        for (int r = 0; r < 10; ++r) {
            int best = -1;
            for (int i = 0; i < kSites; ++i)
                if (!used[i] && g_sites[i].ra && (best < 0 || g_sites[i].live_b > g_sites[best].live_b ||
                                                   (g_sites[i].live_b == g_sites[best].live_b && g_sites[i].peak_b > g_sites[best].peak_b)))
                    best = i;
            if (best < 0 || g_sites[best].peak_b == 0) break;
            used[best] = true;
            const Site& s = g_sites[best];
            put(" 0x%08X %s %llu/%u %llu %llu/%u %u;", unsigned(s.ra), s.label, s.live_b >> 10, s.live_n, s.peak_b >> 10, s.made_b >> 10, s.made_n,
                unsigned(s.biggest >> 10));
        }
    }
    return n > 0 ? 1 : 0;
}

// The bytes TOP's blocks hold now (headers included; 0: off): mallinfo counts newlib's arena only, so the route load's
// heap bound adds this. Read without the lock (one aligned word; the bound is a heuristic).
extern "C" unsigned long long b3vita_top_inuse(void) {
    if (!g_top_on.load(std::memory_order_acquire)) return 0;
    return static_cast<unsigned long long>(*static_cast<volatile std::size_t*>(&g_top_inuse));
}

// the region's size and its largest free extent (vita_main.cpp heap_walk's headroom); 0: off
extern "C" int b3vita_top_stats(unsigned long long* region, unsigned long long* largest) {
    if (!g_top_on.load(std::memory_order_acquire)) return 0;
    TopLock l;
    std::size_t big = 0;
    for (int i = 0; i < g_top_nfree; ++i) big = std::max(big, g_top_free[i].n);
    if (region) *region = static_cast<unsigned long long>(g_nh_top - g_top_lo.load(std::memory_order_relaxed));
    if (largest) *largest = big;
    return 1;
}
