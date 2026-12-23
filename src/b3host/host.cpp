// b3host core: the out-of-line parts of b3host/host.h and the decomp B3Ptr.h bridge.
#include <cstdlib>
#include <cstdio>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__) || defined(__linux__)
#include <pthread.h>
#if defined(__linux__)
#include <dlfcn.h>      // native G: B3HOST_BOUNCE_TRACE (dladdr)
#include <execinfo.h>   // (backtrace)
#endif
#elif defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#endif
#include "b3host/host.h"
#include "b3host/call.h"   // the call counters (B3HOST_CALL_STATS)

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <cstdio>

namespace b3host {

// B3HOST_FATAL_ABORT=1 turns a fatal error into abort() after printing it, so a crash handler (native_boot's) shows the
// host stack where it happened (there is no debugger on this host)
void diag(const char* tag, std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d, std::uint32_t e) {
    static const bool on = [] { const char* v = std::getenv("B3HOST_DIAG"); return v && *v && *v != '0'; }();
    if (on) std::fprintf(stderr, "diag %s %08X %u %u %u %u\n", tag, a, b, c, d, e);
}
// WP5 B3NATIVE_COSTSINK (host.h CostSink): read at every bind (a handful a run); the first bind that finds it on says
// so
bool cost_sink_enabled() {
    const char* e = std::getenv("B3NATIVE_COSTSINK");
    const bool on = e && std::strcmp(e, "1") == 0;
    static bool said = false;
    if (on && !said) {
        said = true;
        std::printf("[b3host] WP5 cost sink (B3NATIVE_COSTSINK 1): add_cost and the guest sp on the bound backend's plain counters\n");
        std::fflush(stdout);
    }
    return on;
}
void draft_fall_off(const char* site) {
    static std::mutex m;
    static std::vector<const char*> seen;
    const std::lock_guard<std::mutex> lock(m);
    if (std::find(seen.begin(), seen.end(), site) != seen.end()) return;
    seen.push_back(site);
    std::fprintf(stderr, "b3host: draft path reached (no retail value, returning a defined one; noted once): %s\n", site);
}
void fatal(const std::string& message) {
    static const bool abort_on = [] { const char* e = std::getenv("B3HOST_FATAL_ABORT"); return e && *e == '1'; }();
    const std::string full = g_fatal_context ? message + "; " + g_fatal_context() : message;
    if (abort_on) {
        std::fprintf(stderr, "fatal (B3HOST_FATAL_ABORT): %s\n", full.c_str());
        std::abort();
    }
    throw HostError(full);
}
void fatal_guest_pointer(gaddr address, std::uint32_t len) {
    char m[160];
    std::snprintf(m, sizeof m, "b3host: guest pointer outside RAM/scratchpad dereferenced: address %08X (%u bytes)",
                  static_cast<unsigned>(address), static_cast<unsigned>(len));
    fatal(m);
}

// the calling thread's own stack (host.h detail::StackRange): Linux pthread_getattr_np, macOS pthread_get_stackaddr_np
// (the top) / pthread_get_stacksize_np, Windows the TIB's StackBase / StackLimit (per fiber: read each time)
namespace detail {
StackRange thread_stack() {
#if defined(_WIN32)
    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    return {static_cast<const std::uint8_t*>(tib->StackLimit), static_cast<const std::uint8_t*>(tib->StackBase)};
#elif defined(__APPLE__) || defined(__linux__) || defined(__vita__)
    HostThread& t = *host_thread();
    if (!t.stack_known) {
        t.stack_known = true;
#if defined(__APPLE__)
        const auto* top = static_cast<const std::uint8_t*>(pthread_get_stackaddr_np(pthread_self()));
        t.stack_lo = top - pthread_get_stacksize_np(pthread_self());
        t.stack_hi = top;
#elif defined(__linux__)
        pthread_attr_t at;
        if (pthread_getattr_np(pthread_self(), &at) == 0) {
            void* lo = nullptr;
            std::size_t size = 0;
            if (pthread_attr_getstack(&at, &lo, &size) == 0) {
                t.stack_lo = static_cast<const std::uint8_t*>(lo);
                t.stack_hi = static_cast<const std::uint8_t*>(lo) + size;
            }
            pthread_attr_destroy(&at);
        }
#else
        SceKernelThreadInfo info;
        std::memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) == 0 && info.stack && info.stackSize > 0) {
            const auto* lo = static_cast<const std::uint8_t*>(info.stack);
            const auto* hi = lo + info.stackSize;
            const auto* here = static_cast<const std::uint8_t*>(__builtin_frame_address(0));
            if (here >= lo && here < hi) {
                t.stack_lo = lo;
                t.stack_hi = hi;
            }
        }
#endif
    }
    return {t.stack_lo, t.stack_hi};
#else
    return {nullptr, nullptr};
#endif
}

#if defined(__vita__)
// b3host/host_thread.h: the HostThread in TLS key slot 0x8C
namespace {
pthread_key_t g_host_key;
pthread_once_t g_host_once = PTHREAD_ONCE_INIT;
void host_thread_exit(void* p) {   // the thread's end: its HostThread freed, its slot cleared (if still ours)
    HostThread** s = host_slot();
    if (*s == p) *s = nullptr;
    auto* h = static_cast<HostThread*>(p);
    std::free(h->bounce_pool);
    std::free(h);
}
void make_host_key() { pthread_key_create(&g_host_key, host_thread_exit); }
}  // namespace
HostThread* host_thread_slow() {
    if (!g_host_slot) {   // the slot is off (host_thread_init): the thread_local path
        static thread_local HostThread fallback;   // trivial, zero-initialised
        return &fallback;
    }
    // the slot reads 0 (host_thread's fast path): this thread's first use
    auto* h = static_cast<HostThread*>(std::calloc(1, sizeof(HostThread)));
    if (!h) fatal("b3host: no memory for a thread's HostThread");
    *host_slot() = h;
    pthread_once(&g_host_once, make_host_key);
    pthread_setspecific(g_host_key, h);
    return h;
}
}  // namespace detail
bool host_thread_init(const char** why) {
    HostThread** s = detail::host_slot();
    if (static_cast<void*>(s) != sceKernelGetTLSAddr(detail::kHostThreadSlot)) {
        *why = "the slot is not where sceKernelGetTLSAddr puts it";
        return false;
    }
    if (*s != nullptr) {
        *why = "the slot is not 0 on the main thread (something else may use it)";
        return false;
    }
    detail::g_host_slot = true;
    *why = "";
    return true;
}
void host_thread_start() {
    if (!detail::g_host_slot) return;
    if (HostThread* v = *detail::host_slot(); v != nullptr) {
        char m[200];
        std::snprintf(m, sizeof m, "b3host: a new thread's TLS slot 0x%X reads %p, not 0: the HostThread slot is not free "
                      "on this system (callpath R1, b3host/host_thread.h)", detail::kHostThreadSlot, static_cast<void*>(v));
        std::fprintf(stderr, "%s\n", m);
        std::printf("%s\n", m);
        std::fflush(stdout);
        fatal(m);
    }
}
namespace detail {
#endif
}  // namespace detail

bool try_guest_address(const void* host, gaddr& out) { return try_guest_address_inline(host, out); }   // host.h

namespace detail {
namespace {
struct BounceTable {
    std::mutex m;
    std::unordered_map<const void*, BounceSite> sites;
};
BounceTable& bounce_table() {
    static BounceTable* t = new BounceTable;   // never destroyed: guest threads may still open windows at exit
    return *t;
}
}  // namespace
#if defined(__linux__)
// native G: B3HOST_BOUNCE_TRACE=1 keys every opened window by its host call chain (glibc backtrace, 8 frames above
// note_bounce_open) and prints the chains at exit, most opens first
struct BounceTrace {
    std::mutex m;
    std::unordered_map<std::string, BounceSite> chains;
};
BounceTrace* bounce_trace() {
    static BounceTrace* t = [] {
        const char* e = std::getenv("B3HOST_BOUNCE_TRACE");
        if (!(e && *e == '1')) return static_cast<BounceTrace*>(nullptr);
        auto* bt = new BounceTrace;   // never destroyed (guest threads may open windows at exit)
        std::atexit([] {
            BounceTrace* t2 = bounce_trace();
            Dl_info self{};
            dladdr(reinterpret_cast<void*>(&bounce_trace), &self);
            const auto base = reinterpret_cast<std::uintptr_t>(self.dli_fbase);
            std::vector<std::pair<std::string, BounceSite>> v;
            {
                std::lock_guard<std::mutex> lock(t2->m);
                v.assign(t2->chains.begin(), t2->chains.end());
            }
            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.opens > b.second.opens; });
            std::uint64_t total = 0;
            for (const auto& c : v) total += c.second.opens;
            std::printf("bounce trace: %llu windows at %zu host call chains (base %p)\n",
                        static_cast<unsigned long long>(total), v.size(), reinterpret_cast<void*>(base));
            for (std::size_t k = 0; k < v.size() && k < 600; ++k) {
                std::printf("bounce trace: %llu %u", static_cast<unsigned long long>(v[k].second.opens), v[k].second.max_bytes);
                const auto* fr = reinterpret_cast<const std::uintptr_t*>(v[k].first.data());
                for (std::size_t j = 0; j < v[k].first.size() / sizeof(std::uintptr_t); ++j)
                    std::printf(" +0x%llx", static_cast<unsigned long long>(fr[j] - base));
                std::printf("\n");
            }
            std::fflush(stdout);
        });
        return bt;
    }();
    return t;
}
#endif
void note_bounce_open(std::uint32_t bytes, const void* site) {
#if defined(__linux__)
    if (BounceTrace* bt = bounce_trace()) {
        void* fr[10];
        const int n = backtrace(fr, 10);
        std::string key;
        for (int k = 2; k < n; ++k) {   // 0: here, 1: PtrArg::open; from its caller up
            const auto u = reinterpret_cast<std::uintptr_t>(fr[k]) - 1;   // the call instruction, not the return address
            key.append(reinterpret_cast<const char*>(&u), sizeof u);
        }
        std::lock_guard<std::mutex> lock(bt->m);
        BounceSite& s = bt->chains[key];
        ++s.opens;
        if (bytes > s.max_bytes) s.max_bytes = bytes;
    }
#endif
    BounceTable& t = bounce_table();
    std::lock_guard<std::mutex> lock(t.m);
    BounceSite& s = t.sites[site];
    s.site = site;
    ++s.opens;
    if (bytes > s.max_bytes) s.max_bytes = bytes;
}
std::vector<BounceSite> bounce_sites() {
    BounceTable& t = bounce_table();
    std::lock_guard<std::mutex> lock(t.m);
    std::vector<BounceSite> v;
    for (const auto& kv : t.sites) v.push_back(kv.second);
    std::sort(v.begin(), v.end(), [](const BounceSite& a, const BounceSite& b) { return a.opens > b.opens; });
    return v;
}
}  // namespace detail

gaddr guest_address(const void* host) {
    gaddr g;
    if (!try_guest_address(host, g)) {
        char m[200];
        std::snprintf(m, sizeof m, "b3host::guest_address: host pointer %p is not in guest memory (RAM %p + %x, scratchpad %p)", host,
                      static_cast<const void*>(detail::g_windows.ram), detail::g_windows.ram_size,
                      static_cast<const void*>(detail::g_windows.scratchpad));
        fatal(m);
    }
    return g;
}

// the call counters (call.h detail::CallStat), on with B3HOST_CALL_STATS=1, printed at exit
#if B3HOST_CALL_STATS
namespace {
void print_call_stats() {
    auto c = [](detail::CallStat k) { return static_cast<unsigned long long>(detail::g_call_stats[k].load()); };
    using namespace detail;
    std::printf("[callstats] calls %llu: guest_fn %llu, gfn %llu, virtual %llu, varargs %llu (the rest: generated member "
                "stubs' call_guest); native %llu, backend %llu\n",
                c(kStatCalls), c(kStatGuestFn), c(kStatGfn), c(kStatVirtual), c(kStatVarargs), c(kStatNative), c(kStatBackend));
    std::printf("[callstats] ptr_arg %llu: guest %llu, code %llu (registry lookups %llu), window reuse %llu, open %llu\n",
                c(kStatPtrArg), c(kStatPtrGuest), c(kStatPtrCode), c(kStatPtrCodeProbe), c(kStatPtrReuse), c(kStatPtrOpen));
#if defined(B3NM_CALLS) && B3NM_CALLS
    std::printf("[callstats] native N6: %llu of the native calls direct (plain_row.h call_direct)\n",
                static_cast<unsigned long long>(g_direct_calls_stat.load()));
#endif
    std::fflush(stdout);
}
const bool g_call_stats_init = [] {
    const char* e = std::getenv("B3HOST_CALL_STATS");
    if (e && *e == '1') {
        detail::g_call_stats_on = true;
        std::atexit(print_call_stats);
    }
    return true;
}();
}  // namespace
#endif

namespace {
const NativeOverride* g_native = nullptr;
std::size_t g_native_count = 0;
// a direct index over the code range, one word per 4-byte address -- the entry's position + 1, 0 for none -- so a
// lookup is one load Same entries, same enabled check.
constexpr gaddr kIndexLo = 0x00100000u, kIndexHi = 0x00600000u;
std::vector<std::uint32_t> g_index;
}  // namespace

void set_native_overrides(const NativeOverride* table, std::size_t count) {
    g_native = table;
    g_native_count = count;
    g_index.assign((kIndexHi - kIndexLo) >> 2, 0u);
    for (std::size_t k = 0; k < count; ++k) {
        const gaddr a = table[k].address;
        if (a >= kIndexLo && a < kIndexHi && (a & 3u) == 0 && g_index[(a - kIndexLo) >> 2] == 0)
            g_index[(a - kIndexLo) >> 2] = static_cast<std::uint32_t>(k + 1);   // the first of equal addresses, as the search
    }
#if defined(B3NM_CALLS) && B3NM_CALLS
    ++g_table_generation;   // the call sites' cached rows are looked up again (last: the index is filled)
#endif
}
const NativeOverride* native_overrides(std::size_t& count) {
    count = g_native_count;
    return g_native;
}
// the calls dispatched to native overrides so far, all functions together (vita_main.cpp's meter: a rate)
std::uint64_t total_nested_calls() {
#if defined(__vita__)
    return g_nested_calls_any;
#endif
    std::uint64_t s = 0;
    for (std::size_t k = 0; k < g_native_count; ++k)
        if (g_native[k].nested_calls) s += g_native[k].nested_calls->load(std::memory_order_relaxed);
    return s;
}

const NativeOverride* native_override(gaddr function) {
    std::size_t lo;
    if (function >= kIndexLo && function < kIndexHi && (function & 3u) == 0 && !g_index.empty()) {
        const std::uint32_t i = g_index[(function - kIndexLo) >> 2];
        if (i == 0) return nullptr;
        lo = i - 1;
    } else {
        // the table is sorted by address (the generator and the libm list are; set_native_overrides' contract)
        lo = 0;
        std::size_t hi = g_native_count;
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            if (g_native[mid].address < function) lo = mid + 1;
            else hi = mid;
        }
    }
    if (lo < g_native_count && g_native[lo].address == function && g_native[lo].enabled->load(std::memory_order_relaxed))
        return &g_native[lo];
    return nullptr;
}

#if defined(B3NM_CALLS) && B3NM_CALLS
// host.h: native_override's row without the enabled test (the caller reads it live)
const NativeOverride* native_row(gaddr function) {
    std::size_t lo;
    if (function >= kIndexLo && function < kIndexHi && (function & 3u) == 0 && !g_index.empty()) {
        const std::uint32_t i = g_index[(function - kIndexLo) >> 2];
        if (i == 0) return nullptr;
        lo = i - 1;
    } else {
        lo = 0;
        std::size_t hi = g_native_count;
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            if (g_native[mid].address < function) lo = mid + 1;
            else hi = mid;
        }
    }
    return lo < g_native_count && g_native[lo].address == function ? &g_native[lo] : nullptr;
}
bool direct_calls_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("B3NATIVE_DIRECT");
        const bool v = !(e && *e == '0');
        std::printf("[native] direct calls (N6, B3NM_CALLS): %s\n", v ? "on" : "off (B3NATIVE_DIRECT=0)");
        std::fflush(stdout);
        return v;
    }();
    return on;
}
#endif

#if defined(B3NM_MEM) && B3NM_MEM
// host.h kArenaBase, call.h ArenaLocal: the host-local arena's slices, one a host thread that runs guest code, taken at
// the thread's first arena local and given back when it ends (a pthread key's destructor; Windows: kept)
namespace detail {
namespace {
std::mutex g_arena_m;
unsigned g_arena_next = 0;                 // slices never taken yet start here
std::vector<unsigned> g_arena_free;         // slices given back by ended threads
#if !defined(_WIN32)
pthread_key_t g_arena_key;
pthread_once_t g_arena_once = PTHREAD_ONCE_INIT;
void arena_give_back(void* v) {
    std::lock_guard<std::mutex> lock(g_arena_m);
    g_arena_free.push_back(static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(v) - 1));
}
void make_arena_key() { pthread_key_create(&g_arena_key, arena_give_back); }
#endif
}  // namespace
std::uint8_t* arena_slice(HostThread& t) {
    std::uint8_t* const ram = g_windows.ram;
    if (ram == nullptr || g_windows.ram_size != kGuestLimit)
        fatal("b3host: an arena local with no host-local arena bound (native N5: the backend's windows end at RAM)");
    if (t.arena_end != nullptr) {   // the thread's slice (kept: its end stays set), from its start again
        t.arena_top = t.arena_end - kArenaSlice;
        return t.arena_top;
    }
    unsigned k;
    {
        std::lock_guard<std::mutex> lock(g_arena_m);
        if (!g_arena_free.empty()) {
            k = g_arena_free.back();
            g_arena_free.pop_back();
        } else if (g_arena_next < kArenaSlices) {
            k = g_arena_next++;
        } else {
            fatal("b3host: more host threads with arena locals than kArenaSlices (native N5, host.h)");
        }
    }
#if !defined(_WIN32)
    pthread_once(&g_arena_once, make_arena_key);
    pthread_setspecific(g_arena_key, reinterpret_cast<void*>(static_cast<std::uintptr_t>(k) + 1));
#endif
    t.arena_top = ram + kArenaBase + std::size_t(k) * kArenaSlice;
    t.arena_end = t.arena_top + kArenaSlice;
    return t.arena_top;
}
void arena_overflow(std::size_t bytes) {
    char m[160];
    std::snprintf(m, sizeof m, "b3host: a host thread's arena slice is full (%zu more bytes; %u a slice: native N5, host.h "
                  "kArenaSlice)", bytes, kArenaSlice);
    fatal(m);
}
}  // namespace detail
#endif

void copy_to_guest(gaddr dst, const void* src, std::uint32_t len) {
    const auto* s = static_cast<const std::uint8_t*>(src);
    if (void* p = host_pointer(dst, len)) {
        std::memcpy(p, s, len);
        note_store(dst, len);
        return;
    }
    for (std::uint32_t i = 0; i < len; ++i) store<std::uint8_t>(dst + i, s[i]);
}

void copy_from_guest(void* dst, gaddr src, std::uint32_t len) {
    auto* d = static_cast<std::uint8_t*>(dst);
    if (const void* p = host_pointer(src, len)) {
        std::memcpy(d, p, len);
        return;
    }
    for (std::uint32_t i = 0; i < len; ++i) d[i] = load<std::uint8_t>(src + i);
}

void fill_guest(gaddr dst, std::uint8_t value, std::uint32_t len) {
    if (void* p = host_pointer(dst, len)) {
        std::memset(p, value, len);
        note_store(dst, len);
        return;
    }
    for (std::uint32_t i = 0; i < len; ++i) store<std::uint8_t>(dst + i, value);
}

std::uint64_t fnv1a64(const void* data, std::size_t len) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

}  // namespace b3host

// The decomp's include/b3/B3Ptr.h (host branch) declares these two for B3GuestPtr<T>. Same rules as gp<T>.
void* B3GuestToHost(unsigned int guest) {
    if (guest == 0) return nullptr;
    void* p = b3host::host_pointer(guest, 1);
    if (!p) {
        char m[96];
        std::snprintf(m, sizeof m, "B3GuestToHost: guest pointer outside RAM/scratchpad: address %08X", guest);
        b3host::fatal(m);
    }
    return p;
}
unsigned int B3HostToGuest(const void* host) { return b3host::guest_address(host); }
