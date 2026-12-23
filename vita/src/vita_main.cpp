// The PS Vita entry point for native_play: clocks, the ux0:data/burnout3 folders, the run log, the run plan / player
// arguments (vita_plan.h, native_args.txt), and the meter thread (per-thread CPU into perf_<run>.log and "hb" beats).
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/sysmem.h>

#include <malloc.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <new>   // std::set_new_handler
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>   // std::set_terminate
#include <mutex>
#include <string>
#include <string_view>   // (boot_tap)
#include <thread>
#include <vector>

#include "b3gfx/perf.h"    // the marker sampler reads the current stage
#include "b3gfx/rmark.h"
#include "b3live/clock.h"   // now_us, the clock check
#include "b3live/wake.h"    // the waits' counts in the meter
#include "b3live/playlog.h"   // B3VITA_PLAYLOG: the meter's memory / clocks for the play log
#include "../../src/b3replay/feedmark.h"   // the feed decoder's phase (B3VITA_FPROF)
#include "b3host/native_backend.h"
#include "b3report/version.h"   // the build in last_crash.txt
#include "b3settings/safemode.h"   // the PLAY bridge (safe mode's decision, read only)
#include "b3settings/settings.h"   // the PLAY bridge (vita_settings.ini's Vita rows)
#include "gameview_native.h"
#include "platform.h"
#include "vita_plan.h"
#include "vita_gxm.h"
#include "vita_avcprobe.h"   // (B3VITA_AVC_PROBE)
#include "vita_startup_check.h"   // PLAY's startup check and disc folder
#include <psp2/display.h>   // the boot watcher's VBlank wait before the splash's block is freed

int b3_native_play_main(int argc, char** argv);
namespace b3host { std::uint64_t total_nested_calls(); }   // src/b3host/host.cpp
extern "C" volatile int b3host_phase;                       // src/b3host/hw.cpp: 1 inside a b3hw access
namespace b3native {   // src/native/vu0_unit.cpp: a VU0 launch running; launches and pairs so far
extern volatile int g_vu0_busy;
extern std::uint64_t g_vu0_launches, g_vu0_pairs;
void mpeg2_prewarm_start();   // src/native/mpeg2_decoder.cpp (B3NATIVE_MPEG_PREWARM)
}
namespace b3vita {
int run_bench();        // vita_bench.cpp
extern bool g_tls_fast;   // vita_tls.cpp
bool tls_fast_check();
#if B3VITA_PGO_GEN
int pgo_dump(const char* path, std::uint64_t* bytes);   // vita_pgo.cpp (B3VITA_PGO=gen)
#endif
}

#ifndef B3_VITA_HEAP_MB
#define B3_VITA_HEAP_MB 224
#endif
extern "C" {
// newlib's heap (read by sbrk before main): guest RAM, the platform's buffers. Thread stacks are outside it.
unsigned int _newlib_heap_size_user = B3_VITA_HEAP_MB * 1024u * 1024u;
// pthread_create's default stack (std::thread); native_play's game thread (16 MB) and the guest threads
// (platform_threads.cpp kHostStack) set their own
unsigned int _pthread_stack_default_user = 1024u * 1024u;
unsigned int sceUserMainThreadStackSize = 1024u * 1024u;
// b3gfx_gxm.cpp's GPU phycont arena (weak: a build without the renderer has none)
void b3vita_phy_stats(unsigned* used_kb, unsigned* peak_kb, unsigned* size_kb) __attribute__((weak));
// The route load's arenas made (vita_loadarena.cpp, B3NATIVE_LOAD_ARENA; nothing with the switch 0)
void b3vita_load_arena_init(void);
// vita_loadarena.cpp: the switches read (main, before the load arena); the failed request (on the failing thread);
// the census's "new:" text; this file's thread label for the calling thread (below)
void b3vita_new_init(void);
int b3vita_new_request(unsigned long long* bytes, unsigned long long* caller) __attribute__((weak));
int b3vita_top_stats(unsigned long long* region, unsigned long long* largest) __attribute__((weak));
int b3vita_new_census(char* out, unsigned cap) __attribute__((weak));
int b3vita_thread_label_self(char* out, unsigned cap);
// newlib's malloc state (mallocr.c: av_ is __malloc_av_, NAV 128 bins of fd/bk pairs after two words; the heap's start).
// Read only, under __malloc_lock.
extern void* __malloc_av_[];
extern char* __malloc_sbrk_base;
}

namespace {
// operator new's failures described before std::bad_alloc goes up (same throw; nothrow new still returns null): the heap,
// the request, the thread, the largest hole; the first 16, then every 64th, plus the first of each size class
std::atomic<unsigned> g_new_fails{0};
std::atomic<unsigned> g_new_fail_classes{0};
bool heap_walk(unsigned long long out[8]);   // (below)
void new_failed() {
    const unsigned k = g_new_fails.fetch_add(1) + 1;
    unsigned long long req = 0, ra = 0;
    const bool known = b3vita_new_request && b3vita_new_request(&req, &ra);
    const unsigned bit = known && req ? 1u << (31u - unsigned(__builtin_clz(unsigned(req)))) : 1u;
    const bool new_class = (g_new_fail_classes.fetch_or(bit) & bit) == 0;
    if (k <= 16 || k % 64 == 0 || new_class) {
        struct mallinfo mi = mallinfo();
        unsigned long long hf[8] = {};
        heap_walk(hf);
        SceKernelFreeMemorySizeInfo fm{};
        fm.size = sizeof fm;
        const int fu = sceKernelGetFreeMemorySize(&fm) >= 0 ? fm.size_user >> 10 : -1;
        char label[24] = "?";
        if (b3vita_thread_label_self) b3vita_thread_label_self(label, sizeof label);
        char rq[96] = "not known (not the plain operator new)";
        if (known) std::snprintf(rq, sizeof rq, "%llu bytes (%llu KB), caller 0x%08llX", req, req >> 10, ra);
        char m[560];
        const int n = std::snprintf(m, sizeof m, "[vita] PL-1 operator new failed (%u so far): heap arena %d KB, used %d KB, free inside %d KB, "
                                    "top releasable %d KB; user memory free %d KB | request %s, thread 0x%08X (label %s); heap largest "
                                    "free %llu KB, headroom %llu KB, %llu free chunks%s\n", k, int(mi.arena >> 10), int(mi.uordblks >> 10),
                                    int(mi.fordblks >> 10), int(mi.keepcost >> 10), fu, rq, unsigned(sceKernelGetThreadId()), label,
                                    hf[5] >> 10, hf[6] >> 10, hf[3], new_class && k > 1 ? " (a new size class)" : "");
        if (n > 0) std::fwrite(m, 1, std::size_t(std::min(n, int(sizeof m) - 1)), stderr);
        if (new_class && b3vita_new_census) {
            char h[1400];
            const int p = std::snprintf(h, sizeof h, "[vita] PL-1 operator new failed: holders: ");
            if (p > 0 && b3vita_new_census(h + p, unsigned(sizeof h) - unsigned(p) - 2)) {
                const std::size_t e = std::strlen(h);
                h[e] = '\n';
                std::fwrite(h, 1, e + 1, stderr);
            }
        }
    }
    throw std::bad_alloc();
}
}  // namespace

namespace {

constexpr const char* kRoot = "ux0:data/burnout3";
std::atomic<bool> g_playlog_power{false};   // B3VITA_PLAYLOG on (playlog_prepare): the beat hands the play log clocks / battery

// The data folder was ux0:data/b3native: merge_old_root moves what it still holds into ux0:data/burnout3 at boot (whole
// renames where possible, the new copy wins) and removes it once empty. Each boot step is appended to boot_trace.txt.
void boot_trace(const std::string& what) {
    const SceUID f = sceIoOpen("ux0:data/burnout3/boot_trace.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (f < 0) return;
    const std::string line = what + '\n';
    sceIoWrite(f, line.data(), line.size());
    sceIoClose(f);
}

int merge_old_dir(const std::string& from, const std::string& to, int depth) {
    const SceUID d = sceIoDopen(from.c_str());
    if (d < 0) return 0;
    std::vector<std::pair<std::string, bool>> names;   // read all first: renaming while reading upsets the listing
    SceIoDirent e;
    std::memset(&e, 0, sizeof e);
    while (sceIoDread(d, &e) > 0) {
        if (std::strcmp(e.d_name, ".") && std::strcmp(e.d_name, "..")) names.emplace_back(e.d_name, SCE_S_ISDIR(e.d_stat.st_mode));
        std::memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
    boot_trace("merge " + from + ": " + std::to_string(names.size()) + " entries");
    if (depth > 0 && names.size() > 256) {
        // A big folder on both sides: moved across whole beside the new one as <name>_b3native (one rename), not merged
        SceIoStat st;
        std::string b = to + "_b3native";
        for (int k = 2; sceIoGetstat(b.c_str(), &st) >= 0 && k < 100; ++k) b = to + "_b3native" + std::to_string(k);
        const int r = sceIoRename(from.c_str(), b.c_str());
        boot_trace("  whole to " + b + ": " + std::to_string(r));
        return r >= 0 ? 1 : 0;
    }
    int moved = 0;
    for (const auto& [n, dir] : names) {
        const std::string a = from + "/" + n, b = to + "/" + n;
        SceIoStat st;
        if (sceIoGetstat(b.c_str(), &st) < 0) {
            const int r = sceIoRename(a.c_str(), b.c_str());
            if (depth == 0) boot_trace("  " + n + (dir ? "/" : "") + " rename " + std::to_string(r));
            if (r >= 0) ++moved;
        } else if (dir && SCE_S_ISDIR(st.st_mode) && depth < 8) {
            moved += merge_old_dir(a, b, depth + 1);
        }
    }
    sceIoRmdir(from.c_str());   // fails (and leaves it) unless empty
    return moved;
}

// B3VITA_METER_LIGHT: the meter's worker runs below the game but takes locks game threads take too; MwHold lifts it to
// 0x40 only while such a lock is held (no priority inheritance), then back down. Elsewhere it does nothing.
int g_meter_light_prio = 168;
std::atomic<int> g_mw_tid{-1};
int g_mw_hold_depth = 0;   // the worker's own (nested holds: only the outermost changes the priority)
// B3VITA_METER_QUIET=1 (implies METER_LIGHT): MwHold never lifts; the worker's locks are held short instead.
// B3VITA_METER_SECTIONS=1: each meter section's wall time on the hb line ("sec=", us) and the time spent lifted ("hold")
int g_meter_quiet = 0;
int g_meter_sections = 0;
std::uint64_t g_mw_hold_us = 0, g_mw_hold_t0 = 0;   // the worker's own (METER_SECTIONS): lifted time since its last hb line
struct MwHold {
    bool on;
    MwHold() : on(!g_meter_quiet && g_mw_tid.load(std::memory_order_relaxed) >= 0 && sceKernelGetThreadId() == g_mw_tid.load(std::memory_order_relaxed)) {
        if (on && g_mw_hold_depth++ == 0) {
            if (g_meter_sections) g_mw_hold_t0 = std::uint64_t(sceKernelGetProcessTimeWide());
            sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 0x40);
        }
    }
    ~MwHold() {
        if (on && --g_mw_hold_depth == 0) {
            sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, g_meter_light_prio);
            if (g_meter_sections) g_mw_hold_us += std::uint64_t(sceKernelGetProcessTimeWide()) - g_mw_hold_t0;
        }
    }
    MwHold(const MwHold&) = delete;
    MwHold& operator=(const MwHold&) = delete;
};

// ---- threads (the pthread_create wrap) ----
struct ThreadRec {
    SceUID id = -1;
    std::size_t stack = 0;
    int index = 0;
    std::uint64_t last_us = 0;
    // the thread's guest call chain (its b3host::HostThread's chain and depth, their addresses taken on the thread)
    const volatile b3host::gaddr* chain = nullptr;
    const volatile unsigned* depth = nullptr;
    char label[24] = {};   // b3vita_thread_label's name ("": none given; the meter's "th" lines then show the stack)
    // The stack as the kernel made it (lowest address, size), painted at the start (B3VITA_STACK_PAINT), capped
    // (B3VITA_STACK_GUEST_KB / _GAME_KB), the deepest use seen by a census (bytes from the top), still running
    std::uintptr_t sbase = 0;
    std::size_t sreal = 0, deepest = 0, asked = 0;
    bool painted = false, capped = false, alive = true;
    // B3VITA_CORESAMP: the core sampler's counts this heartbeat (samples that found the thread RUNNING on core 0..3);
    // cs_hot: ran 1 ms or more in the last heartbeat (the sampler only asks about those)
    std::uint32_t cs[4] = {};
    std::uint32_t rdy = 0;   // B3VITA_CORESAMP_READY: samples that found it READY (runnable, not running)
    bool cs_hot = true;
};
std::mutex g_threads_mutex;
std::mutex g_stack_mutex;   // a census reading the painted stacks; a thread's end waits for it (lock order: this, then g_threads_mutex)
std::vector<ThreadRec> g_threads;
std::atomic<int> g_threads_changed{1};   // a thread registered or labelled since the last "th" line
std::atomic<int> g_pin_game{0};   // B3VITA_PIN=c+1: the game thread (16 MB stack) on user core c alone (0..2)
int pin_mask(int core) { return core == 0 ? SCE_KERNEL_CPU_MASK_USER_0 : core == 1 ? SCE_KERNEL_CPU_MASK_USER_1 : SCE_KERNEL_CPU_MASK_USER_2; }
// the meter / profiler threads: the user cores but the pinned game thread's
void keep_off_game_core() {
    const int pin = g_pin_game.load();
    if (pin < 1 || pin > 3) return;
    int m = 0;
    for (int c = 0; c < 3; ++c)
        if (c != pin - 1) m |= pin_mask(c);
    sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, m);
}

struct Tramp {
    void* (*fn)(void*);
    void* arg;
    std::size_t stack;
    std::size_t asked = 0;   // the size asked before a cap (0: not capped)
};

// B3VITA_STACK_PAINT=1: each thread paints its unused stack with kStackPaint at its start; a census reads up to the first
// unpainted word: the deepest the stack has been. The stack caps are sized from it.
constexpr std::uint32_t kStackPaint = 0xB35AC3A5u;
bool stack_paint_on() {
    const char* e = std::getenv("B3VITA_STACK_PAINT");
    return e && *e == '1';
}
[[gnu::noinline]] bool stack_paint(std::uintptr_t base, std::size_t size) {
    const std::uintptr_t sp = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
    if (sp < base + 64u * 1024u || sp > base + size) return false;   // (not this thread's stack as the kernel says: left alone)
    std::uint32_t* p = reinterpret_cast<std::uint32_t*>(base + 256u);
    std::uint32_t* const e = reinterpret_cast<std::uint32_t*>((sp - 8192u) & ~std::uintptr_t(15));
    for (; p < e; ++p) *p = kStackPaint;
    return true;
}
std::size_t stack_used(std::uintptr_t base, std::size_t size, std::size_t limit) {   // bytes from the top down to the deepest write
    const std::uint32_t* p = reinterpret_cast<const std::uint32_t*>(base + 256u);
    const std::uint32_t* e = reinterpret_cast<const std::uint32_t*>(base + std::min(size, limit));
    while (p < e && *p == kStackPaint) ++p;
    return std::size_t(base + size - reinterpret_cast<std::uintptr_t>(p));
}
// a thread's end (its trampoline returning): marked gone once no census is reading its stack
void thread_gone(SceUID id) {
    std::lock_guard<std::mutex> s(g_stack_mutex);
    std::lock_guard<std::mutex> l(g_threads_mutex);
    for (ThreadRec& r : g_threads)
        if (r.id == id && r.alive) {
            r.alive = false;
            return;
        }
}

void* trampoline(void* p) {
    Tramp t = *static_cast<Tramp*>(p);
    delete static_cast<Tramp*>(p);
    const SceUID id = sceKernelGetThreadId();
    std::uintptr_t sbase = 0;   // the stack as the kernel made it; painted (B3VITA_STACK_PAINT)
    std::size_t sreal = 0;
    bool painted = false;
    {
        SceKernelThreadInfo si{};
        si.size = sizeof si;
        if (sceKernelGetThreadInfo(id, &si) >= 0 && si.stack && si.stackSize > 0) {
            sbase = reinterpret_cast<std::uintptr_t>(si.stack);
            sreal = std::size_t(si.stackSize);
        }
        if (sbase && (stack_paint_on() || t.asked != 0)) painted = stack_paint(sbase, sreal);
    }
    struct Gone {   // no census reads this stack after the thread's function returned
        SceUID id;
        ~Gone() { thread_gone(id); }
    } gone{id};
    {
        std::lock_guard<std::mutex> l(g_threads_mutex);
        ThreadRec r;
        r.id = id;
        r.stack = t.stack;
        r.index = int(g_threads.size());
        r.sbase = sbase;
        r.sreal = sreal;
        r.painted = painted;
        r.capped = t.asked != 0;
        r.asked = t.asked;
        b3host::host_thread_start();   // the HostThread slot reads 0 on a new thread (else fatal)
        b3host::HostThread* h = b3host::host_thread();
        r.chain = h->chain;
        r.depth = &h->depth;
        if ((t.asked ? t.asked : t.stack) >= (std::size_t{16} << 20)) std::snprintf(r.label, sizeof r.label, "game");   // native_play's game thread
        g_threads.push_back(r);
        g_threads_changed.store(1);
    }
    if (const int pin = g_pin_game.load(); pin >= 1 && pin <= 3 && (t.asked ? t.asked : t.stack) >= (std::size_t{16} << 20))
        sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, pin_mask(pin - 1));
    else
        keep_off_game_core();   // every other thread (the renderer's per-tick effect jobs, guest threads) off the game's core
    return t.fn(t.arg);
}

}  // namespace

extern "C" int __real_pthread_create(pthread_t* th, const pthread_attr_t* attr, void* (*fn)(void*), void* arg);
extern "C" int __wrap_pthread_create(pthread_t* th, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
    std::size_t stack = 0;
    if (attr) pthread_attr_getstacksize(attr, &stack);
    // B3VITA_STACK_GUEST_KB / _GAME_KB / _1M_KB=<n> cap the stacks asked at 4 MB / 16 MB / 1 MB (n >= 256 and under the size
    // asked). The attribute is the caller's: set for this create and put back. Capped stacks are watched: past 3/4 ends the run.
    std::size_t cap = 0;
    if (attr && (stack == (std::size_t{4} << 20) || stack == (std::size_t{16} << 20) || stack == (std::size_t{1} << 20))) {
        const char* e = std::getenv(stack == (std::size_t{4} << 20)    ? "B3VITA_STACK_GUEST_KB"
                                    : stack == (std::size_t{1} << 20) ? "B3VITA_STACK_1M_KB"
                                                                       : "B3VITA_STACK_GAME_KB");
        // Defaults GUEST 512, GAME 1024, 1M 256 (KB); =0 as asked
        const long dflt = stack == (std::size_t{4} << 20) ? 512 : stack == (std::size_t{1} << 20) ? 256 : 1024;
        const long kb = e && *e ? std::atol(e) : dflt;
        if (kb >= 256 && (std::size_t(kb) << 10) < stack) cap = std::size_t(kb) << 10;
    }
    auto* t = new Tramp{fn, arg, cap ? cap : stack, cap ? stack : 0};
    if (cap) pthread_attr_setstacksize(const_cast<pthread_attr_t*>(attr), cap);
    const int e = __real_pthread_create(th, attr, trampoline, t);
    if (cap) pthread_attr_setstacksize(const_cast<pthread_attr_t*>(attr), stack);
    if (e != 0) delete t;
    return e;
}

// The calling thread's name in the meter's thread map ("th" lines: T<index>=<label>); a thread with none shows "?"
extern "C" void b3vita_thread_label(const char* label) {
    const SceUID id = sceKernelGetThreadId();
    std::lock_guard<std::mutex> l(g_threads_mutex);
    for (ThreadRec& r : g_threads)
        if (r.id == id) {
            std::snprintf(r.label, sizeof r.label, "%s", label ? label : "");
            g_threads_changed.store(1);
            return;
        }
}

// The calling thread's label into out; 1 when found. try_lock only (operator new may run on a thread holding the lock):
// busy or none -> "?", 0
extern "C" int b3vita_thread_label_self(char* out, unsigned cap) {
    if (!out || cap == 0) return 0;
    std::snprintf(out, cap, "?");
    if (!g_threads_mutex.try_lock()) return 0;
    const SceUID id = sceKernelGetThreadId();
    int found = 0;
    for (const ThreadRec& r : g_threads)
        if (r.id == id && r.alive && r.label[0]) {
            std::snprintf(out, cap, "%s", r.label);
            found = 1;
        }
    g_threads_mutex.unlock();
    return found;
}

namespace {

// ---- The run log written by a thread (B3VITA_LOG_ASYNC, default 1) -----------------------------------------------
// stdout / stderr's write hooks append to a memory buffer; a writer thread writes the batch every 20 ms (sooner when half
// full), so a slow card write no longer stalls the printing thread. Same bytes in the same order; exits drain it.
struct AsyncLog {
    SceUID fd = -1;
    SceUID sema = -1;
    std::mutex m;    // the front buffer
    std::mutex io;   // a batch being written (the drain at exit waits for it: the order kept)
    std::vector<char> front, back;
    std::atomic<bool> stop{false};
    std::uint64_t writes = 0, bytes = 0, write_us = 0, longest_us = 0, waits = 0;
    static constexpr std::size_t kCap = 512u << 10;
    void write_batch() {   // under io
        {
            std::lock_guard<std::mutex> l(m);
            front.swap(back);
        }
        if (back.empty()) return;
        const std::uint64_t t0 = std::uint64_t(sceKernelGetProcessTimeWide());
        std::size_t done = 0;
        for (int tries = 0; done < back.size() && tries < 8; ++tries) {
            const int n = sceIoWrite(fd, back.data() + done, SceSize(back.size() - done));
            if (n > 0) done += std::size_t(n);
        }
        const std::uint64_t dt = std::uint64_t(sceKernelGetProcessTimeWide()) - t0;
        ++writes;
        bytes += back.size();
        write_us += dt;
        longest_us = std::max(longest_us, dt);
        back.clear();
    }
    void drain() {
        if (fd < 0) return;
        std::lock_guard<std::mutex> l(io);
        write_batch();
    }
};
AsyncLog* g_alog = nullptr;

// "[vita] BOOT-T <ms> <milestone>": the process time at each step of the start, and after other parts' milestone lines
// in the first 90 s. Log only. B3VITA_BOOT_T=0: none.
std::uint64_t g_boot_ctor_us = 0;   // the first static constructor (init_priority 101: before every default one)
__attribute__((constructor(101))) void boot_ctor_stamp() { g_boot_ctor_us = std::uint64_t(sceKernelGetProcessTimeWide()); }
bool boot_t_on() {
    const char* e = std::getenv("B3VITA_BOOT_T");
    return !(e && *e == '0');
}
std::atomic<bool> g_boot_tap{false};
std::atomic<unsigned> g_boot_tap_once{0};
// the BOOT-T line for a log write that is one of the milestones' lines (0: none); `out` gets the line
std::size_t boot_tap(const char* b, std::size_t n, char* out, std::size_t cap) {
    if (n < 2 || b[n - 1] != '\n') return 0;   // whole lines only
    const std::uint64_t us = std::uint64_t(sceKernelGetProcessTimeWide());
    if (us > 90000000ull) {
        g_boot_tap.store(false, std::memory_order_relaxed);
        return 0;
    }
    const std::string_view s(b, n - 1);
    struct Tap { const char* pat; const char* name; bool once; };
    static const Tap kTaps[] = {
        {"[b3render] open:", "the game's renderer opened (native_play)", true},
        {"native functions; ELF", "the game's program ready (native_play)", true},
        {"native_play: VBlank 1: ", "the game's VBlank 1", true},
        {"loading screen up", "the game's first loading screen up (the game's side)", true},
        {"MPEG_PREWARM: the decoder's first-use checks and tables done", "the MPEG prewarm done", true},
        {"compiled at boot in", "the shader warm-up's boot queue done", true},
        {"BOOT-3 car scan done on a worker", "the car scan done (BOOT-3, on a worker)", true},
        {"BOOT-3 boot hold released", "the renderer's boot hold released (BOOT-3)", true},
        {"BOOT-3 boot frame:", "the boot frame kept / checked (BOOT-3)", true},
        {"a stall: the game thread fell", "a game stall (the line above)", false},
    };
    std::string name;
    if (const std::size_t at = s.find("[b3live] stage: "); at != std::string_view::npos) {
        name = "the renderer's stage: " + std::string(s.substr(at + 16));
    } else {
        for (std::size_t i = 0; i < sizeof kTaps / sizeof kTaps[0]; ++i) {
            if (s.find(kTaps[i].pat) == std::string_view::npos) continue;
            if (kTaps[i].once && (g_boot_tap_once.fetch_or(1u << i, std::memory_order_relaxed) & (1u << i))) return 0;
            name = kTaps[i].name;
            break;
        }
    }
    if (name.empty()) return 0;
    const int k = std::snprintf(out, cap, "[vita] BOOT-T %llu %s\n", static_cast<unsigned long long>(us / 1000u), name.c_str());
    return k > 0 ? std::min(std::size_t(k), cap - 1) : 0;
}

_READ_WRITE_RETURN_TYPE alog_write(struct _reent*, void*, const char* b, _READ_WRITE_BUFSIZE_TYPE n) {
    AsyncLog& a = *g_alog;
    if (n <= 0) return 0;
    char tap[192];
    const std::size_t tn = g_boot_tap.load(std::memory_order_relaxed) ? boot_tap(b, std::size_t(n), tap, sizeof tap) : 0;
    for (int spins = 0;; ++spins) {
        {
            std::lock_guard<std::mutex> l(a.m);
            if (a.front.size() + std::size_t(n) <= AsyncLog::kCap || a.front.empty() || spins >= 200) {
                const bool half = a.front.size() < AsyncLog::kCap / 2 && a.front.size() + std::size_t(n) >= AsyncLog::kCap / 2;
                a.front.insert(a.front.end(), b, b + n);
                if (tn) a.front.insert(a.front.end(), tap, tap + tn);   // right after its line
                if (spins) ++a.waits;
                if (half) sceKernelSignalSema(a.sema, 1);
                return n;
            }
        }
        sceKernelSignalSema(a.sema, 1);   // full: the writer takes it (the bytes are never dropped)
        sceKernelDelayThread(1000);
    }
}

int alog_thread(SceSize, void*) {
    AsyncLog& a = *g_alog;
    while (!a.stop.load()) {
        SceUInt timeout = 20000;
        sceKernelWaitSema(a.sema, 1, &timeout);
        std::lock_guard<std::mutex> l(a.io);
        a.write_batch();
    }
    return 0;
}

// Every fatal end (std::terminate, abort, the MEM-GUARD / STACK-GUARD exits, native_play's error) writes
// logs/last_crash.txt and the same line straight into the run log. The next start prints the note, keeps it as
// crash_note_<k>.txt and saves the crashed run's log (k 1..3). Synchronous sceIo only, no heap.
char g_crash_log_name[160] = "";
char g_crash_eboot[64] = "unknown";
std::atomic<int> g_crash_noted{0};
void crash_note(const char* kind, const char* text) {
    if (g_crash_noted.fetch_add(1) != 0) return;
    char t[700];
    std::snprintf(t, sizeof t, "%s", text ? text : "");
    for (std::size_t n = std::strlen(t); n > 0 && (t[n - 1] == '\n' || t[n - 1] == '\r'); --n) t[n - 1] = 0;
    SceDateTime dt{};
    sceRtcGetCurrentClockLocalTime(&dt);
    char note[1200];
    const int n = std::snprintf(note, sizeof note,
                                "Burnout 3 Vita: the last run stopped: %s\nwhen: %04d-%02d-%02d %02d:%02d:%02d\nbuild: %s (eboot %s)\nrun log: %s\n%s\n",
                                kind, int(dt.year), int(dt.month), int(dt.day), int(dt.hour), int(dt.minute), int(dt.second),
                                b3port::version(), g_crash_eboot, g_crash_log_name[0] ? g_crash_log_name : "(none yet)", t);
    if (n <= 0) return;
    const SceUID f = sceIoOpen("ux0:data/burnout3/logs/last_crash.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (f >= 0) {
        sceIoWrite(f, note, SceSize(std::min(n, int(sizeof note) - 1)));
        sceIoClose(f);
    }
    if (g_crash_log_name[0]) {
        char line[900];
        const int m = std::snprintf(line, sizeof line, "[vita] CRASH-NOTE %s: %s (logs/last_crash.txt written)\n", kind, t);
        const SceUID g = sceIoOpen(g_crash_log_name, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
        if (g >= 0) {
            if (m > 0) sceIoWrite(g, line, SceSize(std::min(m, int(sizeof line) - 1)));
            sceIoSyncByFd(g, 0);
            sceIoClose(g);
        }
    }
}

void alog_drain_signal(int sig) {
    if (sig == SIGABRT) crash_note("abort() (SIGABRT)", "the process called abort(); the run log's last lines say why");
    if (g_alog) g_alog->drain();
    // The process ends here (after abort the app could hang with a frozen picture)
    if (sig == SIGABRT) {
        if (g_alog) sceIoSyncByFd(g_alog->fd, 0);
        sceKernelExitProcess(6);
    }
}

// After the log is opened and the env applied (B3VITA_LOG_ASYNC=0: each write on its own thread)
void alog_start(const char* logname) {
    const char* e = std::getenv("B3VITA_LOG_ASYNC");
    if (e && *e == '0') {
        std::printf("[vita] WP-P run log (B3VITA_LOG_ASYNC 0): written by the printing thread\n");
        return;
    }
    std::fflush(stdout);
    auto* a = new AsyncLog;
    a->fd = sceIoOpen(logname, SCE_O_WRONLY | SCE_O_APPEND, 0666);
    a->sema = sceKernelCreateSema("b3log", 0, 0, 1, nullptr);
    if (a->fd < 0 || a->sema < 0) {
        std::printf("[vita] WP-P run log: no writer thread (open 0x%08X, sema 0x%08X): written by the printing thread\n",
                    unsigned(a->fd), unsigned(a->sema));
        return;
    }
    a->front.reserve(AsyncLog::kCap);
    a->back.reserve(AsyncLog::kCap);
    const SceUID th = sceKernelCreateThread("b3log", alog_thread, 0x48, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, nullptr);
    if (th < 0) {
        std::printf("[vita] WP-P run log: no writer thread (0x%08X): written by the printing thread\n", unsigned(th));
        return;
    }
    g_alog = a;
    std::fflush(stderr);
    stdout->_write = alog_write;   // newlib: the FILE objects are global (_REENT_GLOBAL_STDIO_STREAMS), shared by threads
    stderr->_write = alog_write;
    sceKernelStartThread(th, 0, nullptr);
    std::atexit([] { alog_drain_signal(0); });
    std::signal(SIGABRT, alog_drain_signal);
    g_boot_tap.store(boot_t_on(), std::memory_order_relaxed);   // the other parts' milestone lines (the first 90 s)
    std::printf("[vita] WP-P run log (B3VITA_LOG_ASYNC 1): stdout and stderr through a writer thread (core 2, every 20 ms)\n");
}

// The end: what the writes cost
void alog_end() {
    if (!g_alog) return;
    std::fflush(stdout);
    g_alog->drain();
    AsyncLog& a = *g_alog;
    std::printf("[vita] WP-P run log writer: %llu writes, %llu KB, %.1f ms in all, the longest %.1f ms; %llu prints waited for room\n",
                static_cast<unsigned long long>(a.writes), static_cast<unsigned long long>(a.bytes >> 10), double(a.write_us) / 1000.0,
                double(a.longest_us) / 1000.0, static_cast<unsigned long long>(a.waits));
    std::fflush(stdout);
    g_alog->drain();
}

// std::terminate's handler names the thread, the exception and the heap state, flushes both streams, drains the run
// log's writer and syncs the file, then aborts
[[noreturn]] void own_terminate() {
    static std::atomic<int> entered{0};
    if (entered.fetch_add(1) == 0) {
        const SceUID id = sceKernelGetThreadId();
        char label[24] = "?";
        if (g_threads_mutex.try_lock()) {   // (not waited for: the dying thread may hold it)
            for (const ThreadRec& r : g_threads)
                if (r.id == id && r.label[0]) std::snprintf(label, sizeof label, "%s", r.label);
            g_threads_mutex.unlock();
        }
        SceKernelThreadInfo ti{};
        ti.size = sizeof ti;
        const char* kname = sceKernelGetThreadInfo(id, &ti) >= 0 ? ti.name : "?";
        const char* type = "no exception (std::terminate called directly)";
        char what[160] = "";
        if (std::exception_ptr ep = std::current_exception()) {
            try {
                std::rethrow_exception(ep);
            } catch (const std::bad_alloc& e) {
                type = "std::bad_alloc";
                std::snprintf(what, sizeof what, "%s", e.what());
            } catch (const std::exception& e) {
                type = "std::exception";
                std::snprintf(what, sizeof what, "%s", e.what());
            } catch (...) {
                type = "an exception of an unknown type";
            }
        }
        struct mallinfo mi = mallinfo();
        SceKernelFreeMemorySizeInfo fm{};
        fm.size = sizeof fm;
        const int fu = sceKernelGetFreeMemorySize(&fm) >= 0 ? fm.size_user >> 10 : -1;
        char m[512];
        const int n = std::snprintf(m, sizeof m,
                                    "[vita] OWN-A2 std::terminate: thread 0x%08X (label %s, kernel name %s): %s%s%s%s; heap (B3_VITA_HEAP_MB %d): "
                                    "arena %d KB, in use %d KB, free inside %d KB, top releasable %d KB; user memory free %d KB; operator new "
                                    "failures %u; aborting\n",
                                    unsigned(id), label, kname, type, what[0] ? " (what: " : "", what, what[0] ? ")" : "", int(B3_VITA_HEAP_MB),
                                    int(mi.arena >> 10), int(mi.uordblks >> 10), int(mi.fordblks >> 10), int(mi.keepcost >> 10), fu,
                                    g_new_fails.load());
        std::fflush(stdout);
        if (n > 0) std::fwrite(m, 1, std::size_t(std::min(n, int(sizeof m) - 1)), stderr);
        std::fflush(stderr);
        crash_note("std::terminate (an uncaught exception)", m);
        if (g_alog) {
            g_alog->drain();
            sceIoSyncByFd(g_alog->fd, 0);
        }
    }
    sceKernelExitProcess(5);   // std::abort() left the app hung on the Vita; the note and the log are written
    std::abort();              // (not reached)
}

// ---- the heartbeat datagrams ----
int g_sock = -1;
SceNetSockaddrIn g_to{};
char g_tag[16] = "L000000";

void beat_open(const char* spec) {
    if (!spec || !*spec) return;
    const char* colon = std::strrchr(spec, ':');
    if (!colon || colon - spec > 15) return;
    char host[16] = {};
    std::memcpy(host, spec, std::size_t(colon - spec));
    const int port = std::atoi(colon + 1);
    if (port <= 0 || port > 65535) return;
    if (sceSysmoduleIsLoaded(SCE_SYSMODULE_NET) != 0 && sceSysmoduleLoadModule(SCE_SYSMODULE_NET) < 0) return;
    constexpr SceSize kPool = 1u << 20;
    const SceUID block = sceKernelAllocMemBlock("B3NBeatNet", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, kPool, nullptr);
    if (block < 0) return;
    void* base = nullptr;
    sceKernelGetMemBlockBase(block, &base);
    SceNetInitParam init{base, int(kPool), 0};
    if (sceNetInit(&init) < 0) { /* already up (EBUSY) or not: try the socket anyway */ }
    std::memset(&g_to, 0, sizeof g_to);
    g_to.sin_len = sizeof g_to;
    g_to.sin_family = SCE_NET_AF_INET;
    g_to.sin_port = sceNetHtons(static_cast<unsigned short>(port));
    if (sceNetInetPton(SCE_NET_AF_INET, host, &g_to.sin_addr) <= 0) return;
    const int s = sceNetSocket("B3NBeat", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, SCE_NET_IPPROTO_UDP);
    if (s < 0) return;
    int on = 1;
    sceNetSetsockopt(s, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &on, sizeof on);
    SceNetSockaddrIn local{};
    local.sin_len = sizeof local;
    local.sin_family = SCE_NET_AF_INET;
    local.sin_port = g_to.sin_port;   // the listener's keepalives come back to this port (the PC's firewall)
    if (sceNetBind(s, reinterpret_cast<SceNetSockaddr*>(&local), sizeof local) < 0) { sceNetSocketClose(s); return; }
    g_sock = s;
}

void beat(const char* fmt, ...) {
    if (g_sock < 0) return;
    char text[1200];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    char d[1300];
    const int m = std::snprintf(d, sizeof d, "%s %s", g_tag, text);
    if (m > 0) sceNetSendto(g_sock, d, unsigned(m < int(sizeof d) ? m : int(sizeof d) - 1), SCE_NET_MSG_DONTWAIT,
                            reinterpret_cast<const SceNetSockaddr*>(&g_to), sizeof g_to);
    // drain the listener's keepalives
    char sink[64];
    SceNetSockaddrIn from{};
    unsigned int fl = sizeof from;
    while (sceNetRecvfrom(g_sock, sink, sizeof sink, SCE_NET_MSG_DONTWAIT, reinterpret_cast<SceNetSockaddr*>(&from), &fl) > 0) fl = sizeof from;
}

// ---- files ----
bool write_file(const std::string& path, const void* data, std::size_t n) {
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return false;
    const int w = sceIoWrite(fd, data, n);
    sceIoClose(fd);
    return w == int(n);
}
std::string read_file(const std::string& path) {
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return {};
    std::string s;
    char buf[4096];
    for (int n; (n = sceIoRead(fd, buf, sizeof buf)) > 0;) s.append(buf, std::size_t(n));
    sceIoClose(fd);
    return s;
}

// The eboot's identity: its size and a hash of its first 64 KB (the SELF header's segment digests: every link differs).
// Not the file's time: a re-uploaded eboot goes on with its plan.
std::string eboot_id() {
    SceIoStat st{};
    if (sceIoGetstat("app0:eboot.bin", &st) < 0) return "unknown";
    std::uint64_t h = 0xCBF29CE484222325ull;
    const SceUID fd = sceIoOpen("app0:eboot.bin", SCE_O_RDONLY, 0);
    if (fd >= 0) {
        static std::uint8_t buf[65536];
        const int n = sceIoRead(fd, buf, sizeof buf);
        for (int i = 0; i < n; ++i) h = (h ^ buf[i]) * 0x100000001B3ull;
        sceIoClose(fd);
    }
    char b[96];
    std::snprintf(b, sizeof b, "%lld-%016llx", static_cast<long long>(st.st_size), static_cast<unsigned long long>(h));
    return b;
}

std::uint64_t now_us() {
    return b3live::clock_ns() / 1000u;   // (b3live/clock.h)
}

// ---- the meter ----
std::atomic<bool> g_meter_stop{false};
SceUID g_perf_fd = -1;
// B3VITA_CORESAMP=1: the core sampler on (set before the meter starts), its samples this heartbeat
bool g_coresamp_on = false;
// B3VITA_CORESAMP_US=<n> (default 1000): the sampler's sleep between samples, 200..100000 us
unsigned g_coresamp_us = 1000;
// B3VITA_CORESAMP_READY=1 (with B3VITA_CORESAMP=1): also count READY samples (runnable, waiting for a core), printed as
// "/r<n>" after the four core counts: tells preemption from a block
bool g_coresamp_ready = false;
// B3VITA_CORESAMP_CORES=<digits 0..3>: the sampler thread's own cores (b3live/core_mask.h's rule; a refusal is logged)
const char* g_coresamp_cores = nullptr;
int g_coresamp_cores_rc = 1;   // 1: not asked, 0: applied, <0: the kernel's refusal
std::atomic<std::uint32_t> g_cs_samples{0};
// B3VITA_PLAY_METER: the perf log's lines kept in memory and written every g_perf_batch_us (0: each line at once)
std::uint64_t g_perf_batch_us = 0;
std::uint64_t g_perf_last_us = 0;
std::string g_perf_buf;
std::mutex g_perf_mu;
void perf_flush_locked() {
    if (g_perf_fd >= 0 && !g_perf_buf.empty()) sceIoWrite(g_perf_fd, g_perf_buf.data(), g_perf_buf.size());
    g_perf_buf.clear();
}
void perf_write(const char* line) {
    if (g_perf_fd < 0) return;
    if (g_perf_batch_us == 0) {
        sceIoWrite(g_perf_fd, line, std::strlen(line));
        sceIoWrite(g_perf_fd, "\n", 1);
        return;
    }
    std::lock_guard<std::mutex> l(g_perf_mu);
    g_perf_buf += line;
    g_perf_buf += '\n';
    const std::uint64_t t = now_us();
    if (t - g_perf_last_us >= g_perf_batch_us || g_perf_buf.size() >= (std::size_t{64} << 10)) {
        perf_flush_locked();
        g_perf_last_us = t;
    }
}
// the perf log's end (the exits): what is held written first
void perf_close() {
    std::lock_guard<std::mutex> l(g_perf_mu);
    perf_flush_locked();
    if (g_perf_fd >= 0) sceIoClose(g_perf_fd);
    g_perf_fd = -1;
}

void meter_line(const char* line) {
    perf_write(line);
    beat("%s", line);
}

// ---- The memory census, the floor, the low-memory state, the stack guard ----------------------------------------
// Pools beside newlib's heap: user memory, CDRAM, the phycont pool. When user memory reaches 0 kernel allocations fail.
// B3VITA_MEM_CENSUS=1: "pools" / "stacks" / "gpu" lines at marks and every B3VITA_MEM_CENSUS_S seconds (default 30).
// B3VITA_MEM_FLOOR_MB=<n>: GPU blocks in user memory that would leave < n MB are refused; under n + 4 MB optional work stops.
extern "C" int b3vita_gpu_census(char* out, unsigned cap) __attribute__((weak));   // b3gfx_gxm.cpp
int mem_floor_mb() {
    static const int n = [] { const char* e = std::getenv("B3VITA_MEM_FLOOR_MB"); return e && *e ? std::clamp(std::atoi(e), 0, 64) : 0; }();
    return n;
}
std::atomic<int> g_mem_low{0};
std::mutex g_census_mu;
std::string g_census_mark;   // a census asked for (live.cpp), printed at the next heartbeat
long long user_free_bytes() {
    SceKernelFreeMemorySizeInfo fm{};
    fm.size = sizeof fm;
    return sceKernelGetFreeMemorySize(&fm) >= 0 ? (long long)fm.size_user : -1;
}
// newlib's heap walked under its own lock (no allocation): out[0] arena, [1] in use, [2] free inside, [3] free chunks,
// [4] top chunk, [5] largest free chunk, [6] headroom (unreached reserve + largest free), [7] 1 when the walk stopped
// at a chunk outside the heap. mallocr.c (SIZE_SZ 4): bin_at(i) = (char*)&av_[2 i + 2] - 8; top = bin_at(0)->fd.
struct HeapChunk { std::size_t prev_size, size; HeapChunk* fd; HeapChunk* bk; };
bool heap_walk(unsigned long long out[8]) {
    for (int k = 0; k < 8; ++k) out[k] = 0;
    const struct mallinfo mi = mallinfo();
    out[0] = (unsigned long long)mi.arena;
    out[1] = (unsigned long long)mi.uordblks;
    out[2] = (unsigned long long)mi.fordblks;
    std::size_t largest = 0, top = 0, chunks = 0;
    bool bad = false;
    __malloc_lock(_REENT);
    {
        const std::uintptr_t lo = reinterpret_cast<std::uintptr_t>(__malloc_sbrk_base);
        const std::uintptr_t hi = lo + std::uintptr_t(mi.arena);
        auto inside = [lo, hi](const void* c) {
            const std::uintptr_t a = reinterpret_cast<std::uintptr_t>(c);
            return lo != std::uintptr_t(-1) && a >= lo && a + sizeof(HeapChunk) <= hi;
        };
        auto bin = [](int i) { return reinterpret_cast<HeapChunk*>(reinterpret_cast<char*>(&__malloc_av_[2 * i + 2]) - 2 * sizeof(std::size_t)); };
        const HeapChunk* t = bin(0)->fd;
        if (t != bin(0) && inside(t)) {
            top = t->size & ~std::size_t(3);
            largest = top;
            ++chunks;
        }
        for (int i = 1; i < 128 && !bad; ++i) {
            HeapChunk* const b = bin(i);
            std::size_t n = 0;
            for (const HeapChunk* c = b->fd; c != b; c = c->fd) {
                if (!inside(c) || ++n > 200000) {
                    bad = true;
                    break;
                }
                largest = std::max(largest, c->size & ~std::size_t(3));
                ++chunks;
            }
        }
    }
    __malloc_unlock(_REENT);
    out[3] = chunks;
    out[4] = top;
    out[5] = largest;
    long long never = ((long long)B3_VITA_HEAP_MB << 20) - (long long)mi.arena;
    if (b3vita_top_stats) {   // the top region is not newlib's; its largest free extent serves the big blocks (vita_loadarena.cpp)
        unsigned long long region = 0, top_largest = 0;
        if (b3vita_top_stats(&region, &top_largest)) {
            never -= (long long)region;
            largest = std::max<unsigned long long>(largest, top_largest);
            out[5] = largest;
        }
    }
    out[6] = (unsigned long long)std::max(0ll, never + (long long)largest);
    out[7] = bad ? 1 : 0;
    return true;
}
// B3VITA_HEAP_FLOOR_MB=<n> (set but empty: 24): the heap is low while its headroom is under n MB; b3vita_mem_low then
// says low too and b3vita_heap_low refuses the movie's heap blocks
int heap_floor_mb() {
    static const int n = [] {
        const char* e = std::getenv("B3VITA_HEAP_FLOOR_MB");
        if (!e) return 0;
        if (!*e) return 24;
        return std::clamp(std::atoi(e), 0, 200);
    }();
    return n;
}
std::atomic<int> g_heap_low{0};
// B3VITA_MEM_CENSUS_PAGES=0: no census at each menu page
bool census_pages_on() {
    static const bool on = [] { const char* e = std::getenv("B3VITA_MEM_CENSUS_PAGES"); return !(e && *e == '0'); }();
    return on;
}
struct CensusState {
    bool on = false;
    int every_s = 30;
    double last_s = -1e9, last_page_s = -1e9;
    std::uint32_t page = 0, page_seen = 0, page_done = 0xFFFFFFFFu;
    int page_beats = 0;
    bool started = false;
    long long low_free = 1ll << 40;   // the lowest user free since the last census
    std::size_t arena_peak = 0;
    unsigned stack_trips = 0;
};
CensusState g_cs;
void census_out(const char* line) {
    perf_write(line);
    std::printf("%s\n", line);
}
// B3VITA_METER_SECTIONS: wall us between marks; no clock read when off (every lap 0)
struct SecStamp {
    std::uint64_t last = 0;
    SecStamp() {
        if (g_meter_sections) last = std::uint64_t(sceKernelGetProcessTimeWide());
    }
    std::uint32_t lap() {
        if (!g_meter_sections) return 0;
        const std::uint64_t t = std::uint64_t(sceKernelGetProcessTimeWide());
        const std::uint64_t d = t - last;
        last = t;
        return std::uint32_t(d);
    }
};
// the last mem1_beat's sections (the thread running its part 0 / 2 only): mallinfo, the stack guard (and the threads it
// read; 0: not due), the census
std::uint32_t g_sec_mi2 = 0, g_sec_stk = 0, g_sec_stkn = 0, g_sec_cen = 0;
// B3VITA_METER_QUIET: the hb line's mallinfo arena this beat (mallinfo once a beat)
std::size_t g_beat_arena = 0;
// B3VITA_METER_STACK_EVERY=<n> (default 8, 1..600; METER_QUIET only): in a race the stack guard runs every n-th beat
int g_meter_stack_every = 8;
unsigned g_race_beats = 0;
// A race on (PhaseMeter::race_now's test, read from guest RAM: state 5, a world up, 1..6 race cars); a torn read only
// moves one beat's stack check
bool race_now_ram() {
    const std::uint8_t* ram = b3host::detail::g_windows.ram;
    if (!ram || b3host::detail::g_windows.ram_size < 0x0064D3B4u) return false;
    auto rd = [ram](std::uint32_t a) {
        std::uint32_t x;
        std::memcpy(&x, ram + a, 4);
        return x;
    };
    const std::uint32_t ncars = rd(0x0064D37Cu);   // kCarCount (0x00522660 + 0x12AD1C)
    const bool world = (rd(0x0064D370u) | rd(0x0064D374u)) != 0;   // kWorldUp (0x00522660 + 0x12AD10)
    return std::int32_t(rd(0x0051BAD0u)) == 5 && world && ncars >= 1 && ncars <= 6 && rd(0x0064D388u) == 0x0064D3B0u;   // kState, kCarList == kCar0
}
// The copied record `c`'s entry still alive (the caller holds g_stack_mutex): matched by index, id and stack, since the
// kernel may reuse a UID for a new thread
bool rec_alive_locked(const ThreadRec& c) {
    std::lock_guard<std::mutex> l(g_threads_mutex);
    if (c.index < 0 || std::size_t(c.index) >= g_threads.size()) return false;
    const ThreadRec& g = g_threads[std::size_t(c.index)];
    return g.alive && g.id == c.id && g.sbase == c.sbase;
}
// stacks_read with short holds: records copied under g_threads_mutex, each stack read in 64 KB pieces under g_stack_mutex
// after its thread is seen alive; the same values as stacks_read
std::vector<ThreadRec> stacks_read_quiet(bool guard_only) {
    std::vector<ThreadRec> v;
    v.reserve(96);   // (allocated before the lock where it can)
    {
        std::lock_guard<std::mutex> l(g_threads_mutex);
        for (const ThreadRec& r : g_threads)
            if (r.alive && (!guard_only || (r.capped && r.painted))) v.push_back(r);
    }
    constexpr std::size_t kPiece = 16384;   // words (64 KB)
    for (ThreadRec& r : v) {
        if (!r.painted || !r.sbase || !r.sreal) continue;
        const std::uint32_t* p = reinterpret_cast<const std::uint32_t*>(r.sbase + 256u);
        const std::uint32_t* const e = reinterpret_cast<const std::uint32_t*>(r.sbase + std::min(r.sreal, guard_only ? r.sreal / 4 : r.sreal));
        bool first = true, gone = false;
        while (p < e) {
            std::lock_guard<std::mutex> s(g_stack_mutex);
            if (!rec_alive_locked(r)) {
                gone = true;
                break;
            }
            if (first) {
                first = false;
                SceKernelThreadInfo info{};
                info.size = sizeof info;
                if (sceKernelGetThreadInfo(r.id, &info) < 0 || reinterpret_cast<std::uintptr_t>(info.stack) != r.sbase) {
                    gone = true;
                    break;
                }
            }
            const std::uint32_t* const pe = std::size_t(e - p) > kPiece ? p + kPiece : e;
            while (p < pe && *p == kStackPaint) ++p;
            if (p < pe) break;
        }
        if (gone) {
            r.painted = false;   // (gone: not read)
            continue;
        }
        r.deepest = std::size_t(r.sbase + r.sreal - reinterpret_cast<std::uintptr_t>(p));
    }
    {
        std::lock_guard<std::mutex> l(g_threads_mutex);
        for (const ThreadRec& c : v)
            for (ThreadRec& r : g_threads)
                if (r.id == c.id && r.alive && c.painted) r.deepest = std::max(r.deepest, c.deepest);
    }
    return v;
}
// the painted stacks read (under g_stack_mutex: a thread ending waits); returns the records' copies with deepest set
std::vector<ThreadRec> stacks_read(bool guard_only) {
    if (g_meter_quiet) return stacks_read_quiet(guard_only);
    MwHold hold;   // g_stack_mutex / g_threads_mutex held below the game otherwise
    std::vector<ThreadRec> v;
    std::lock_guard<std::mutex> s(g_stack_mutex);
    {
        std::lock_guard<std::mutex> l(g_threads_mutex);
        for (const ThreadRec& r : g_threads)
            if (r.alive && (!guard_only || (r.capped && r.painted))) v.push_back(r);
    }
    for (ThreadRec& r : v) {
        if (!r.painted || !r.sbase || !r.sreal) continue;
        SceKernelThreadInfo info{};
        info.size = sizeof info;
        if (sceKernelGetThreadInfo(r.id, &info) < 0 || reinterpret_cast<std::uintptr_t>(info.stack) != r.sbase) {
            r.painted = false;   // (gone another way: not read)
            continue;
        }
        // the guard reads only the lowest quarter (a use past 3/4 shows there); the census the whole
        r.deepest = stack_used(r.sbase, r.sreal, guard_only ? r.sreal / 4 : r.sreal);
    }
    {
        std::lock_guard<std::mutex> l(g_threads_mutex);
        for (const ThreadRec& c : v)
            for (ThreadRec& r : g_threads)
                if (r.id == c.id && r.alive && c.painted) r.deepest = std::max(r.deepest, c.deepest);
    }
    return v;
}
void mem_census(const char* where, std::uint64_t v, double t_s) {
    char line[2600];
    SceKernelFreeMemorySizeInfo fm{};
    fm.size = sizeof fm;
    const bool fm_ok = sceKernelGetFreeMemorySize(&fm) >= 0;
    struct mallinfo mi;
    unsigned long long hf[8] = {};   // the heap's bins walked
    {
        MwHold hold;   // the heap's lock
        mi = mallinfo();
        heap_walk(hf);
    }
    g_cs.arena_peak = std::max(g_cs.arena_peak, std::size_t(mi.arena));
    const long long low = g_cs.low_free == (1ll << 40) ? (fm_ok ? (long long)fm.size_user : -1) : g_cs.low_free;
    const long long reserve = (long long)B3_VITA_HEAP_MB << 20;
    std::snprintf(line, sizeof line,
                  "[vita] MEM-1 census %s (VBlank %llu, t=%.1f) pools: user free %d KB (lowest since the last census %lld KB), CDRAM free %d KB, "
                  "phycont free %d KB | heap (B3_VITA_HEAP_MB %d): arena %d KB (peak %d KB), in use %d KB, free inside %d KB, top releasable %d KB, "
                  "never reached %lld KB | floor (B3VITA_MEM_FLOOR_MB) %d MB, low %d",
                  where, static_cast<unsigned long long>(v), t_s, fm_ok ? fm.size_user >> 10 : -1, low / 1024, fm_ok ? fm.size_cdram >> 10 : -1,
                  fm_ok ? fm.size_phycont >> 10 : -1, int(B3_VITA_HEAP_MB), int(mi.arena >> 10), int(g_cs.arena_peak >> 10), int(mi.uordblks >> 10),
                  int(mi.fordblks >> 10), int(mi.keepcost >> 10), (reserve - (long long)g_cs.arena_peak) / 1024, mem_floor_mb(), g_mem_low.load());
    {   // the holes (newlib's bins walked)
        const std::size_t at = std::strlen(line);
        std::snprintf(line + at, sizeof line - at,
                      " | heap holes: %llu free chunks, largest %llu KB (top %llu KB), never reached now %lld KB, headroom (never reached + "
                      "largest) %llu KB%s; heap floor (B3VITA_HEAP_FLOOR_MB) %d MB, heap low %d",
                      hf[3], hf[5] >> 10, hf[4] >> 10, (reserve - (long long)mi.arena) / 1024, hf[6] >> 10,
                      hf[7] ? " (walk stopped: a chunk outside the heap)" : "", heap_floor_mb(), g_heap_low.load());
    }
    census_out(line);
    // stacks by the size the kernel made (the size asked when capped): count, total, the deepest use when painted
    {
        const std::vector<ThreadRec> st = stacks_read(false);
        struct Group { std::size_t size = 0; int n = 0, painted = 0, capped = 0; std::size_t deepest = 0; };
        std::vector<Group> gs;
        std::size_t total = 0;
        int alive = 0;
        for (const ThreadRec& r : st) {
            const std::size_t sz = r.sreal ? r.sreal : r.stack;
            total += sz;
            ++alive;
            auto it = std::find_if(gs.begin(), gs.end(), [&](const Group& g) { return g.size == sz; });
            if (it == gs.end()) {
                gs.push_back(Group{});
                it = gs.end() - 1;
                it->size = sz;
            }
            ++it->n;
            if (r.capped) ++it->capped;
            if (r.painted) {
                ++it->painted;
                it->deepest = std::max(it->deepest, r.deepest);
            }
        }
        std::sort(gs.begin(), gs.end(), [](const Group& a, const Group& b) { return a.size > b.size; });
        int n = std::snprintf(line, sizeof line, "[vita] MEM-1 census %s stacks: %d threads made through the wrap, %u KB:", where, alive,
                              unsigned(total >> 10));
        for (const Group& g : gs) {
            if (n >= int(sizeof line) - 120) break;
            n += std::snprintf(line + n, sizeof line - std::size_t(n), " %u KB x%d", unsigned(g.size >> 10), g.n);
            if (g.capped) n += std::snprintf(line + n, sizeof line - std::size_t(n), " (%d capped)", g.capped);
            if (g.painted) n += std::snprintf(line + n, sizeof line - std::size_t(n), " deepest %u KB (%d painted)", unsigned(g.deepest >> 10), g.painted);
            n += std::snprintf(line + n, sizeof line - std::size_t(n), ";");
        }
        for (const ThreadRec& r : st)
            if (r.painted && r.sreal && r.deepest * 4 > r.sreal * 3 && n < int(sizeof line) - 80)
                n += std::snprintf(line + n, sizeof line - std::size_t(n), " PAST 3/4: T%d %s %u of %u KB;", r.index, r.label[0] ? r.label : "?",
                                   unsigned(r.deepest >> 10), unsigned(r.sreal >> 10));
        census_out(line);
    }
    if (b3vita_gpu_census) {
        int n = std::snprintf(line, sizeof line, "[vita] MEM-1 census %s gpu: ", where);
        if (n > 0 && n < int(sizeof line)) {
            MwHold hold;   // the arena's / zc's locks
            b3vita_gpu_census(line + n, unsigned(sizeof line - std::size_t(n)));
        }
        census_out(line);
    }
    if (b3vita_new_census) {   // the overflow memblocks and the tracker's biggest sites (nothing when both are off)
        const int n = std::snprintf(line, sizeof line, "[vita] MEM-1 census %s new: ", where);
        bool any = false;
        if (n > 0 && n < int(sizeof line)) {
            MwHold hold;   // (its lock is taken by the game's big new / delete: held below the game otherwise)
            any = b3vita_new_census(line + n, unsigned(sizeof line - std::size_t(n))) != 0;
        }
        if (any) census_out(line);
    }
    g_cs.low_free = 1ll << 40;
    g_cs.last_s = t_s;
}
void mem_census_init() {
    const char* e = std::getenv("B3VITA_MEM_CENSUS");
    g_cs.on = e && *e == '1';
    const char* s = std::getenv("B3VITA_MEM_CENSUS_S");
    if (s && *s) g_cs.every_s = std::max(0, std::atoi(s));
}
void mem_low_line(long long fu, int fl, int low) {
    char l[200];
    std::snprintf(l, sizeof l, "[vita] MEM-1 low memory %s (user free %lld KB, floor %d MB + 4): %s", low ? "ON" : "off", fu / 1024, fl,
                  low ? "idle movie blocks given back at once, the showroom's worker skipped" : "as before");
    census_out(l);
}
// B3VITA_METER_LIGHT: a low-memory change the meter saw ((user free << 1) | low; -1: none), printed by the worker
// (census_out takes g_perf_mu, which the worker may hold below the game)
std::atomic<long long> g_mem_low_note{-1};
// Once a heartbeat: the low-memory state, the lowest free, the stack guard, the census's triggers. part 0: all of it;
// with B3VITA_METER_LIGHT, 1 the low-memory state only (the meter, 0x40), 2 the rest (its worker, below the game)
void mem1_beat(std::uint64_t v, double t_s, int part) {
    const long long fu = user_free_bytes();
    SecStamp ss;   // (B3VITA_METER_SECTIONS)
    if (part != 1) {
        g_sec_mi2 = g_sec_stk = g_sec_stkn = g_sec_cen = 0;
        if (fu >= 0) g_cs.low_free = std::min(g_cs.low_free, fu);
        if (g_meter_quiet && part == 2) {   // the hb line's mallinfo of this beat (mallinfo once a beat)
            g_cs.arena_peak = std::max(g_cs.arena_peak, g_beat_arena);
        } else {
            MwHold hold;   // the heap's lock
            struct mallinfo mi = mallinfo();
            g_cs.arena_peak = std::max(g_cs.arena_peak, std::size_t(mi.arena));
        }
        g_sec_mi2 = ss.lap();
    }
    if (const int hfl = heap_floor_mb(); hfl > 0 && part != 1) {   // the heap's headroom against its floor
        unsigned long long hf[8] = {};
        {
            MwHold hold;   // (the heap's lock)
            heap_walk(hf);
        }
        const int hlow = hf[6] < ((unsigned long long)hfl << 20) ? 1 : 0;
        if (hlow != g_heap_low.exchange(hlow)) {
            char l[480];
            std::snprintf(l, sizeof l,
                          "[vita] MEM-1 heap low %s (MEM-PLAN F5: headroom %llu KB = never reached %lld KB + the largest free chunk %llu KB; "
                          "floor B3VITA_HEAP_FLOOR_MB %d MB; arena %llu KB, in use %llu KB): %s",
                          hlow ? "ON" : "off", hf[6] >> 10, (((long long)B3_VITA_HEAP_MB << 20) - (long long)hf[0]) / 1024, hf[5] >> 10, hfl,
                          hf[0] >> 10, hf[1] >> 10,
                          hlow ? "idle movie blocks given back at once, no movie heap blocks, the showroom's worker skipped" : "as before");
            census_out(l);
        }
    }
    if (const int fl = mem_floor_mb(); fl > 0 && fu >= 0 && part != 2) {
        const int low = fu < ((long long)(fl + 4) << 20) ? 1 : 0;
        if (low != g_mem_low.exchange(low)) {
            if (part == 1) g_mem_low_note.store((fu << 1) | low);
            else mem_low_line(fu, fl, low);
        }
    }
    if (part == 1) return;
    if (part == 2) {
        const long long note = g_mem_low_note.exchange(-1);
        if (note >= 0) mem_low_line(note >> 1, mem_floor_mb(), int(note & 1));
    }
    // B3VITA_METER_QUIET: in a race the stack guard every B3VITA_METER_STACK_EVERY-th beat; elsewhere every beat
    bool stack_due = true;
    if (g_meter_quiet) {
        if (race_now_ram()) stack_due = g_race_beats++ % unsigned(g_meter_stack_every) == 0;
        else g_race_beats = 0;
    }
    bool any_capped = false;
    if (stack_due) {
        MwHold hold;
        std::lock_guard<std::mutex> l(g_threads_mutex);
        for (const ThreadRec& r : g_threads) any_capped = any_capped || (r.alive && r.capped && r.painted);
    }
    if (any_capped) {   // the stack guard: a capped stack used past 3/4 ends the run (exit 4) before it overflows
        const std::vector<ThreadRec> guard_st = stacks_read(true);
        g_sec_stkn = std::uint32_t(guard_st.size());
        for (const ThreadRec& r : guard_st) {
            if (!r.painted || r.deepest * 4 <= r.sreal * 3) continue;
            char gl[300];
            std::snprintf(gl, sizeof gl, "[vita] MEM-1 STACK-GUARD (B3VITA_STACK_%s_KB): T%d %s used %u of its %u KB (asked %u KB) at VBlank %llu: the "
                          "run ends here (exit 4) before the stack can overflow", r.asked == (std::size_t{16} << 20) ? "GAME" : r.asked == (std::size_t{1} << 20) ? "1M" : "GUEST", r.index,
                          r.label[0] ? r.label : "?", unsigned(r.deepest >> 10), unsigned(r.sreal >> 10), unsigned(r.asked >> 10),
                          static_cast<unsigned long long>(v));
            census_out(gl);
            crash_note("STACK-GUARD (a thread's stack nearly full)", gl);
            if (g_cs.on) mem_census("stack-guard", v, t_s);
            beat("[exit] STACK-GUARD: T%d used %u of %u KB, VBlank %llu", r.index, unsigned(r.deepest >> 10), unsigned(r.sreal >> 10),
                 static_cast<unsigned long long>(v));
            perf_close();
            sceKernelExitProcess(4);
        }
    }
    g_sec_stk = ss.lap();
    if (!g_cs.on) return;
    struct CenLap {   // (every return below: the census's time)
        SecStamp& ss;
        ~CenLap() { g_sec_cen = ss.lap(); }
    } cen_lap{ss};
    std::string mark;
    {
        MwHold hold;   // g_census_mu: live.cpp's b3vita_mem_census_mark
        std::lock_guard<std::mutex> l(g_census_mu);
        mark.swap(g_census_mark);
    }
    const std::uint8_t* ram = b3host::detail::g_windows.ram;
    const bool game_up = ram && b3host::detail::g_windows.ram_size > 0x01E90434u;
    if (!mark.empty()) {
        mem_census(mark.c_str(), v, t_s);
        return;
    }
    if (game_up && !g_cs.started) {
        g_cs.started = true;
        mem_census("start", v, t_s);
        return;
    }
    if (game_up && census_pages_on()) {   // the menu's current page (fast_load.h kMenuCurrentPage), read only
        std::uint32_t page = 0;
        std::memcpy(&page, ram + 0x01E90430u, 4);
        if (page != g_cs.page_seen) {
            g_cs.page_seen = page;
            g_cs.page_beats = 0;
        } else if (++g_cs.page_beats == 2 && page != g_cs.page_done && t_s - g_cs.last_page_s >= 5.0) {
            g_cs.page_done = page;
            g_cs.last_page_s = t_s;
            char w[48];
            std::snprintf(w, sizeof w, "menu page %08X", unsigned(page));
            mem_census(w, v, t_s);
            return;
        }
    }
    if (g_cs.every_s > 0 && t_s - g_cs.last_s >= g_cs.every_s) {
        char w[48];
        std::snprintf(w, sizeof w, "every %d s", g_cs.every_s);
        mem_census(w, v, t_s);
    }
}
}  // namespace

// The floor's verdict for a GPU block of `bytes` in user memory (b3gfx_gxm.cpp): 1 = room (or no floor)
extern "C" int b3vita_mem_room(unsigned bytes) {
    const int fl = mem_floor_mb();
    if (fl <= 0) return 1;
    const long long fu = user_free_bytes();
    return fu < 0 || fu - (long long)bytes >= ((long long)fl << 20) ? 1 : 0;
}
// The low-memory state (the last heartbeat under the floor + 4 MB; never with no floor), or the heap's headroom under
// B3VITA_HEAP_FLOOR_MB (only with that set)
extern "C" int b3vita_mem_low() { return g_mem_low.load(std::memory_order_relaxed) || g_heap_low.load(std::memory_order_relaxed) ? 1 : 0; }
// The heap-low state alone (b3gfx_gxm.cpp zc::get: no heap block then)
extern "C" int b3vita_heap_low() { return g_heap_low.load(std::memory_order_relaxed); }
// newlib's heap walked (see heap_walk)
extern "C" int b3vita_heap_frag(unsigned long long* out) { return out && heap_walk(out) ? 1 : 0; }
// A census asked for at the next heartbeat (live.cpp: a route's load and its end); nothing without the census
extern "C" void b3vita_mem_census_mark(const char* where) {
    std::lock_guard<std::mutex> l(g_census_mu);
    if (g_census_mark.empty()) g_census_mark = where ? where : "mark";
    else if (g_census_mark.size() < 160) g_census_mark += std::string(" + ") + (where ? where : "mark");
}

namespace {

// The thread map, "th t=<s> T<index>=<label>/<stack MB>M/p<priority hex>/a<affinity hex>", when a thread is registered
// or labelled and every 10 s. The "hb" line ends with each core's idle ms this second ("idle=c0/c1/c2/c3").
struct QuietRec {
    SceUID id;
    int index;
    std::size_t stack;
    std::uint64_t last_us;
    char label[24];
};
std::vector<QuietRec>& quiet_recs() {
    static std::vector<QuietRec> q;   // (the worker's own; kept: no allocation once grown)
    return q;
}
void quiet_copy() {
    std::vector<QuietRec>& q = quiet_recs();
    q.clear();
    if (q.capacity() < 128) q.reserve(128);
    std::lock_guard<std::mutex> l(g_threads_mutex);
    for (const ThreadRec& r : g_threads) {
        QuietRec c;
        c.id = r.id;
        c.index = r.index;
        c.stack = r.stack;
        c.last_us = r.last_us;
        std::memcpy(c.label, r.label, sizeof c.label);
        q.push_back(c);
    }
}
void threads_line(double t_s) {
    char line[1100];
    int n = std::snprintf(line, sizeof line, "th t=%.1f", t_s);
    if (g_meter_quiet) {
        quiet_copy();
        for (const QuietRec& r : quiet_recs()) {
            SceKernelThreadInfo info{};
            info.size = sizeof info;
            if (sceKernelGetThreadInfo(r.id, &info) < 0 || n >= int(sizeof line) - 64) continue;
            n += std::snprintf(line + n, sizeof line - std::size_t(n), " T%d=%s/%uM/p%X/a%X", r.index, r.label[0] ? r.label : "?",
                               unsigned(r.stack >> 20), unsigned(info.currentPriority), unsigned(info.currentCpuAffinityMask));
        }
        meter_line(line);
        return;
    }
    MwHold hold;   // g_threads_mutex (held to the end, the line's write included)
    std::lock_guard<std::mutex> l(g_threads_mutex);
    for (const ThreadRec& r : g_threads) {
        SceKernelThreadInfo info{};
        info.size = sizeof info;
        if (sceKernelGetThreadInfo(r.id, &info) < 0 || n >= int(sizeof line) - 64) continue;
        n += std::snprintf(line + n, sizeof line - std::size_t(n), " T%d=%s/%uM/p%X/a%X", r.index, r.label[0] ? r.label : "?",
                           unsigned(r.stack >> 20), unsigned(info.currentPriority), unsigned(info.currentCpuAffinityMask));
    }
    meter_line(line);
}

// B3VITA_METER_LIGHT=1: the meter thread (0x40) keeps only the power tick, the clock / VBlank / poll reads, the MEM-GUARD
// and the low-memory state, and hands the rest to a worker "meterw" at B3VITA_METER_LIGHT_PRIO (default 168, below the
// game). A worker 20 s late gets one "late" datagram from the meter. Perf log lines are written every 10 s.
int g_meter_light = 0;
struct MeterState {
    std::uint64_t t0 = 0, last_t = 0, last_v = 0, last_p = 0, last_th = 0;
    std::uint64_t idle0[4] = {};
    bool idle_ok = false;
    std::int64_t drift_max = 0;   // |steady_clock - clock_ns| at the 10 s checks, the most
    // B3VITA_METER_SECTIONS: the last beat's sections after its hb line (us)
    std::uint32_t sec_wr = 0, sec_guard = 0, sec_mem1 = 0, sec_th = 0;
};
// B3VITA_METER_SECTIONS (light / quiet): the meter's own 0x40 part of its last beat, us
std::atomic<std::uint32_t> g_sec_hi{0};
// The guard's last line and the perf log's end without a long wait on g_perf_mu (the worker may hold it through a card
// write): 20 tries 10 ms apart, then exit without the file's tail
void perf_close_soon(const char* line) {
    std::unique_lock<std::mutex> l(g_perf_mu, std::try_to_lock);
    for (int k = 0; k < 20 && !l.owns_lock(); ++k) {
        sceKernelDelayThread(10000);
        l.try_lock();
    }
    if (!l.owns_lock() || g_perf_fd < 0) return;
    g_perf_buf += line;
    g_perf_buf += '\n';
    perf_flush_locked();
    sceIoClose(g_perf_fd);
    g_perf_fd = -1;
}
// the hb line (cs / pw on it when on): per-thread CPU ms, the counters, idle, heap / free / arena
void meter_hb_line(MeterState& st, std::uint64_t t, std::uint64_t v, std::uint64_t p) {
    SecStamp ss;   // (B3VITA_METER_SECTIONS)
    std::uint32_t sec_thr = 0, sec_cnt = 0, sec_mi = 0, sec_mem = 0, sec_ext = 0;
    const double dt = double(t - st.last_t) / 1e6;
    char line[1100];
    int n = std::snprintf(line, sizeof line, "hb t=%.1f v=%llu p=%llu dv=%llu dp=%llu wall=%.3f", double(t - st.t0) / 1e6,
                          static_cast<unsigned long long>(v), static_cast<unsigned long long>(p),
                          static_cast<unsigned long long>(v - st.last_v), static_cast<unsigned long long>(p - st.last_p), dt);
    // Per thread: index:stackMB:cpu-ms-this-interval@core. The lock is scoped to this loop: threads_line below takes the same
    // mutex (holding it there deadlocked the meter and every later pthread_create)
    if (g_meter_quiet) {   // the same list, the kernel asked outside the lock (quiet_copy)
        quiet_copy();
        std::vector<QuietRec>& q = quiet_recs();
        for (QuietRec& r : q) {
            SceKernelThreadInfo info{};
            info.size = sizeof info;
            if (sceKernelGetThreadInfo(r.id, &info) < 0) {
                r.id = -1;   // (not written back)
                continue;
            }
            const std::uint64_t us = info.runClocks;
            const std::uint64_t d = us - r.last_us;
            r.last_us = us;
            if (d < 1000 || n >= int(sizeof line) - 40) continue;   // under 1 ms this second: not listed
            n += std::snprintf(line + n, sizeof line - std::size_t(n), " T%d/%uM=%.0f@%d", r.index, unsigned(r.stack >> 20),
                               double(d) / 1000.0, info.lastExecutedCpuId);
        }
        std::lock_guard<std::mutex> l(g_threads_mutex);
        for (const QuietRec& r : q) {
            if (r.id < 0 || r.index < 0 || std::size_t(r.index) >= g_threads.size()) continue;
            ThreadRec& g = g_threads[std::size_t(r.index)];
            if (g.id != r.id) continue;
            const std::uint64_t d = r.last_us - g.last_us;
            g.last_us = r.last_us;
            g.cs_hot = d >= 1000;   // (B3VITA_CORESAMP)
        }
    } else {
        MwHold hold;   // g_threads_mutex
        std::lock_guard<std::mutex> l(g_threads_mutex);
        for (ThreadRec& r : g_threads) {
            SceKernelThreadInfo info{};
            info.size = sizeof info;
            if (sceKernelGetThreadInfo(r.id, &info) < 0) continue;
            const std::uint64_t us = info.runClocks;
            const std::uint64_t d = us - r.last_us;
            r.last_us = us;
            r.cs_hot = d >= 1000;   // (B3VITA_CORESAMP): the sampler asks about this thread next heartbeat
            if (d < 1000 || n >= int(sizeof line) - 40) continue;   // under 1 ms this second: not listed
            n += std::snprintf(line + n, sizeof line - std::size_t(n), " T%d/%uM=%.0f@%d", r.index, unsigned(r.stack >> 20),
                               double(d) / 1000.0, info.lastExecutedCpuId);
        }
    }
    sec_thr = ss.lap();
    // ptr_arg bounce windows opened (b3host/call.h PtrArg: each copies a host object onto the guest stack, with heap
    // copies and a mutex per open in this build): their count this interval
    {
        std::uint64_t opens = 0;
        for (const auto& b : b3host::detail::bounce_sites()) opens += b.opens;
        static std::uint64_t last_opens = 0;
        if (n < int(sizeof line) - 40)
            n += std::snprintf(line + n, sizeof line - std::size_t(n), " bo=%llu", static_cast<unsigned long long>(opens - last_opens));
        last_opens = opens;
    }
    {   // VU0 micro programs this interval: launches and pairs
        static std::uint64_t last_l = 0, last_p = 0;
        const std::uint64_t l = b3native::g_vu0_launches, pr = b3native::g_vu0_pairs;
        if (n < int(sizeof line) - 40)
            n += std::snprintf(line + n, sizeof line - std::size_t(n), " vu=%llu/%llu", static_cast<unsigned long long>(l - last_l),
                               static_cast<unsigned long long>(pr - last_p));
        last_l = l;
        last_p = pr;
    }
    {   // calls between native functions (dispatch: call_guest / guest_fn), this interval
        const std::uint64_t calls = b3host::total_nested_calls();
        static std::uint64_t last_calls = 0;
        if (n < int(sizeof line) - 40)
            n += std::snprintf(line + n, sizeof line - std::size_t(n), " nc=%llu", static_cast<unsigned long long>(calls - last_calls));
        last_calls = calls;
    }
    if (st.idle_ok && n < int(sizeof line) - 60) {   // each core's idle ms this interval
        SceKernelSystemInfo si{};
        si.size = sizeof si;
        if (sceKernelGetSystemInfo(&si) >= 0) {
            std::uint64_t d[4];
            for (int c = 0; c < 4; ++c) {
                d[c] = si.cpuInfo[c].idleClock - st.idle0[c];
                st.idle0[c] = si.cpuInfo[c].idleClock;
            }
            n += std::snprintf(line + n, sizeof line - std::size_t(n), " idle=%.0f/%.0f/%.0f/%.0f", double(d[0]) / 1000.0,
                               double(d[1]) / 1000.0, double(d[2]) / 1000.0, double(d[3]) / 1000.0);
        }
    }
    sec_cnt = ss.lap();
    struct mallinfo mi;
    {
        MwHold hold;   // the heap's lock
        mi = mallinfo();
    }
    g_beat_arena = std::size_t(mi.arena);   // (METER_QUIET: mem1_beat's part 2 uses it)
    sec_mi = ss.lap();
    if (n < int(sizeof line) - 40) {
        SceKernelFreeMemorySizeInfo fm{};   // the user memory left beside the heap (thread stacks, GXM)
        fm.size = sizeof fm;
        const int fu = sceKernelGetFreeMemorySize(&fm) >= 0 ? fm.size_user >> 20 : -1;
        b3live::playlog::note_mem(fu, int(mi.uordblks >> 20));   // (B3VITA_PLAYLOG's lines; two stores)
        if (g_playlog_power.load(std::memory_order_relaxed)) {   // B3VITA_PLAYLOG: the clocks / battery every 5th beat (read only)
            static unsigned pl_beats = 0;
            if (pl_beats++ % 5 == 0) {
                b3live::playlog::Shared& pls = b3live::playlog::shared();
                pls.arm.store(scePowerGetArmClockFrequency(), std::memory_order_relaxed);
                pls.bus.store(scePowerGetBusClockFrequency(), std::memory_order_relaxed);
                pls.gpu.store(scePowerGetGpuClockFrequency(), std::memory_order_relaxed);
                pls.xbar.store(scePowerGetGpuXbarClockFrequency(), std::memory_order_relaxed);
                pls.bat_temp.store(scePowerGetBatteryTemp(), std::memory_order_relaxed);
                pls.bat_pct.store(scePowerGetBatteryLifePercent(), std::memory_order_relaxed);
            }
        }
        n += std::snprintf(line + n, sizeof line - std::size_t(n), " heap=%dM free=%dM", int(mi.uordblks >> 20), fu);
    }
    if (n < int(sizeof line) - 60) {   // the heap's fragmentation (sbrk'd arena, free inside it, the top's
        // releasable part) and the GPU phycont arena (used / peak / size)
        unsigned pu = 0, pp = 0, ps = 0;
        if (b3vita_phy_stats) {
            MwHold hold;   // the phycont arena's lock
            b3vita_phy_stats(&pu, &pp, &ps);
        }
        std::snprintf(line + n, sizeof line - std::size_t(n), " arena=%dM fordblks=%dM keep=%dM phy=%u/%u/%uM", int(mi.arena >> 20),
                      int(mi.fordblks >> 20), int(mi.keepcost >> 20), pu >> 10, pp >> 10, ps >> 10);
    }
    sec_mem = ss.lap();
    // Measurements appended after the fields above (the datagram's 1200 characters may cut them; the perf log keeps them):
    // B3VITA_CORESAMP=1: " cs n=<samples> T<index>=c0/c1/c2/c3 ...": samples finding each thread RUNNING on each core.
    // B3VITA_POWER_LOG=1: every 10th beat " pw arm= bus= gpu= bat=<mAh>"; =2: every beat with xbar, on, chg, mv, tc.
    {
        std::string ext;
        if (g_coresamp_on) {
            char cs[96];
            std::uint32_t samples = g_cs_samples.exchange(0);
            std::snprintf(cs, sizeof cs, " cs n=%u", unsigned(samples));
            ext += cs;
            MwHold hold;
            std::lock_guard<std::mutex> l(g_threads_mutex);
            for (ThreadRec& r : g_threads) {
                if (r.cs[0] | r.cs[1] | r.cs[2] | r.cs[3] | r.rdy) {
                    std::snprintf(cs, sizeof cs, " T%d=%u/%u/%u/%u", r.index, unsigned(r.cs[0]), unsigned(r.cs[1]), unsigned(r.cs[2]),
                                  unsigned(r.cs[3]));
                    ext += cs;
                    if (g_coresamp_ready) {   // the READY samples
                        std::snprintf(cs, sizeof cs, "/r%u", unsigned(r.rdy));
                        ext += cs;
                    }
                }
                r.cs[0] = r.cs[1] = r.cs[2] = r.cs[3] = 0;
                r.rdy = 0;
            }
        }
        static const int power_log = [] { const char* e = std::getenv("B3VITA_POWER_LOG"); return e && (*e == '1' || *e == '2') ? *e - '0' : 0; }();
        static unsigned beats = 0;
        if (power_log == 1 && beats++ % 10 == 0) {
            char pw[128];
            std::snprintf(pw, sizeof pw, " pw arm=%d bus=%d gpu=%d bat=%d", scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
                          scePowerGetGpuClockFrequency(), scePowerGetBatteryRemainCapacity());
            ext += pw;
        } else if (power_log == 2) {
            char pw[192];
            std::snprintf(pw, sizeof pw, " pw arm=%d bus=%d gpu=%d xbar=%d bat=%d on=%d chg=%d mv=%d tc=%d", scePowerGetArmClockFrequency(),
                          scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency(),
                          scePowerGetBatteryRemainCapacity(), scePowerIsPowerOnline() ? 1 : 0, scePowerIsBatteryCharging() ? 1 : 0,
                          scePowerGetBatteryVolt(), scePowerGetBatteryTemp());
            ext += pw;
        }
        // B3VITA_METER_SECTIONS=1: " sec=" this line's sections | the last beat's after its line | the meter's 0x40 part and the
        // worker's time lifted, in us; stkn: the threads the stack guard read
        sec_ext = ss.lap();
        if (g_meter_sections) {
            char sc[300];
            const std::uint64_t hold_us = g_mw_hold_us;
            g_mw_hold_us = 0;
            std::snprintf(sc, sizeof sc, " sec=thr:%u,cnt:%u,mi:%u,mem:%u,ext:%u|wr:%u,grd:%u,m1:%u(mi:%u,stk:%u,stkn:%u,cen:%u),th:%u|hi:%u,hold:%u",
                          unsigned(sec_thr), unsigned(sec_cnt), unsigned(sec_mi), unsigned(sec_mem), unsigned(sec_ext), unsigned(st.sec_wr),
                          unsigned(st.sec_guard), unsigned(st.sec_mem1), unsigned(g_sec_mi2), unsigned(g_sec_stk), unsigned(g_sec_stkn),
                          unsigned(g_sec_cen), unsigned(st.sec_th), unsigned(g_sec_hi.load(std::memory_order_relaxed)), unsigned(hold_us));
            ext += sc;
        }
        if (!ext.empty()) {
            ext.insert(0, line);
            meter_line(ext.c_str());
        } else meter_line(line);
        st.sec_wr = ss.lap();
    }
}
// PERF-LOAD B3VITA_MEM_GUARD_QUIT=1 (default 0): the guard asks native_play to end (its quit poll) and main exits with 3, the
// game's threads joined; the old exit from the meter thread (sceKernelExitProcess with every thread running) left the
// process alive, a core dump never finished (psp2dmp.tmp) and the next launch hung (4811, 4814, 5006). Its time (us, 0: not
// asked) for main; the hard exit after B3VITA_MEM_GUARD_QUIT_S (default 10) s if native_play has not returned.
std::atomic<std::uint64_t> g_guard_quit_us{0};
}  // namespace (MEM-GUARD's quit)
namespace b3vita { void request_quit(); }   // vita_render.cpp
namespace {
// the MEM-GUARD (B3VITA_MEM_GUARD_MB): on the meter's own thread (0x40) in both modes
void meter_guard(const MeterState& st, std::uint64_t t, std::uint64_t v, bool light) {
    // B3VITA_MEM_GUARD_MB=<n>: when user memory free stays under n MB for 3 heartbeats the run ends (exit 3) before the system
    // runs out (which can hang the whole device): one line to the perf log and the heartbeat, no stdout
    {
        static const int guard_mb = [] { const char* e = std::getenv("B3VITA_MEM_GUARD_MB"); return e && *e ? std::max(0, std::atoi(e)) : 8; }();   // default 8; =0 off
        static int low_beats = 0;
        static const int quit_mode = [] { const char* e = std::getenv("B3VITA_MEM_GUARD_QUIT"); return e && *e == '1' ? 1 : 0; }();
        static const std::uint64_t quit_us = [] { const char* e = std::getenv("B3VITA_MEM_GUARD_QUIT_S"); return std::uint64_t(e && *e ? std::max(1, std::atoi(e)) : 10) * 1000000ull; }();
        // B3VITA_MEM_GUARD_TEST_VB=<v> (test only): from VBlank v the guard sees no user memory free
        static const std::uint64_t test_vb = [] { const char* e = std::getenv("B3VITA_MEM_GUARD_TEST_VB"); return e && *e ? std::strtoull(e, nullptr, 10) : 0ull; }();
        const std::uint64_t asked = g_guard_quit_us.load();
        const bool overdue = asked && now_us() - asked >= quit_us;
        if (guard_mb > 0 && (!asked || overdue)) {
            SceKernelFreeMemorySizeInfo gm{};
            gm.size = sizeof gm;
            if (sceKernelGetFreeMemorySize(&gm) >= 0) {
                const long long user = test_vb && v >= test_vb ? 0 : gm.size_user;
                low_beats = user < (static_cast<long long>(guard_mb) << 20) ? low_beats + 1 : 0;
                if (low_beats >= 3 || overdue) {
                    if (quit_mode && !asked) {   // the clean end first
                        char gl[220];
                        std::snprintf(gl, sizeof gl, "[vita] MEM-GUARD (B3VITA_MEM_GUARD_MB %d): user memory free %lld KB for %d heartbeats at VBlank %llu: "
                                      "the game asked to end (B3VITA_MEM_GUARD_QUIT 1)", guard_mb, user / 1024, low_beats, static_cast<unsigned long long>(v));
                        crash_note("MEM-GUARD (out of memory)", gl);
                        beat("%s", gl);
                        g_guard_quit_us = now_us();
                        b3vita::request_quit();
                        return;
                    }
                    char gl[200];
                    std::snprintf(gl, sizeof gl, "[vita] MEM-GUARD (B3VITA_MEM_GUARD_MB %d): user memory free %lld KB for %d heartbeats at VBlank %llu: "
                                  "the run ends here (exit 3) before the device runs out", guard_mb, user / 1024, low_beats,
                                  static_cast<unsigned long long>(v));
                    crash_note("MEM-GUARD (out of memory)", gl);   // PLAY has no perf log / heartbeat for this line
                    if (light) {   // no wait on the worker's locks (it runs below the game), no census
                        beat("%s", gl);
                        beat("[exit] MEM-GUARD: user memory free %lld KB, VBlank %llu", user / 1024, static_cast<unsigned long long>(v));
                        perf_close_soon(gl);
                        sceKernelExitProcess(3);
                    }
                    meter_line(gl);
                    if (g_cs.on) mem_census("mem-guard", v, double(t - st.t0) / 1e6);
                    beat("[exit] MEM-GUARD: user memory free %lld KB, VBlank %llu", user / 1024, static_cast<unsigned long long>(v));
                    perf_close();
                    sceKernelExitProcess(3);
                }
            }
        }
    }
}
// mem1_beat's part, the thread map and the clock's drift; the reads kept for the next line
void meter_tail(MeterState& st, std::uint64_t t, std::uint64_t v, std::uint64_t p, int part) {
    SecStamp ss;   // (B3VITA_METER_SECTIONS)
    mem1_beat(v, double(t - st.t0) / 1e6, part);   // the census, the low-memory state, the stack guard
    st.sec_mem1 = ss.lap();
    struct ThLap {   // (the thread map's time, 0 when not due)
        MeterState& st;
        SecStamp& ss;
        ~ThLap() { st.sec_th = ss.lap(); }
    } th_lap{st, ss};
    if (g_threads_changed.exchange(0) || t - st.last_th >= 10000000ull) {   // the thread map
        threads_line(double(t - st.t0) / 1e6);
        st.last_th = t;
        {   // the clock's drift from steady_clock, the event waits
            const std::int64_t dr = b3live::clock_drift_ns();
            st.drift_max = std::max(st.drift_max, dr < 0 ? -dr : dr);
            char cl[600];
            const int cn = std::snprintf(cl, sizeof cl, "[b3live] FE-9 clock drift %lld us (most %lld us); ", static_cast<long long>(dr / 1000),
                                         static_cast<long long>(st.drift_max / 1000));
            if (cn > 0 && cn < int(sizeof cl)) b3live::wake_line(cl + cn, sizeof cl - std::size_t(cn));
            meter_line(cl);
        }
    }
    st.last_t = t;
    st.last_v = v;
    st.last_p = p;
}
// The reads handed from the meter to its worker (the newest only). The meter never takes a lock the worker holds: a
// sequence lock of atomics (one writer) and a kernel semaphore (count at most 1) for the wake; the worker also polls every 200 ms
std::atomic<std::uint64_t> g_mw_seq{0}, g_mw_t{0}, g_mw_v{0}, g_mw_p{0};
std::atomic<bool> g_mw_stop{false};
SceUID g_mw_sema = -1;
std::atomic<std::uint64_t> g_mw_done_us{0};
void meter_worker_main(MeterState* st) {
    sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, g_meter_light_prio);
    keep_off_game_core();
    if (g_meter_quiet) {   // off the loop's core 1
        // B3VITA_METER_QUIET_CORES=<digits> (default "023": every user core but 1); a refused mask with core 3: core 3 left out
        // (b3live/core_mask.h's rule)
        const char* spec = std::getenv("B3VITA_METER_QUIET_CORES");
        if (!spec || !*spec) spec = "023";
        unsigned mask = 0;
        for (const char* c = spec; *c; ++c) {
            if (*c < '0' || *c > '3') {
                mask = 0;
                break;
            }
            mask |= 0x10000u << (*c - '0');   // SCE_KERNEL_CPU_MASK_USER_n
        }
        if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) {
            const unsigned alt = mask & ~0x80000u;
            mask = alt && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(alt)) >= 0 ? alt : 0u;
        }
        char ct[16];
        int cn = 0;
        for (int k = 0; k < 4; ++k)
            if (mask & (0x10000u << k)) {
                if (cn) ct[cn++] = '+';
                ct[cn++] = char('0' + k);
            }
        ct[cn] = 0;
        std::printf("[vita] RACE-60 meter quiet: thread meterw on core %s (B3VITA_METER_QUIET_CORES), priority %d, no lift to 0x40\n",
                    mask ? ct : "as before (mask refused)", g_meter_light_prio);
    }
    b3vita_thread_label("meterw");
    g_mw_tid.store(sceKernelGetThreadId());
    std::uint64_t done_seq = 0;
    while (!g_mw_stop.load()) {
        if (g_mw_sema >= 0) {
            SceUInt to = 200000;
            sceKernelWaitSema(g_mw_sema, 1, &to);
        } else sceKernelDelayThread(200000);
        if (g_mw_stop.load()) break;
        std::uint64_t seq, t, v, p;
        for (;;) {   // the meter writes once a second: a torn read is retried at once
            seq = g_mw_seq.load(std::memory_order_acquire);
            if (seq & 1) {
                sceKernelDelayThread(100);
                continue;
            }
            t = g_mw_t.load(std::memory_order_relaxed);
            v = g_mw_v.load(std::memory_order_relaxed);
            p = g_mw_p.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (g_mw_seq.load(std::memory_order_relaxed) == seq) break;
        }
        if (seq == done_seq) continue;
        done_seq = seq;
        meter_hb_line(*st, t, v, p);
        meter_tail(*st, t, v, p, 2);
        g_mw_done_us.store(now_us());
    }
    g_mw_tid.store(-1);
}
// A meter beat (1 s of 100 ms sleeps) that took 5 s or more while the VBlank count stood almost still: the system held
// every thread of the app (screen off). Log only.
std::atomic<unsigned> g_sys_holds{0};
void sys_hold_check(std::uint64_t t, std::uint64_t v, std::uint64_t t0) {
    static std::uint64_t last_t = 0, last_v = 0;
    if (last_t != 0 && t > last_t) {
        const std::uint64_t gap = t - last_t, dv = v >= last_v ? v - last_v : 0;
        const std::uint64_t expect = gap * 60u / 1000000u;   // VBlanks the gap would have held at ~60 Hz
        if (gap >= 5000000u) {
            const unsigned n = g_sys_holds.fetch_add(1) + 1;
            char l[320];
            std::snprintf(l, sizeof l,
                          "[vita] SYS-HOLD %u: the meter's beat took %.1f s (t=%.1f -> %.1f), VBlanks +%llu of ~%llu: %s",
                          n, double(gap) / 1e6, double(last_t - t0) / 1e6, double(t - t0) / 1e6,
                          static_cast<unsigned long long>(dv), static_cast<unsigned long long>(expect),
                          dv * 4 < expect ? "the system held every thread (display stopped too; screen-off hold, not the game)"
                                          : "the meter itself starved (VBlanks ran: the app ran, the meter did not)");
            std::printf("%s\n", l);
            beat("%s", l);
        }
    }
    last_t = t;
    last_v = v;
}

void meter_light_loop(MeterState& st) {
    g_mw_done_us.store(st.t0);
    g_mw_sema = sceKernelCreateSema("B3NMeterW", 0, 0, 1, nullptr);
    std::thread worker(meter_worker_main, &st);
    std::uint64_t seq = 0, last_late = 0;
    while (!g_meter_stop.load()) {
        for (int k = 0; k < 10 && !g_meter_stop.load(); ++k) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        const std::uint64_t t = now_us();
        const std::uint64_t v = b3native::platform::vblank_count();
        const std::uint64_t p = b3gv_native::poll_count();
        sys_hold_check(t, v, st.t0);
        SecStamp hs;   // (B3VITA_METER_SECTIONS): this 0x40 part's time
        meter_guard(st, t, v, true);
        mem1_beat(v, double(t - st.t0) / 1e6, 1);   // the low-memory state only
        if (g_meter_sections) g_sec_hi.store(hs.lap(), std::memory_order_relaxed);
        g_mw_seq.store(++seq * 2 - 1, std::memory_order_relaxed);   // odd: being written
        std::atomic_thread_fence(std::memory_order_release);
        g_mw_t.store(t, std::memory_order_relaxed);
        g_mw_v.store(v, std::memory_order_relaxed);
        g_mw_p.store(p, std::memory_order_relaxed);
        g_mw_seq.store(seq * 2, std::memory_order_release);
        if (g_mw_sema >= 0) sceKernelSignalSema(g_mw_sema, 1);   // at its most already (the worker behind): refused, nothing lost
        const std::int64_t late = std::int64_t(t) - std::int64_t(g_mw_done_us.load());
        if (late >= 20000000ll && std::int64_t(t - last_late) >= 20000000ll) {
            last_late = t;
            beat("[vita] meter light late t=%.1f v=%llu p=%llu: the meter's worker (B3VITA_METER_LIGHT, priority %d) has not finished a beat for %.1f s",
                 double(t - st.t0) / 1e6, static_cast<unsigned long long>(v), static_cast<unsigned long long>(p), g_meter_light_prio,
                 double(late) / 1e6);
        }
    }
    g_mw_stop.store(true);
    if (g_mw_sema >= 0) sceKernelSignalSema(g_mw_sema, 1);
    worker.join();
    if (g_mw_sema >= 0) sceKernelDeleteSema(g_mw_sema);
    g_mw_sema = -1;
}

void meter_main() {
    sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 0x40);   // above the game: it must see a stuck game too
    keep_off_game_core();
    b3vita_thread_label("meter");
    {   // (b3live/clock.h): the clock's check: its read cost against steady_clock's (gettimeofday), the offset,
        // and 20000 reads in a row never going back
        constexpr int kReads = 20000;
        std::uint64_t prev = b3live::clock_ns(), back = 0, sink = 0;
        const std::uint64_t a0 = sceKernelGetProcessTimeWide();
        for (int k = 0; k < kReads; ++k) {
            const std::uint64_t t = b3live::clock_ns();
            if (t < prev) ++back;
            prev = t;
        }
        const std::uint64_t a1 = sceKernelGetProcessTimeWide();
        for (int k = 0; k < kReads / 10; ++k) sink += b3live::steady_ns();
        const std::uint64_t a2 = sceKernelGetProcessTimeWide();
        const b3live::FastClockState& cs = b3live::fast_clock_state();
        char cl[400];
        std::snprintf(cl, sizeof cl,
                      "[b3live] FE-9 clock (B3NATIVE_FAST_CLOCK %d): process time + offset %lld us (bracket %lld ns); read %.3f us "
                      "(steady_clock %.3f us); %d reads, %llu backwards; drift now %lld ns%s",
                      cs.on ? 1 : 0, static_cast<long long>(cs.offset_ns / 1000), static_cast<long long>(cs.bracket_ns),
                      double(a1 - a0) / kReads, double(a2 - a1) / (kReads / 10), kReads, static_cast<unsigned long long>(back),
                      static_cast<long long>(b3live::clock_drift_ns()), sink == 1 ? "." : "");
        meter_line(cl);
    }
    MeterState st;
    mem_census_init();
    st.t0 = now_us();
    st.last_t = st.t0;
    {
        SceKernelSystemInfo si{};
        si.size = sizeof si;
        if (sceKernelGetSystemInfo(&si) >= 0) {
            for (int c = 0; c < 4; ++c) st.idle0[c] = si.cpuInfo[c].idleClock;
            st.idle_ok = true;
        }
    }
    if (g_meter_light) {
        meter_light_loop(st);
        return;
    }
    while (!g_meter_stop.load()) {
        for (int k = 0; k < 10 && !g_meter_stop.load(); ++k) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        const std::uint64_t t = now_us();
        const std::uint64_t v = b3native::platform::vblank_count();
        const std::uint64_t p = b3gv_native::poll_count();
        sys_hold_check(t, v, st.t0);
        meter_hb_line(st, t, v, p);
        SecStamp gs;   // (B3VITA_METER_SECTIONS)
        meter_guard(st, t, v, false);
        st.sec_guard = gs.lap();
        meter_tail(st, t, v, p, 0);
    }
}

// ---- The core sampler (B3VITA_CORESAMP=1) -------------------------------------------------------------------------
// Every ~1 ms (priority 0x40) asks the kernel about each thread that ran 1 ms or more last heartbeat and counts the core
// of each one RUNNING; the meter prints and clears the counts. A measurement: nothing else changes.
std::atomic<bool> g_coresamp_stop{false};
void coresamp_main() {
    sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 0x40);
    keep_off_game_core();
    if (g_coresamp_cores) {   // (B3VITA_CORESAMP_CORES)
        unsigned mask = 0;
        for (const char* c = g_coresamp_cores; *c; ++c) {
            if (*c < '0' || *c > '3') {
                mask = 0;
                break;
            }
            mask |= 0x10000u << (*c - '0');   // SCE_KERNEL_CPU_MASK_USER_n
        }
        g_coresamp_cores_rc = mask ? sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) : -1;
        std::printf("[vita] core sampler: cores %s (B3VITA_CORESAMP_CORES; C5-RACE P3): %s\n", g_coresamp_cores,
                    g_coresamp_cores_rc >= 0 ? "applied" : "refused (left where it was)");
    }
    b3vita_thread_label("coresamp");
    const SceUID self = sceKernelGetThreadId();
    while (!g_coresamp_stop.load(std::memory_order_relaxed)) {
        sceKernelDelayThread(g_coresamp_us);   // B3VITA_CORESAMP_US (default 1000)
        {
            std::lock_guard<std::mutex> l(g_threads_mutex);
            for (ThreadRec& r : g_threads) {
                if (!r.alive || !r.cs_hot || r.id == self) continue;
                SceKernelThreadInfo info{};
                info.size = sizeof info;
                if (sceKernelGetThreadInfo(r.id, &info) < 0) continue;
                if (info.status == SCE_THREAD_READY && g_coresamp_ready) ++r.rdy;
                if (info.status != SCE_THREAD_RUNNING) continue;
                if (info.currentCpuId >= 0 && info.currentCpuId < 4) ++r.cs[info.currentCpuId];
            }
        }
        g_cs_samples.fetch_add(1, std::memory_order_relaxed);
    }
}

// ---- the sampling profiler (B3VITA_PROF=1; vita/tools/prof_report.py) ----
// Every ~1 ms: for each game / guest thread (stacks of 4 MB or more) that is running, the innermost guest function of
// its call chain (the functions entered through the dispatch table: b3host::native_chain) and its caller. Counted in
// two open-addressing tables; written at the end as "self ADDR COUNT" and "pair CALLER CALLEE COUNT" lines.
struct ProfTable {
    static constexpr unsigned kSize = 1u << 15;
    std::uint64_t key[kSize] = {};
    std::uint32_t count[kSize] = {};
    void add(std::uint64_t k) {
        unsigned h = unsigned((k * 0x9E3779B97F4A7C15ull) >> 49) & (kSize - 1);
        for (unsigned n = 0; n < kSize; ++n, h = (h + 1) & (kSize - 1)) {
            if (key[h] == k) { ++count[h]; return; }
            if (key[h] == 0) { key[h] = k; count[h] = 1; return; }
        }
    }
};
ProfTable* g_self = nullptr;
ProfTable* g_pair = nullptr;
ProfTable* g_incl = nullptr;   // inclusive: each distinct function on the sampled chain once ("incl ADDR COUNT")
std::atomic<bool> g_prof_stop{false};
std::uint64_t g_prof_samples = 0, g_prof_idle = 0, g_prof_from_v = 0, g_prof_vu0 = 0, g_prof_hw = 0;
// B3VITA_PROF_CTX (b3gfx/rmark.h g_ctx): each sample's race context in the keys (self / incl: bits 32-34; pair: the caller's
// bits 29-31) and the ticks by context; the file's rows carry the context as a last field, plus "ctx" lines
std::uint64_t g_prof_ctx_ticks[b3rmark::kCtxCount] = {}, g_prof_ctx_busy[b3rmark::kCtxCount] = {};
std::uint64_t g_prof_split = 0;   // B3VITA_PROF_SPLIT=<VBlank>: the profile up to there written apart (..._a.txt) and restarted
std::uint64_t g_prof_until = 0;   // B3VITA_PROF_UNTIL=<VBlank>: sampling stops there
std::string g_prof_base;          // logs/prof_NN_<run>
// The split's _a part formatted in memory at the split and, with B3VITA_PROF_UNTIL, written only after the window (a slow
// write would outlast the window); empty: nothing pending
std::string g_prof_pending_a;
void prof_write(const char* path);
void prof_format(std::string& out);
void prof_put(const char* path, const std::string& text);

void prof_main() {
    sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 0x40);
    keep_off_game_core();
    b3vita_thread_label("prof");
    while (!g_prof_stop.load()) {
        sceKernelDelayThread(1000);
        const std::uint64_t v = b3native::platform::vblank_count();
        if (v < g_prof_from_v) continue;
        if (g_prof_until && v >= g_prof_until && !g_prof_split) {   // the window's end: written once, no more samples
            g_prof_until = 0;
            g_prof_from_v = ~0ull;
            prof_write((g_prof_base + ".txt").c_str());
            if (!g_prof_pending_a.empty()) {   // the split's part, kept until the window had ended
                prof_put((g_prof_base + "_a.txt").c_str(), g_prof_pending_a);
                std::string().swap(g_prof_pending_a);
            }
            continue;
        }
        if (g_prof_split && v >= g_prof_split) {   // the first part: written, then the tables start again
            g_prof_split = 0;
            {   // formatted in memory (fast); written now, or after the window when B3VITA_PROF_UNTIL closes one
                std::string a;
                prof_format(a);
                if (g_prof_until) g_prof_pending_a.swap(a);
                else prof_put((g_prof_base + "_a.txt").c_str(), a);
            }
            std::memset(static_cast<void*>(g_self), 0, sizeof *g_self);
            std::memset(static_cast<void*>(g_pair), 0, sizeof *g_pair);
            std::memset(static_cast<void*>(g_incl), 0, sizeof *g_incl);
            g_prof_samples = g_prof_idle = g_prof_vu0 = g_prof_hw = 0;
            for (unsigned k = 0; k < b3rmark::kCtxCount; ++k) g_prof_ctx_ticks[k] = g_prof_ctx_busy[k] = 0;
            g_prof_from_v = v;
        }
        bool any = false;
        // This tick's race context (0 without B3VITA_PROF_CTX)
        const unsigned ctx = b3rmark::g_ctx_on ? unsigned(b3rmark::g_ctx) % b3rmark::kCtxCount : 0u;
        const std::uint64_t ctx_hi = std::uint64_t(ctx) << 32;
        {
        std::lock_guard<std::mutex> l(g_threads_mutex);
        for (const ThreadRec& r : g_threads) {
            // By the size asked (r.stack is the kernel's: under the B3VITA_STACK_*_KB caps it is below 4 MB)
            if ((r.asked ? r.asked : r.stack) < (std::size_t{4} << 20) || !r.chain) continue;
            SceKernelThreadInfo info{};
            info.size = sizeof info;
            if (sceKernelGetThreadInfo(r.id, &info) < 0 || info.status != SCE_THREAD_RUNNING) continue;
            const unsigned d = *r.depth;
            if (d == 0 || d > b3host::native_chain::kMax) continue;
            const b3host::gaddr f = r.chain[d - 1];
            const b3host::gaddr c = d >= 2 ? r.chain[d - 2] : 0;
            // The host phase in the key's top bits (guest addresses are below 0x02000000): 1 = a b3hw access, 2 = a VU0 micro program,
            // 3 = MPEG decoding, 4 = a movie picture's conversion, 9 = the scene capture's poll, 10 = the HUD watch (GvPhase)
            const unsigned ph = b3native::g_vu0_busy ? 2u : (unsigned(b3host_phase) & 15u);
            g_self->add(std::uint64_t(f | (ph << 28)) | ctx_hi);
            g_pair->add((std::uint64_t(c | (ctx << 29)) << 32) | f);
            {   // inclusive: the whole chain (racy reads of another thread's chain: a sample may be off, the totals hold)
                b3host::gaddr seen[b3host::native_chain::kMax];
                unsigned ns = 0;
                for (unsigned i = 0; i < d; ++i) {
                    const b3host::gaddr a = r.chain[i];
                    bool dup = false;
                    for (unsigned j = 0; j < ns && !dup; ++j) dup = seen[j] == a;
                    if (dup || !a) continue;
                    seen[ns++] = a;
                    g_incl->add(std::uint64_t(a) | ctx_hi);
                }
            }
            if (ph == 2) ++g_prof_vu0;
            if (ph == 1) ++g_prof_hw;
            any = true;
        }
        }
        ++g_prof_samples;
        if (!any) ++g_prof_idle;
        ++g_prof_ctx_ticks[ctx];   // (all under "other" without B3VITA_PROF_CTX; printed only with it)
        if (any) ++g_prof_ctx_busy[ctx];
        // Every ~20 s the current part's file is rewritten (a crash still leaves a profile)
        if (g_prof_samples % 20000 == 0) prof_write((g_prof_base + (g_prof_split ? "_a.txt" : ".txt")).c_str());
    }
}

// The tables as text (one string, written with one sceIoWrite)
void prof_format(std::string& out) {
    out.clear();
    out.reserve(64 * 1024);
    char line[128];
    int n = std::snprintf(line, sizeof line, "samples %llu idle %llu from_vblank %llu vu0 %llu hw %llu\n", static_cast<unsigned long long>(g_prof_samples),
                          static_cast<unsigned long long>(g_prof_idle), static_cast<unsigned long long>(g_prof_from_v),
                          static_cast<unsigned long long>(g_prof_vu0), static_cast<unsigned long long>(g_prof_hw));
    out.append(line, std::size_t(n));
    // B3VITA_PROF_CTX: "ctx <name> <ticks> <busy ticks>" lines and each row's context as its last field
    const bool cx = b3rmark::g_ctx_on != 0;
    const char* const sp = cx ? " " : "";
    auto cn = [cx](std::uint64_t k) { return cx ? b3rmark::kCtxName[k % b3rmark::kCtxCount] : ""; };
    if (cx)
        for (unsigned k = 0; k < b3rmark::kCtxCount; ++k) {
            n = std::snprintf(line, sizeof line, "ctx %s %llu %llu\n", b3rmark::kCtxName[k], static_cast<unsigned long long>(g_prof_ctx_ticks[k]),
                              static_cast<unsigned long long>(g_prof_ctx_busy[k]));
            out.append(line, std::size_t(n));
        }
    for (unsigned i = 0; i < ProfTable::kSize; ++i)
        if (g_self->count[i]) {
            n = std::snprintf(line, sizeof line, "self %08X %u%s%s\n", unsigned(g_self->key[i]), g_self->count[i], sp, cn(g_self->key[i] >> 32));
            out.append(line, std::size_t(n));
        }
    for (unsigned i = 0; i < ProfTable::kSize; ++i)
        if (g_pair->count[i]) {
            const unsigned hi = unsigned(g_pair->key[i] >> 32);
            n = std::snprintf(line, sizeof line, "pair %08X %08X %u%s%s\n", cx ? hi & 0x1FFFFFFFu : hi, unsigned(g_pair->key[i]), g_pair->count[i], sp,
                              cn(hi >> 29));
            out.append(line, std::size_t(n));
        }
    for (unsigned i = 0; i < ProfTable::kSize; ++i)
        if (g_incl->count[i]) {
            n = std::snprintf(line, sizeof line, "incl %08X %u%s%s\n", unsigned(g_incl->key[i]), g_incl->count[i], sp, cn(g_incl->key[i] >> 32));
            out.append(line, std::size_t(n));
        }
}
void prof_put(const char* path, const std::string& text) {
    const SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return;
    for (std::size_t at = 0; at < text.size();) {   // (one call as a rule; a short write continues)
        const int w = sceIoWrite(fd, text.data() + at, SceSize(text.size() - at));
        if (w <= 0) break;
        at += std::size_t(w);
    }
    sceIoClose(fd);
}
void prof_write(const char* path) {
    std::string text;
    prof_format(text);
    prof_put(path, text);
}

// ---- The render thread's marker sampler (B3VITA_RPROF=1 or =<VBlank>; B3VITA_RPROF_UNTIL=<VBlank>) ----------------
// Every ~1 ms from core 2 (a sampler on the render thread's core would always find it preempted): its state, b3perf's
// current stage and its b3rmark marks. Written to logs/rprof_NN_<run>.txt and summed in the log. No user-mode PC sampling.
struct RpTable {
    static constexpr unsigned kSize = 1u << 13;
    std::uint32_t key[kSize] = {};
    std::uint32_t count[kSize] = {};
    void add(std::uint32_t k) {
        unsigned h = unsigned((k * 0x9E3779B1u) >> 19) & (kSize - 1);
        for (unsigned n = 0; n < kSize; ++n, h = (h + 1) & (kSize - 1)) {
            if (count[h] && key[h] == k) { ++count[h]; return; }
            if (!count[h]) { key[h] = k; count[h] = 1; return; }
        }
    }
};
RpTable* g_rp = nullptr;
// The same samples by the render thread's frame kind (b3rmark::g_kind: 1 tick, 2 in-between whole, 3 reprojected, 0 other;
// with B3VITA_PROF_CTX by race context instead): "rk <kind> ..." rows and "[vita] rprof kind ..." lines
RpTable* g_rpk[8] = {};
std::uint64_t g_rpk_samples[8] = {};
const char* const kRpKind[4] = {"other", "tick", "in-between", "reprojected"};
const char* rp_kind(unsigned kd) {
    if (b3rmark::g_ctx_on) return kd < b3rmark::kCtxCount ? b3rmark::kCtxName[kd] : "?";
    return kd < 4 ? kRpKind[kd] : "?";
}
std::atomic<bool> g_rp_stop{false};
SceUID g_rp_uid = -1;
std::uint64_t g_rp_from = 0, g_rp_until = 0, g_rp_samples = 0;
std::string g_rp_path;
const char* const kRpState[4] = {"run", "ready", "wait", "other"};
const char* rp_stage(unsigned s) { return s == 0 ? "-" : s - 1 < unsigned(b3perf::kStageCount) ? b3perf::kStageName[s - 1] : "?"; }
const char* rp_mark(unsigned m) { return m < b3rmark::kMarkCount ? b3rmark::kName[m] : "?"; }

void rprof_write(bool summary) {
    if (!g_rp) return;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> rows;   // (count, key)
    for (unsigned i = 0; i < RpTable::kSize; ++i)
        if (g_rp->count[i]) rows.push_back({g_rp->count[i], g_rp->key[i]});
    std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.first > b.first; });
    if (const SceUID fd = sceIoOpen(g_rp_path.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666); fd >= 0) {
        char line[200];
        int n = std::snprintf(line, sizeof line, "rprof samples %llu from_vblank %llu until %llu\n", (unsigned long long)g_rp_samples,
                              (unsigned long long)g_rp_from, (unsigned long long)g_rp_until);
        sceIoWrite(fd, line, n);
        for (auto& r : rows) {   // count state stage outer parent inner
            const std::uint32_t k = r.second;
            n = std::snprintf(line, sizeof line, "rp %u %s %s %s %s %s\n", r.first, kRpState[k & 3], rp_stage((k >> 2) & 63), rp_mark((k >> 8) & 255),
                              rp_mark((k >> 16) & 255), rp_mark(k >> 24));
            sceIoWrite(fd, line, n);
        }
        for (unsigned kd = 0; kd < 8; ++kd) {   // by frame kind (or by context)
            if (!g_rpk[kd]) continue;
            for (unsigned i = 0; i < RpTable::kSize; ++i) {
                if (!g_rpk[kd]->count[i]) continue;
                const std::uint32_t k = g_rpk[kd]->key[i];
                n = std::snprintf(line, sizeof line, "rk %s %u %s %s %s %s %s\n", rp_kind(kd), g_rpk[kd]->count[i], kRpState[k & 3], rp_stage((k >> 2) & 63),
                                  rp_mark((k >> 8) & 255), rp_mark((k >> 16) & 255), rp_mark(k >> 24));
                sceIoWrite(fd, line, n);
            }
        }
        sceIoClose(fd);
    }
    if (!summary || !g_rp_samples) return;
    // Each frame kind's samples: by state, and its running samples by innermost mark and by parent / mark
    for (unsigned kd = 0; kd < 8; ++kd) {
        if (!g_rpk[kd] || !g_rpk_samples[kd]) continue;
        const double kn = double(g_rpk_samples[kd]);
        std::uint32_t kst[4] = {}, kin[256] = {};
        std::vector<std::pair<std::uint32_t, std::uint32_t>> kp;
        for (unsigned i = 0; i < RpTable::kSize; ++i) {
            const std::uint32_t c = g_rpk[kd]->count[i];
            if (!c) continue;
            const std::uint32_t k = g_rpk[kd]->key[i], s = k & 3;
            kst[s] += c;
            if (s != 0) continue;
            kin[k >> 24] += c;
            const std::uint32_t pk = ((k >> 16) & 255) << 8 | (k >> 24);
            bool found = false;
            for (auto& p : kp)
                if (p.second == pk) { p.first += c; found = true; break; }
            if (!found) kp.push_back({c, pk});
        }
        std::vector<std::pair<std::uint32_t, unsigned>> m;
        for (unsigned i = 0; i < 256; ++i)
            if (kin[i]) m.push_back({kin[i], i});
        std::sort(m.begin(), m.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::sort(kp.begin(), kp.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::string ml, pl;
        char b[96];
        for (std::size_t i = 0; i < m.size() && i < 30; ++i) {
            std::snprintf(b, sizeof b, " %s %.1f%%;", rp_mark(m[i].second), 100.0 * m[i].first / kn);
            ml += b;
        }
        for (std::size_t i = 0; i < kp.size() && i < 30; ++i) {
            std::snprintf(b, sizeof b, " %s/%s %.1f%%;", rp_mark(kp[i].second >> 8), rp_mark(kp[i].second & 255), 100.0 * kp[i].first / kn);
            pl += b;
        }
        std::printf("[vita] rprof kind %s (WP-R3): %llu samples (%.1f%% of all); run %.1f%%, ready %.1f%%, wait %.1f%%, other %.1f%%; run by mark:%s\n",
                    rp_kind(kd), (unsigned long long)g_rpk_samples[kd], 100.0 * kn / double(g_rp_samples), 100.0 * kst[0] / kn, 100.0 * kst[1] / kn,
                    100.0 * kst[2] / kn, 100.0 * kst[3] / kn, ml.c_str());
        std::printf("[vita] rprof kind %s run by parent/mark:%s\n", rp_kind(kd), pl.c_str());
    }
    // the log's summary: by state, by state + stage, by state + innermost mark, by parent / inner (running only)
    const double all = double(g_rp_samples);
    std::uint32_t st[4] = {}, by_stage[4][64] = {}, by_inner[4][256] = {};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pair;   // (count, parent << 8 | inner) of running samples
    for (auto& r : rows) {
        const std::uint32_t k = r.second, s = k & 3;
        st[s] += r.first;
        by_stage[s][(k >> 2) & 63] += r.first;
        by_inner[s][k >> 24] += r.first;
        if (s == 0) {
            const std::uint32_t pk = ((k >> 16) & 255) << 8 | (k >> 24);
            bool found = false;
            for (auto& p : pair)
                if (p.second == pk) { p.first += r.first; found = true; break; }
            if (!found) pair.push_back({r.first, pk});
        }
    }
    std::printf("[vita] rprof (WP-H, B3VITA_RPROF): %llu samples (VBlank %llu-%llu); render thread run %.1f%%, ready (preempted) %.1f%%, wait %.1f%%, other %.1f%%\n",
                (unsigned long long)g_rp_samples, (unsigned long long)g_rp_from, (unsigned long long)g_rp_until, 100.0 * st[0] / all,
                100.0 * st[1] / all, 100.0 * st[2] / all, 100.0 * st[3] / all);
    for (unsigned s = 0; s < 4; ++s) {
        if (!st[s]) continue;
        std::vector<std::pair<std::uint32_t, unsigned>> v;
        for (unsigned i = 0; i < 64; ++i)
            if (by_stage[s][i]) v.push_back({by_stage[s][i], i});
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::string line;
        char b[80];
        for (std::size_t i = 0; i < v.size() && i < 24; ++i) {
            std::snprintf(b, sizeof b, " %s %.1f%%;", rp_stage(v[i].second), 100.0 * v[i].first / all);
            line += b;
        }
        std::printf("[vita] rprof %s by stage:%s\n", kRpState[s], line.c_str());
        std::vector<std::pair<std::uint32_t, unsigned>> m;
        for (unsigned i = 0; i < 256; ++i)
            if (by_inner[s][i]) m.push_back({by_inner[s][i], i});
        std::sort(m.begin(), m.end(), [](auto& a, auto& b) { return a.first > b.first; });
        line.clear();
        for (std::size_t i = 0; i < m.size() && i < 30; ++i) {
            std::snprintf(b, sizeof b, " %s %.1f%%;", rp_mark(m[i].second), 100.0 * m[i].first / all);
            line += b;
        }
        std::printf("[vita] rprof %s by mark:%s\n", kRpState[s], line.c_str());
    }
    std::sort(pair.begin(), pair.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string line;
    char b[96];
    for (std::size_t i = 0; i < pair.size() && i < 30; ++i) {
        std::snprintf(b, sizeof b, " %s/%s %.1f%%;", rp_mark(pair[i].second >> 8), rp_mark(pair[i].second & 255), 100.0 * pair[i].first / all);
        line += b;
    }
    std::printf("[vita] rprof run by parent/mark:%s\n", line.c_str());
    std::fflush(stdout);
}

void rprof_main() {
    sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 0x40);
    // B3VITA_RPROF_SUB=1: following the render pipe's submitter (cores 2 / 3), the sampler sits on core 1 instead
    sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, b3rmark::g_follow ? SCE_KERNEL_CPU_MASK_USER_1 : SCE_KERNEL_CPU_MASK_USER_2);
    b3vita_thread_label("rprof");
    while (!g_rp_stop.load()) {
        sceKernelDelayThread(1000);
        const std::uint64_t v = b3native::platform::vblank_count();
        if (v < g_rp_from || (g_rp_until && v >= g_rp_until)) continue;
        SceKernelThreadInfo info{};
        info.size = sizeof info;
        const SceUID rp_uid = b3rmark::g_follow ? SceUID(b3rmark::g_uid) : g_rp_uid;   // (B3VITA_RPROF_SUB)
        if (rp_uid < 0 || sceKernelGetThreadInfo(rp_uid, &info) < 0) continue;
        const unsigned s = info.status == SCE_THREAD_RUNNING ? 0u : info.status == SCE_THREAD_READY ? 1u : info.status == SCE_THREAD_WAITING ? 2u : 3u;
        const int cur = b3perf::on() ? b3perf::st().cur : -1;
        const std::uint32_t d = b3rmark::g_stack.depth;
        const unsigned dd = d < b3rmark::kDepth ? d : b3rmark::kDepth;
        const unsigned inner = dd ? b3rmark::g_stack.mark[dd - 1] : 0u;
        const unsigned parent = dd >= 2 ? b3rmark::g_stack.mark[dd - 2] : 0u;
        const unsigned outer = dd >= 3 ? b3rmark::g_stack.mark[0] : 0u;
        const unsigned stage = cur >= 0 && cur < 63 ? unsigned(cur) + 1 : 0u;
        g_rp->add(s | stage << 2 | outer << 8 | parent << 16 | inner << 24);
        const unsigned kd = b3rmark::g_ctx_on ? unsigned(b3rmark::g_ctx) % b3rmark::kCtxCount : b3rmark::g_kind & 3u;   // (or context)
        if (g_rpk[kd]) {
            g_rpk[kd]->add(s | stage << 2 | outer << 8 | parent << 16 | inner << 24);
            ++g_rpk_samples[kd];
        }
        if (++g_rp_samples % 20000 == 0) rprof_write(false);
    }
}

// ---- The feed decoder's sampler (B3VITA_FPROF=1 or =<VBlank>; B3VITA_FPROF_UNTIL=<VBlank>) ----------------------
// Every ~1 ms from core 2: the decoder thread's state by its phase mark (feedmark.h) and the core it last ran on.
// "[vita] fprof ..." lines at the end and every ~20 s.
std::atomic<bool> g_fp_stop{false};
std::uint64_t g_fp_from = 0, g_fp_until = 0, g_fp_samples = 0;
std::uint32_t g_fp_count[4][b3feedmark::kCount] = {};
std::uint32_t g_fp_core[4][4] = {};   // [state][core] (running / ready samples)

void fprof_report() {
    if (!g_fp_samples) return;
    const double all = double(g_fp_samples);
    std::uint32_t st[4] = {};
    for (int s = 0; s < 4; ++s)
        for (int k = 0; k < b3feedmark::kCount; ++k) st[s] += g_fp_count[s][k];
    std::printf("[vita] fprof (WP-B, B3VITA_FPROF): %llu samples (VBlank %llu-%llu); feed decoder run %.1f%%, ready (preempted) %.1f%%, wait %.1f%%, "
                "other %.1f%%; run on cores %.1f/%.1f/%.1f/%.1f%%\n",
                (unsigned long long)g_fp_samples, (unsigned long long)g_fp_from, (unsigned long long)g_fp_until, 100.0 * st[0] / all,
                100.0 * st[1] / all, 100.0 * st[2] / all, 100.0 * st[3] / all, 100.0 * g_fp_core[0][0] / all, 100.0 * g_fp_core[0][1] / all,
                100.0 * g_fp_core[0][2] / all, 100.0 * g_fp_core[0][3] / all);
    for (int s = 0; s < 3; ++s) {
        std::string line;
        char b[64];
        for (int k = 0; k < b3feedmark::kCount; ++k)
            if (g_fp_count[s][k]) {
                std::snprintf(b, sizeof b, " %s %.2f%%;", b3feedmark::kName[k], 100.0 * g_fp_count[s][k] / all);
                line += b;
            }
        std::printf("[vita] fprof %s by phase (%% of all samples; ms a second = %% x 10):%s\n", kRpState[s], line.c_str());
    }
    std::fflush(stdout);
}

void fprof_main() {
    sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, 0x40);
    sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, SCE_KERNEL_CPU_MASK_USER_2);
    b3vita_thread_label("fprof");
    while (!g_fp_stop.load()) {
        sceKernelDelayThread(1000);
        const std::uint64_t v = b3native::platform::vblank_count();
        const int tid = b3feedmark::g_tid;
        if (!tid || v < g_fp_from || (g_fp_until && v >= g_fp_until)) continue;
        SceKernelThreadInfo info{};
        info.size = sizeof info;
        if (sceKernelGetThreadInfo(tid, &info) < 0) continue;
        const unsigned s = info.status == SCE_THREAD_RUNNING ? 0u : info.status == SCE_THREAD_READY ? 1u : info.status == SCE_THREAD_WAITING ? 2u : 3u;
        const std::uint32_t ph = b3feedmark::g_phase;
        ++g_fp_count[s][ph < std::uint32_t(b3feedmark::kCount) ? ph : 0];
        if (s < 2 && info.lastExecutedCpuId >= 0 && info.lastExecutedCpuId < 4) ++g_fp_core[s][info.lastExecutedCpuId];
        if (++g_fp_samples % 20000 == 0) fprof_report();
    }
}

void set_env(const std::string& kv) {
    const std::size_t eq = kv.find('=');
    if (eq == std::string::npos) return;
    setenv(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), 1);
}

}  // namespace

// b3gfx_gxm.cpp (the renderer's frame dumps): the game's VBlank count
extern "C" std::uint64_t b3vita_vblank() { return b3native::platform::vblank_count(); }

// One milestone's line, now (see boot_tap; b3gfx_gxm.cpp's GXM init calls it too)
extern "C" void b3vita_boot_t(const char* what) {
    if (!boot_t_on()) return;
    std::printf("[vita] BOOT-T %llu %s\n", static_cast<unsigned long long>(std::uint64_t(sceKernelGetProcessTimeWide()) / 1000u), what);
}
extern "C" int b3vita_shader_build_begin(const char* id) __attribute__((weak));   // b3gfx_gxm.cpp (BUILDING CACHE)
extern "C" std::uint64_t b3vita_gxm_flips() __attribute__((weak));           // b3gfx_gxm.cpp (the boot splash)
extern "C" std::uint64_t b3vita_gxm_first_flip_us() __attribute__((weak));   // b3gfx_gxm.cpp

namespace {
// GRAPHICS > VITA > DETAIL Performance (vita_detail 1) sets these, each only when unset (an item or native_env.txt wins);
// drawn only, the game state exact. Plan items get the same set with B3VITA_PERF_DETAIL=1.
const char* const kPerfDetail[][2] = {
    // Within the cone ahead nothing the game draws is removed; savings only at the sides (track LOD from 80 m, props under
    // 8 / 10 px, traffic 100 m). The same values on every route.
    {"B3_TRACK_LOD_FAR", "80"},         // sides: high-held units beyond 80 m from the game's own LOD units
    {"B3_TRACK_SMALL_HI", "8"},         // sides: the high units' props under 8 px left out
    {"B3_TRACK_SMALL60", "10"},         // sides: the LOD-held units' props under 10 px
    {"B3_PERF_TRAFFIC_FAR", "100"},     // sides: traffic / wrecks beyond 100 m not drawn
    {"B3_PERF_CARLOD", "0.6"},          // sides: the cars' lower LODs nearer (a car at its top LOD keeps it)
    {"B3NATIVE_FX_LEVELS", "1,1"},      // sparks / crash debris Low while driving too
    {"B3_PERF_CORONAS", "2"},           // the race cars' coronas (lights, boost glow) everywhere
    {"B3_PERF_CONE_DEG", "35"},         // the cone ahead
    {"B3_PERF_CONE_SCREEN", "3"},       // the cone to the screen's diagonal + 3 deg
    {"B3_TRACK_LOD_FAR_AHEAD", "0"},    // ahead: the game's own high / LOD choice
    {"B3_PERF_TRAFFIC_FAR_AHEAD", "0"}, // ahead: the game's own 275 m
    {"B3_PERF_SMALL_AHEAD", "0"},       // ahead: no prop size cut
    {"B3_PERF_CARLOD_AHEAD", "0.8"},    // ahead: the game's own lower car models a little nearer (a swap, nothing removed)
    {"B3_PERF_CORONAS_AHEAD", "1"},     // ahead: every corona (traffic lights, signals, lamps' / boards' halos)
    {"B3_PERF_CORONA_AT", "1"},         // the coronas' cone faces the view
    // LOD-HOLD / CAR-FAR: fewer LOD-swap and headlight pops, about the same frame rate
    {"B3_LOD_HOLD", "1"},               // a unit with no main block while the game keeps its LOD block (env slot): drawn from LOD
    {"B3_PERF_TRAFFIC_ONCOMING", "1"},  // sides: a vehicle facing the eye keeps the game's 275 m (its headlights towards you)
    {"B3_PERF_CORONAS_TRAFFIC", "1"},   // the traffic's / wrecks' lights everywhere
    {"B3_CORONA_NOFADE", "1"},          // the lights at the game's strength (not dimmed by the port's 275 m fade band)
    {"B3_TRAFFIC_FADE_BAND", "15"},     // traffic opaque to 260 m
    {"B3_TRAFFIC_APPEAR_S", "0.25"},    // a car the game lists fades in over 0.25 s
};
void apply_perf_detail(const char* why) {
    for (const auto& k : kPerfDetail) {
        if (const char* was = std::getenv(k[0])) {
            std::printf("[vita] PERF-DETAIL: %s=%s kept (set before; %s)\n", k[0], was, why);
            continue;
        }
        setenv(k[0], k[1], 1);
        std::printf("[vita] PERF-DETAIL: %s=%s (%s)\n", k[0], k[1], why);
    }
}
// B3VITA_PLAYLOG=1 (b3live/playlog.h): the play log's file and header, once the switches are final. B3VITA_PLAYLOG_FILE
// (unless set) = ux0:data/burnout3/logs/playlog_<n>.txt, <n> one past the highest there; the oldest playlog_*.txt removed
// while 20 or more remain or they hold over 18 MB (each file stops itself at 2 MB: at most ~20 files / ~20 MB on the card).
// B3VITA_PLAYLOG_INFO = the header's build and settings. g_playlog_power (above): the meter reads the clocks / battery for it.
void playlog_prepare(const char* run, const std::string& detail) {
    const char* e = std::getenv("B3VITA_PLAYLOG");
    if (!(e && *e == '1')) return;
    const std::string dir = std::string(kRoot) + "/logs";
    if (const char* f = std::getenv("B3VITA_PLAYLOG_FILE"); !(f && *f)) {
        struct Old { int n; long long size; };
        std::vector<Old> old;
        const SceUID d = sceIoDopen(dir.c_str());
        if (d >= 0) {
            SceIoDirent de;
            for (;;) {
                std::memset(&de, 0, sizeof de);
                if (sceIoDread(d, &de) <= 0) break;
                int n = -1;
                char tail[8] = "";
                if (std::sscanf(de.d_name, "playlog_%d.%4s", &n, tail) == 2 && n >= 0 && std::strcmp(tail, "txt") == 0)
                    old.push_back(Old{n, static_cast<long long>(de.d_stat.st_size)});
            }
            sceIoDclose(d);
        }
        std::sort(old.begin(), old.end(), [](const Old& a, const Old& b) { return a.n < b.n; });
        long long total = 0;
        for (const Old& o : old) total += o.size;
        const int next = old.empty() ? 1 : old.back().n + 1;
        std::size_t k = 0, removed = 0;
        while (k < old.size() && (old.size() - k >= 20 || total > 18ll * 1024 * 1024)) {
            const std::string path = dir + "/playlog_" + std::to_string(old[k].n) + ".txt";
            if (sceIoRemove(path.c_str()) >= 0) ++removed;
            total -= old[k].size;
            ++k;
        }
        const std::string path = dir + "/playlog_" + std::to_string(next) + ".txt";
        setenv("B3VITA_PLAYLOG_FILE", path.c_str(), 1);
        std::printf("[vita] PLAYLOG (B3VITA_PLAYLOG 1): %s; %u older kept (%lld KB), %u removed\n", path.c_str(), unsigned(old.size() - k),
                    total >> 10, unsigned(removed));
    } else {
        std::printf("[vita] PLAYLOG (B3VITA_PLAYLOG 1): %s (B3VITA_PLAYLOG_FILE)\n", f);
    }
    auto env = [](const char* k) { const char* v = std::getenv(k); return std::string(v && *v ? v : "-"); };
    char info[768];
    std::snprintf(info, sizeof info,
                  "version=%s built=%s eboot=%s run=%s msaa=%s blur=%s blur_div=%s radial=%s dynq=%s detail=%s carp8=%s texq=%s longflip=%s "
                  "catchup=%s realtime=%s arm=%d bus=%d gpu=%d xbar=%d",
                  b3port::version(), b3port::build_date(), eboot_id().c_str(), run, env("B3VITA_MSAA").c_str(), env("B3VITA_GXM_ZOOMBLUR").c_str(),
                  env("B3VITA_GXM_ZOOMBLUR_DIV").c_str(), env("B3NATIVE_RADIAL_BLUR").c_str(), env("B3VITA_DYNQ").c_str(), detail.c_str(),
                  env("B3VITA_GPU_CARP8").c_str(), env("B3NATIVE_LOAD_TEXQ").c_str(), env("B3VITA_LONGFLIP").c_str(), env("B3NATIVE_CATCHUP").c_str(),
                  env("B3NATIVE_REALTIME").c_str(), scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(),
                  scePowerGetGpuXbarClockFrequency());
    setenv("B3VITA_PLAYLOG_INFO", info, 1);
    g_playlog_power.store(true, std::memory_order_relaxed);
}
// The boot watcher (thread b3boot): until GXM's first flip it animates the splash's dots; then waits two VBlanks and frees
// the splash's block (never while it may be on screen) and, with B3VITA_BOOT_LATE_PREWARM=1, starts the MPEG prewarm.
struct BootWatch {
    bool splash;         // the splash is on the screen
    bool late_prewarm;   // the MPEG prewarm here, not in main
};
int boot_watch_thread(SceSize, void* argp) {
    const BootWatch w = *static_cast<const BootWatch*>(argp);
    const std::uint64_t t0 = std::uint64_t(sceKernelGetProcessTimeWide());
    int dots = -1;
    bool flipped = false, late = false, prewarmed = false;
    for (;;) {
        if (b3vita_gxm_flips && b3vita_gxm_flips() > 0) {
            flipped = true;
            break;
        }
        const std::uint64_t t = std::uint64_t(sceKernelGetProcessTimeWide());
        if (!late && t - t0 > 120000000ull) {   // no flip yet: the prewarm now; the splash stays until a flip
            late = true;
            std::printf("[vita] BOOT-SPLASH: no GXM flip in 120 s%s\n", w.splash ? ": the splash stays until one" : "");
            if (w.late_prewarm) {
                b3vita_boot_t("the MPEG prewarm started (BOOT-LATE B3VITA_BOOT_LATE_PREWARM 1; no flip in 120 s)");
                b3native::mpeg2_prewarm_start();
                prewarmed = true;
            }
            std::fflush(stdout);
            if (!b3vita_gxm_flips) break;
        }
        if (w.splash) {
            const int d = int((t / 400000u) % 4u);
            if (d != dots) {
                b3vita::splash_dots(d);
                dots = d;
            }
        }
        sceKernelDelayThread(late ? 500000 : 20000);
    }
    if (flipped) {
        if (boot_t_on()) {
            const std::uint64_t f = b3vita_gxm_first_flip_us ? b3vita_gxm_first_flip_us() : 0;
            std::printf("[vita] BOOT-T %llu GXM's first flip (the first frame on the screen; seen by the boot watcher at %llu)\n",
                        static_cast<unsigned long long>(f / 1000u),
                        static_cast<unsigned long long>(std::uint64_t(sceKernelGetProcessTimeWide()) / 1000u));
        }
        if (w.splash) {
            sceDisplayWaitVblankStart();
            sceDisplayWaitVblankStart();
            b3vita::splash_release();
            b3vita_boot_t("the splash released");
        }
    }
    if (w.late_prewarm && !prewarmed) {
        b3vita_boot_t("the MPEG prewarm started (BOOT-LATE B3VITA_BOOT_LATE_PREWARM 1)");
        b3native::mpeg2_prewarm_start();
    }
    std::fflush(stdout);
    return sceKernelExitDeleteThread(0);
}
}  // namespace

// The clock setter for main (ARM, bus) and b3gfx_gxm.cpp's init (GPU, crossbar). which: 0 ARM, 1 GPU, 2 bus, 3 crossbar;
// def: the clock asked when the env key is unset (<= 0: none). B3VITA_ARM_MHZ / GPU_MHZ / BUS_MHZ, clamped to the stock
// ceilings (444 / 222 / 222). B3VITA_CLOCK_LOG=1 times each set. Returns scePowerSet*'s result (0 when not called).
extern "C" int b3vita_clock_set(int which, int def, int* asked) {
    static const char* const kName[4] = {"arm", "gpu", "bus", "xbar"};
    static const char* const kKey[3] = {"B3VITA_ARM_MHZ", "B3VITA_GPU_MHZ", "B3VITA_BUS_MHZ"};
    static const int kCap[3] = {444, 222, 222};
    if (asked) *asked = 0;
    if (which < 0 || which > 3) return 0;
    int want = def;
    if (which < 3) {
        const char* e = std::getenv(kKey[which]);
        if (e && *e) {
            const int v = std::atoi(e);
            if (v > 0) {
                want = v > kCap[which] ? kCap[which] : v;
                std::printf("[clock] %s=%s: %s %d MHz%s\n", kKey[which], e, kName[which], want,
                            v > kCap[which] ? " (CLAMPED: above the stock ceiling)" : "");
            } else {
                std::printf("[clock] %s=%s ignored (not a positive MHz)\n", kKey[which], e);
            }
        }
    }
    if (want <= 0) return 0;
    if (asked) *asked = want;
    static const bool clock_log = [] { const char* e = std::getenv("B3VITA_CLOCK_LOG"); return e && *e == '1'; }();
    const SceUInt64 t0 = sceKernelGetProcessTimeWide();
    int r = 0;
    switch (which) {
        case 0: r = scePowerSetArmClockFrequency(want); break;
        case 1: r = scePowerSetGpuClockFrequency(want); break;
        case 2: r = scePowerSetBusClockFrequency(want); break;
        default: r = scePowerSetGpuXbarClockFrequency(want); break;
    }
    if (clock_log) {
        const SceUInt64 t1 = sceKernelGetProcessTimeWide();
        std::printf("[clock] set %s %d MHz: 0x%08X in %u us, now arm=%d bus=%d gpu=%d xbar=%d\n", kName[which], want, unsigned(r),
                    unsigned(t1 - t0), scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(),
                    scePowerGetGpuXbarClockFrequency());
    }
    return r;
}

int main(int, char**) {
    const std::uint64_t boot_main_us = std::uint64_t(sceKernelGetProcessTimeWide());   // main entered
    // The FP status and control register as the process starts (logged: the float plan depends on rounding, flush-to-zero,
    // default NaN)
    std::uint32_t fpscr_start = 0;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr_start));
    std::set_new_handler(new_failed);
    // The call path's HostThread slot (b3host/host_thread.h), checked and turned on before any other thread; reported once
    // the log is open
    const char* host_slot_why = "";
    const bool host_slot = b3host::host_thread_init(&host_slot_why);
    // The start's ARM set timed (printed once the log is open, with B3VITA_CLOCK_LOG=1)
    const SceUInt64 arm_boot_t0 = sceKernelGetProcessTimeWide();
    const int arm_boot_r = scePowerSetArmClockFrequency(444);
    const SceUInt64 arm_boot_us = sceKernelGetProcessTimeWide() - arm_boot_t0;
    {   // this (the main) thread in the meter too: native_play runs the renderer's loop here (b3r_run_main)
        std::lock_guard<std::mutex> l(g_threads_mutex);
        ThreadRec r;
        r.id = sceKernelGetThreadId();
        r.index = int(g_threads.size());
        std::snprintf(r.label, sizeof r.label, "render");   // native_play's renderer loop (b3r_run_main) runs here
        g_threads.push_back(r);
    }
    // The steps before the log, stamped here and said as BOOT-T lines once the log is open
    struct BootStep { const char* what; std::uint64_t us; };
    BootStep boot_steps[8];
    int boot_nsteps = 0;
    auto boot_step = [&](const char* what) {
        if (boot_nsteps < 8) boot_steps[boot_nsteps++] = {what, std::uint64_t(sceKernelGetProcessTimeWide())};
    };
    boot_step("the ARM clock set and the main thread listed");
    sceIoMkdir(kRoot, 0777);
    boot_step("the data folder made (sceIoMkdir)");
    const int old_root_moved = merge_old_dir("ux0:data/b3native", kRoot, 0);   // the rename (see merge_old_dir)
    boot_step("the old data folder ux0:data/b3native looked at (merge_old_dir)");
    sceIoMkdir((std::string(kRoot) + "/logs").c_str(), 0777);
    sceIoMkdir((std::string(kRoot) + "/card").c_str(), 0777);
    if (old_root_moved > 0) boot_trace("merge done: " + std::to_string(old_root_moved));
    boot_step("the logs and card folders made");

    // which run: args.txt (a player's setup) or the plan's next item
    std::vector<std::string> args;
    std::vector<std::string> env;
    std::string name;
    int index = -1;
    const char* play_why = nullptr;   // why this launch is PLAY (null: not PLAY)
    const std::string own = read_file(std::string(kRoot) + "/native_args.txt");
    if (!own.empty()) {
        name = "args";
        std::size_t a = 0;
        while (a < own.size()) {
            std::size_t e = own.find('\n', a);
            if (e == std::string::npos) e = own.size();
            std::string line = own.substr(a, e - a);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            a = e + 1;
            if (line.empty() || line[0] == '#') continue;
            if (line.rfind("--env ", 0) == 0) env.push_back(line.substr(6));
            else args.push_back(line);
        }
    } else {
        const std::string id = eboot_id();
        const std::string state = read_file(std::string(kRoot) + "/plan.txt");
        index = 0;
        if (state.rfind(id + " ", 0) == 0) index = std::atoi(state.c_str() + id.size() + 1);
        const std::string next = id + " " + std::to_string(index + 1) + "\n";
        write_file(std::string(kRoot) + "/plan.txt", next.data(), next.size());
        // A launch at or past B3VITA_PLAN_COUNT or past the plan's end runs PLAY (vita_plan.cpp play_item: free play with the
        // release defaults)
        const int count = b3vita::plan_count();
        if (count > 0 && index >= count) {
            play_why = "the session's plan launches are done (B3VITA_PLAN_COUNT)";
        } else if (!b3vita::plan_item(index, name, args, env)) {
            play_why = "past the plan's end";
        }
        // Every frame at full 960x544: no plan item may turn the dynamic resolution on
        env.erase(std::remove_if(env.begin(), env.end(), [](const std::string& kv) { return kv.rfind("B3NATIVE_DYNRES", 0) == 0; }), env.end());
        if (play_why) {
            args.clear();
            env.clear();
            b3vita::play_item(name, args, env);
        }
    }
    boot_step("the run chosen (native_args.txt, the eboot's id, plan.txt, the item's switches)");

    // B3VITA_SPLASH_EARLY=1: the splash shown here, as soon as the run is known to be PLAY, before the log and startup check.
    // The env is not set yet, so the switches are read from the item and native_env*.txt as set_env will apply them.
    bool splash_early = false;
    {
        const auto early_env = [&](const char* key) {
            const std::string k = std::string(key) + "=";
            std::string v;
            for (const std::string& kv : env)
                if (kv.rfind(k, 0) == 0) v = kv.substr(k.size());
            for (const std::string& path : {std::string(kRoot) + "/native_env.txt",
                                            std::string(kRoot) + "/native_env_" + std::to_string(index < 0 ? 0 : index) + ".txt"}) {
                const std::string text = read_file(path);
                for (std::size_t a = 0; a < text.size();) {
                    std::size_t b = text.find('\n', a);
                    if (b == std::string::npos) b = text.size();
                    std::string line = text.substr(a, b - a);
                    a = b + 1;
                    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                    if (line.rfind(k, 0) == 0) v = line.substr(k.size());
                }
            }
            return v;
        };
        if (early_env("B3VITA_SPLASH_EARLY") == "1") {
            const std::string s = early_env("B3VITA_SPLASH");
            const int mode = !s.empty() ? (s[0] == '1' ? 1 : s[0] == '2' ? 2 : 0) : play_why != nullptr ? 1 : 0;   // 2: the game loading screen
            const bool want = mode != 0;
            if (want && b3vita_gxm_flips && b3vita::splash_show(mode)) {
                splash_early = true;
                boot_step("the splash on the screen (BOOT-EARLY B3VITA_SPLASH_EARLY 1: before the run log)");
            } else {
                boot_step(want ? "BOOT-EARLY: the splash not shown (no block, or the display refused it)" : "BOOT-EARLY: no splash (B3VITA_SPLASH 0, or not PLAY)");
            }
        }
    }

    // the log
    char logname[160];
    std::snprintf(logname, sizeof logname, "%s/logs/run_%02d_%s.log", kRoot, index < 0 ? 0 : index, name.c_str());
    if (play_why) std::snprintf(logname, sizeof logname, "%s/logs/run_play.log", kRoot);
    std::string crash_kept;   // the last run's note, printed once the log is open
    bool crash_log_moved = false;   // (the crashed PLAY log kept as crash_run_<k>.log: run_play_prev.log stays as it is)
    {
        const std::string logs = std::string(kRoot) + "/logs/";
        const std::string last = read_file(logs + "last_crash.txt");
        if (!last.empty()) {
            auto exists = [](const std::string& p) { SceIoStat st; return sceIoGetstat(p.c_str(), &st) >= 0; };
            auto note_of = [&logs](int k) { return logs + "crash_note_" + std::to_string(k) + ".txt"; };
            auto run_of = [&logs](int k) { return logs + "crash_run_" + std::to_string(k) + ".log"; };
            int k = 1;
            while (k <= 3 && exists(note_of(k))) ++k;
            if (k > 3) {   // the oldest out, the others down one
                sceIoRemove(note_of(1).c_str());
                sceIoRemove(run_of(1).c_str());
                for (int j = 2; j <= 3; ++j) {
                    sceIoRename(note_of(j).c_str(), note_of(j - 1).c_str());
                    sceIoRename(run_of(j).c_str(), run_of(j - 1).c_str());
                }
                k = 3;
            }
            sceIoRename((logs + "last_crash.txt").c_str(), note_of(k).c_str());
            std::string ran;   // the note's "run log: " line
            if (const std::size_t a = last.find("run log: "); a != std::string::npos) ran = last.substr(a + 9, last.find('\n', a) - a - 9);
            bool moved = false;
            if (ran == logname) {
                sceIoRemove(run_of(k).c_str());
                moved = sceIoRename(logname, run_of(k).c_str()) >= 0;
                crash_log_moved = moved;
            }
            std::string one = last;
            for (char& c : one) if (c == '\n' || c == '\r') c = ' ';
            crash_kept = "[vita] CRASH-NOTE from the last run (kept as " + note_of(k) + (moved ? ", its log as " + run_of(k) : std::string()) + "): " + one;
            boot_step("CRASH-NOTE: the last run's note kept");
        }
    }
    if (play_why && !crash_log_moved) {   // the last PLAY's log only;
        // the one before it kept as run_play_prev.log
        char prevname[160];
        std::snprintf(prevname, sizeof prevname, "%s/logs/run_play_prev.log", kRoot);
        sceIoRemove(prevname);
        boot_step("the PLAY log before the last removed (run_play_prev.log)");
        sceIoRename(logname, prevname);
        boot_step("the last PLAY log renamed run_play_prev.log");
    }
    // Both streams append (the file emptied first): with "w" stdout's own offset overwrote what stderr had appended
    if (std::FILE* f = std::fopen(logname, "w")) std::fclose(f);
    std::freopen(logname, "a", stdout);
    std::freopen(logname, "a", stderr);
    std::setvbuf(stdout, nullptr, _IOLBF, 4096);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::set_terminate(own_terminate);   // an uncaught exception named in the run log before the abort
    std::snprintf(g_crash_log_name, sizeof g_crash_log_name, "%s", logname);
    std::snprintf(g_crash_eboot, sizeof g_crash_eboot, "%s", eboot_id().c_str());
    if (!crash_kept.empty()) std::printf("%s\n", crash_kept.c_str());
    if (boot_t_on()) {   // the steps before the log (the eboot's load: before the first constructor)
        std::printf("[vita] BOOT-T %llu the first static constructor (the eboot loaded and relocated before it)\n",
                    static_cast<unsigned long long>(g_boot_ctor_us / 1000u));
        std::printf("[vita] BOOT-T %llu main entered\n", static_cast<unsigned long long>(boot_main_us / 1000u));
        for (int i = 0; i < boot_nsteps; ++i)
            std::printf("[vita] BOOT-T %llu %s\n", static_cast<unsigned long long>(boot_steps[i].us / 1000u), boot_steps[i].what);
        b3vita_boot_t("the run log open");
    }
    // PLAY only, before anything starts (vita_startup_check.cpp): the shader compiler, the disc's files and SYSTEM.CNF naming
    // SLUS_210.50. A problem: an error screen with the fix, then exit. OK: PLAY's --game is the folder found.
    if (play_why) {
        const std::string disc = b3vita::play_startup_check(kRoot);
        if (b3vita::set_game_arg(args, disc)) std::printf("[vita] RELEASE-1: --game %s (PLAY's disc folder)\n", disc.c_str());
        b3vita_boot_t("the startup check done");
    }
    char perfname[160];
    std::snprintf(perfname, sizeof perfname, "%s/logs/perf_%02d_%s.log", kRoot, index < 0 ? 0 : index, name.c_str());
    if (play_why) std::snprintf(perfname, sizeof perfname, "%s/logs/perf_play.log", kRoot);
    // No meter file in PLAY (its 1 Hz card writes); the run log stays
    if (!play_why) g_perf_fd = sceIoOpen(perfname, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);

    for (const std::string& kv : env) set_env(kv);
    // Per-session overrides without a rebuild: ux0:data/burnout3/native_env.txt (all items) and native_env_<NN>.txt (item NN),
    // one KEY=VALUE a line (# comments), applied after the plan item's own env; logged
    for (const std::string& path : {std::string(kRoot) + "/native_env.txt", std::string(kRoot) + "/native_env_" + std::to_string(index < 0 ? 0 : index) + ".txt"}) {
        const SceUID f = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
        if (f < 0) continue;
        std::string text;
        char buf[512];
        for (int n; (n = sceIoRead(f, buf, sizeof buf)) > 0;) text.append(buf, std::size_t(n));
        sceIoClose(f);
        std::size_t a = 0;
        while (a < text.size()) {
            std::size_t b = text.find('\n', a);
            if (b == std::string::npos) b = text.size();
            std::string line = text.substr(a, b - a);
            a = b + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (line.empty() || line[0] == '#' || line.find('=') == std::string::npos) continue;
            set_env(line);
            std::printf("[vita] env override (%s): %s\n", path.c_str(), line.c_str());
        }
    }
    // PLAY only: the settings page's Vita rows are read once from ux0:data/burnout3/vita_settings.ini into their switches,
    // each only when unset (native_env.txt > the ini > kDefaults). Safe mode takes safe_settings' values. B3VITA_TEST_BRIDGE=1
    // runs this in a plan item too, with the ini at B3VITA_TEST_SETTINGS_INI (seeded from B3VITA_TEST_SETTINGS_SEED).
    std::string playlog_detail = "-";   // (the play log's header: DETAIL as set)
    const char* test_ini = std::getenv("B3VITA_TEST_SETTINGS_INI");
    const bool test_bridge = !play_why && [] { const char* e = std::getenv("B3VITA_TEST_BRIDGE"); return e && *e == '1'; }() && test_ini && *test_ini &&
                             std::string(test_ini) != std::string(kRoot) + "/vita_settings.ini";
    if (test_bridge) {
        std::printf("[vita] REL-COVER test bridge: PLAY's settings bridge in a plan item (ini %s)\n", test_ini);
        if (const char* seed = std::getenv("B3VITA_TEST_SETTINGS_SEED"); seed && *seed) {
            std::string t = seed;
            for (char& c : t)
                if (c == '|') c = '\n';
            t += '\n';
            const bool ok = write_file(test_ini, t.data(), t.size());
            std::printf("[vita] REL-COVER test bridge: ini seeded (%u bytes) %s\n", unsigned(t.size()), ok ? "written" : "NOT written");
        }
    }
    if (play_why || test_bridge) {
        b3settings::Settings vs;
        const std::string ini = test_bridge ? std::string(test_ini) : std::string(kRoot) + "/vita_settings.ini";
        const std::string text = read_file(ini);
        const bool have = !text.empty();
        if (have) vs = b3settings::from_ini(text);
        const char* sm = std::getenv("B3_SAFE_MODE");
        bool safe = b3settings::start_run(b3settings::load_run_state(std::string(kRoot) + "/run_state.ini"), sm && std::strcmp(sm, "1") == 0).safe;
        if (sm && std::strcmp(sm, "0") == 0) safe = false;
        if (safe) vs = b3settings::safe_settings(vs);
        // BOOST BLUR SIZE Off (vita_blur_div 0) = B3VITA_GXM_ZOOMBLUR 0, DIV kept at 4. The bridge runs before kDefaults below,
        // which set a key only when unset, so kDefaults' ZOOMBLUR 1 never overrides the row.
        const bool blur_off = vs.vita_blur_div == 0;
        const std::string msaa = std::to_string(vs.vita_msaa), div = std::to_string(blur_off ? 4 : vs.vita_blur_div);
        const std::string dynq = std::to_string(std::clamp(vs.vita_dynq, 0, 1));   // (an old ini's 2 = AA only): GRAPHICS > VITA > DYNAMIC QUALITY
        const char* const kv[][2] = {
            {"B3VITA_MSAA", msaa.c_str()},
            {"B3VITA_GXM_ZOOMBLUR_DIV", div.c_str()},
            {"B3VITA_GXM_ZOOMBLUR", blur_off ? "0" : "1"},
            {"B3NATIVE_RADIAL_BLUR", vs.vita_speed_blur ? "100" : "0"},
            {"B3VITA_REAR_TOUCH", vs.vita_rear_touch ? "1" : "0"},
            {"B3VITA_DYNQ", dynq.c_str()},
        };
        for (const auto& k : kv) {
            if (const char* was = std::getenv(k[0])) {
                std::printf("[vita] VITA-SET bridge: %s=%s kept (set before the settings; the setting says %s)\n", k[0], was, k[1]);
                continue;
            }
            setenv(k[0], k[1], 1);
            std::printf("[vita] VITA-SET bridge: %s=%s (%s%s%s)\n", k[0], k[1], have ? "" : "the default: no file ", ini.c_str(),
                        safe ? ", safe mode" : "");   // the file actually read (a test item's own ini too)
        }
        // GRAPHICS > VITA > DETAIL: Performance = the drawn-only switches below (src/b3replay/view.h, pcsettings.cpp apply_view),
        // each only when unset; Full sets nothing
        std::printf("[vita] PERF-DETAIL: DETAIL %s (vita_detail %d, %s%s)\n", vs.vita_detail == 1 ? "Performance" : "Full", vs.vita_detail,
                    have ? "" : "the default: no file ", ini.c_str());
        const std::string detail_why = (have ? ini : std::string("the default")) + " DETAIL Performance";
        if (vs.vita_detail == 1) apply_perf_detail(detail_why.c_str());
        playlog_detail = vs.vita_detail == 1 ? "Performance" : "Full";
        // PLAY's main menu without MULTIPLAYER (one controller on the Vita; tools/native/pc_menu.h). Plan items leave it unset;
        // native_env.txt =0 shows it.
        if (!std::getenv("B3NATIVE_HIDE_MULTIPLAYER")) setenv("B3NATIVE_HIDE_MULTIPLAYER", "1", 1);
        std::printf("[vita] REL-POLISH: B3NATIVE_HIDE_MULTIPLAYER=%s (main menu MULTIPLAYER %s)\n", std::getenv("B3NATIVE_HIDE_MULTIPLAYER"),
                    std::strcmp(std::getenv("B3NATIVE_HIDE_MULTIPLAYER"), "1") == 0 ? "hidden" : "shown");
        // PLAY's main menu without ONLINE as well. Plan items leave it unset; native_env.txt =0 shows it.
        if (!std::getenv("B3NATIVE_HIDE_ONLINE")) setenv("B3NATIVE_HIDE_ONLINE", "1", 1);
        std::printf("[vita] REL-POLISH: B3NATIVE_HIDE_ONLINE=%s (main menu ONLINE %s)\n", std::getenv("B3NATIVE_HIDE_ONLINE"),
                    std::strcmp(std::getenv("B3NATIVE_HIDE_ONLINE"), "1") == 0 ? "hidden" : "shown");
        // PLAY's race pause menu without PHOTO MODE (it cannot be left on the Vita; native_play.cpp photo_row_wanted). Plan items
        // leave it unset; native_env.txt B3_PHOTO_ROW=1 shows it.
        if (!std::getenv("B3_PHOTO_ROW")) setenv("B3_PHOTO_ROW", "0", 1);
        std::printf("[vita] PHOTO-HIDE: B3_PHOTO_ROW=%s (pause menu PHOTO MODE %s)\n", std::getenv("B3_PHOTO_ROW"),
                    std::strcmp(std::getenv("B3_PHOTO_ROW"), "1") == 0 ? "shown" : "hidden");
    }
    // The performance test eboot (cmake -DB3VITA_PERF_BUILD=1) turns on the list below in PLAY, each only when unset
    // (native_env.txt KEY=0 turns one off); a plan item gets it with B3VITA_PERF_STACK=1. The default build applies none.
    // Some are not exact (picture only): CRASHFX_LITE, CRASHCAM_HALF, the PILEUP_RACE HUD pair.
    {
        static const char* const kPerfBuild[][2] = {
            {"B3NATIVE_CARSET_TAIL_HOLD", "1"},
            {"B3PORT_SCENE_FASTGRAB", "1"},
            {"B3PORT_SCENE_FASTALL", "1"},
            {"B3PORT_SCENE_MIRROR_BITS", "1"},
            {"B3PORT_SCENE_FASTALL_HELPER", "1"},
            {"B3NATIVE_PAD_MEMO", "1"},
            {"B3NATIVE_CRASHFX_LITE", "1"},
            {"B3NATIVE_CRASHCAM_HALF", "1"},
            {"B3NATIVE_PILEUP_RACE", "2"},
            {"B3NATIVE_PILEUP_RACE_HUDONLY", "1"},
            {"B3NATIVE_ROUTE_MOVIE_DROP", "1"},
        };
        const char* perf_why = nullptr;
#if defined(B3VITA_PERF_BUILD) && B3VITA_PERF_BUILD
        if (play_why) perf_why = "PERF-TEST build";
#endif
        if (const char* e = std::getenv("B3VITA_PERF_STACK"); !perf_why && e && !std::strcmp(e, "1")) perf_why = "PERF-STACK (B3VITA_PERF_STACK 1)";
        if (perf_why) {
            std::string line;
            for (const auto& kv : kPerfBuild) {
                if (!std::getenv(kv[0])) setenv(kv[0], kv[1], 1);
                line += std::string(line.empty() ? "" : " ") + kv[0] + "=" + std::getenv(kv[0]);
            }
            std::printf("[vita] %s: %s\n", perf_why, line.c_str());
        }
    }
    if (play_why || test_bridge) {   // ux0's free space, a warning only (vita_startup_check.h; never blocks)
        const char* w = std::getenv("B3VITA_FREE_WARN_MB");
        const std::string notice = b3vita::free_space_notice(kRoot, w ? std::atoi(w) : 300);
        if (!notice.empty() && !std::getenv("B3VITA_START_NOTICE")) setenv("B3VITA_START_NOTICE", notice.c_str(), 1);   // live.cpp's bubble
    }
    if (const char* e = std::getenv("B3VITA_PERF_DETAIL"); e && *e == '1') apply_perf_detail("B3VITA_PERF_DETAIL 1");
    if (const char* e = std::getenv("B3VITA_PERF_DETAIL"); e && *e == '1' && playlog_detail == "-") playlog_detail = "Performance(item)";
    // B3VITA_PLAYLOG (b3live/playlog.h, log only): the owner play-log eboot (cmake -DB3VITA_PLAYLOG_BUILD=1) turns it on in
    // PLAY when unset (native_env.txt B3VITA_PLAYLOG=0 turns it off); the default build leaves it off everywhere.
#if defined(B3VITA_PLAYLOG_BUILD) && B3VITA_PLAYLOG_BUILD
    if (play_why && !std::getenv("B3VITA_PLAYLOG")) {
        setenv("B3VITA_PLAYLOG", "1", 1);
        std::printf("[vita] PLAYLOG build (B3VITA_PLAYLOG_BUILD 1): B3VITA_PLAYLOG=1\n");
    }
#endif
    // B3NATIVE_FIRSTHIT_WARM=1: what the race's first contacts made mid-race (GPU buffers, pool memory, fragment programs) is
    // made at the load instead, through the FIRST-USE switches below. Each only when unset. Line "[vita] FIRSTHIT".
    if (const char* e = std::getenv("B3NATIVE_FIRSTHIT_WARM"); e && *e == '1') {
        static const char* const kFirstHit[][2] = {
            {"B3NATIVE_EFFECTS_PRESIZE", "1"},      // popcorn GPU 2048 sprites, particles 8192 vertices at the load
            {"B3VITA_DYNBUF_COPY_AT_MAKE", "1"},    // their DYNBUF copies made with them
            {"B3VITA_FPROG_CACHE", "1"},            // fragment programs learnt and made at loading screens
            {"B3NATIVE_SPEC_HULL_EARLY", "1"},      // the hull helpers started at the hook's install
        };
        for (const auto& k : kFirstHit) {
            if (const char* was = std::getenv(k[0])) {
                std::printf("[vita] FIRSTHIT: %s=%s kept (set before)\n", k[0], was);
                continue;
            }
            setenv(k[0], k[1], 1);
            std::printf("[vita] FIRSTHIT (B3NATIVE_FIRSTHIT_WARM 1): %s=%s\n", k[0], k[1]);
        }
    }
    // The Vita's defaults, applied when neither the item / args.txt nor env.txt set the switch (KEY=<value> there wins).
    {
        static const char* const kDefaults[][2] = {
            {"B3VITA_AUDIO_OUT", "1"},              // the sound out
            {"B3NATIVE_SIXTY_HYBRID", "0"},         // the paced reprojection off: steady 1-VBlank flips
            {"B3NATIVE_EVENT_WAKE", "0"},           // the feed / lag bound / scene wait / render loop poll
            {"B3NATIVE_FAST_CLOCK", "0"},           // steady_clock in the shared now_ns helpers and the pacer
            {"B3NATIVE_FX_OFFCORE", "1"},           // the pre-fog effects on their helper (not exact; looks the same)
            {"B3NATIVE_POPCORN_GPU", "1"},          // crash debris expanded on the GPU
            {"B3NATIVE_FX_DUE_STALE", "1"},         // a crash frame draws the last particles / sparks build instead of rebuilding on the render thread
            {"B3NATIVE_PILEUP_PARTCAP", "0"},   // no frozen parts in Crash Mode (they looked too light)
            {"B3NATIVE_PILEUP_HALFHUD", "1"},
            {"B3NATIVE_PILEUP_HALFSOUND", "1"},
            {"B3NATIVE_CATCHUP", "3"},              // game speed always real time
            {"B3NATIVE_REALTIME", "1"},    // real-time game speed at any frame rate (no slow motion)
            {"B3VITA_CARSHADER_FIX", "1"},    // car_f_18877923's libshacccg crash took the next 15 compiles with it
            {"B3NATIVE_AI_SUBSTEP", "1"},    // AI racers substepped (no twitching)
            {"B3NATIVE_PHYS_SUBSTEP", "1"},  // race physics (contacts, world cache) at the PS2's 1/60 step: no cars through cars
            {"B3NATIVE_PHYS_SUBSTEP_PARTSKIP", "1"},  // WHEEL-RESPAWN: a respawn's released body parts skip the frame's later sub-steps as on the PS2 (measured: 17 / 17 reattached wheels at rest, 4 / 4 off without)
            {"B3NATIVE_SPARKS_FEED_KICK", "1"},    // (exact)
            {"B3NATIVE_POPCORN_PACK2", "1"},    // (exact)
            {"B3NATIVE_FX_CRASH_LEVELS", "1,1"},    // lower particles for 60 in crashes; full detail while driving
            {"B3NATIVE_FRAMERATE_LOAD", "1"},    // the frame rate's Auto mode on measured load (exact)
            {"B3NATIVE_CAPTURE_JOIN_DEFER", "1"},    // (exact)
            {"B3NATIVE_CRASH_SUBSTEP", "1"},    // Crash Mode cars substepped (none in the ground)
            {"B3NATIVE_REALTIME_SPAN_PREV", "1"},    // fewer repeated / zero-alpha steps (with SIXTY_PACE_SPANS)
            {"B3NATIVE_SIXTY_PACE_SPANS", "1"},
            {"B3VITA_SPLASH", "2"}, {"B3VITA_CARSCAN_ASYNC", "1"}, {"B3VITA_CARSCAN_CACHE", "1"},    // the game's own loading screen at once
            {"B3NATIVE_MEMFIX", "1"},
            {"B3NATIVE_BIG_CHUNKS", "1"},    // big chunks for the route load (an OOM on load)
            {"B3_CAR_SET_SIBLING", "1"},    // traffic models loaded at the loading screen, not mid-race
            {"B3NATIVE_CARSET_GAME", "1"},    // the game's car set at the loading screen (no in-race model loads)
            {"B3NATIVE_CARSET_GAME_BASE_FLOOR_MB", "16"},   // heap floor for the car set at the loading screen
            {"B3NATIVE_CATCHUP_SCOPE", "racecrash"},    // catch-up only in races / crashes
            {"B3NATIVE_CATCHUP_IDLE_DRAIN", "1"},    // the catch-up debt drains when idle
            {"B3NATIVE_PADCTX_SPAN", "1"},    // fewer false crash presses
            {"B3NATIVE_IMPACT_REPRESS_FLAG", "1"},
            {"B3NATIVE_SPARKS_PRESIZE", "1"},    // no spark buffer growth in a race pass
            {"B3NATIVE_CATCHUP_SPIKE_MS", "50"},    // a one-off hitch is dropped, not caught up
            {"B3NATIVE_RT_PACE", "1"},              // (exact)
            {"B3NATIVE_FRAMERATE_GPU_MS", "60"},    // Auto moves on catch-up and late flips only (a GPU rule held 58 fps races at 30)
            {"B3NATIVE_FRAMERATE_UP_GPU_MS", "60"},
            {"B3NATIVE_FRAMERATE_CATCHUP", "0"},    // Auto: late flips only
            {"B3NATIVE_FRAMERATE_QUICK_MS", "4000"},
            {"B3NATIVE_PARWORLD", "1"}, {"B3NATIVE_PARWORLD_PREDICT_RAD", "1"}, {"B3NATIVE_AUDIO_DEFER", "1"}, {"B3NATIVE_TRAFFICDRAW_LITE", "1"}, {"B3NATIVE_HOOK_ENVCACHE", "1"}, {"B3NATIVE_EMIT_EDIT", "1"}, {"B3NATIVE_CAR_LEAN", "1"}, {"B3NATIVE_CORONA_SIGCONST", "1"},
            {"B3NATIVE_G2D_FAST", "1"}, {"B3PORT_SCENE_HUD_TRIM", "1"},   // cheaper 2D / HUD steps
            {"B3NATIVE_FRAME_INTO", "1"},   // (exact)
            {"B3NATIVE_FRAME_INPLACE", "1"},   // (exact)
            {"B3NATIVE_TRAIL_OFFSCREEN", "1"},   // (exact)
            {"B3NATIVE_MEMLOG_QUIET", "1"},   // log only: the memory logs wait for the race end
            {"B3NATIVE_LOAD_CARQ", "1"},   // the car set loaded on workers
            {"B3NATIVE_SPEC_HULL", "1"},
            {"B3NATIVE_SPEC_HULL_THREADS", "2"},
            {"B3NATIVE_SPEC_HULL_KEEP", "1"},
            {"B3NATIVE_SPEC_HULL_PRIO_AT", "158"},
            {"B3NATIVE_PILEUP_GOV", "31"},
            {"B3NATIVE_PILEUP_GOV_CAP", "6"},
            {"B3NATIVE_FEED_DIRECT", "0"},          // records queued to the feed decoder
            {"B3_SPU_WORKER_WAKE", "0"},            // the split worker polls every 1 ms (AUDIOFAST=2 only)
            {"B3NATIVE_AUDIO_BLOCK", "256"},        // (exact)
            {"B3NATIVE_MPEG_PREWARM", "1"},        // the movie decoder's tables made at boot, not at the first menu movie
            {"B3NATIVE_ROUTE_KEY", "1"},            // the cheap cache key
            {"B3VITA_REAR_TOUCH", "0"},             // no rear-touch L2 / R2 by default
            {"B3NATIVE_AUDIO_CUSHION_MS", "125"},   // the output queue's target 125 ms
            {"B3NATIVE_AUDIO_STRETCH", "6"},        // the sound read up to 6 % slower while the queue is low
            {"B3NATIVE_SIXTY_REPROJ", "0"},         // whole frames, not warped
            {"B3NATIVE_PARTICLES_DUE", "1"},        // particles built for each frame's own tick
            {"B3NATIVE_DYNRES", "0"},               // every frame at full 960x544, crashes too
            {"B3NATIVE_DYNRES_CRASH", "0"},
            {"B3NATIVE_DYNRES_CHECK", "0"},
            {"B3VITA_DYNQ", "0"},                   // dynamic quality off unless the settings row (the bridge above) or an item says
            {"B3VITA_DYNQ_CHECK", "0"},             // no readback check after a level switch in play (a hitch)
            {"B3VITA_GXM_DYNBUF", "2"},             // moving geometry in 2 copies
            {"B3VITA_GXM_DYNBUF_FENCE", "gpu"},     // dynbuf writes wait for the GPU, not the flip
            {"B3NATIVE_PCPAGE_PROBE_CACHE", "1"},  // the settings page probe cache
            {"B3NATIVE_PAGE_HIDE_FE", "1"},        // the covered front end not built under the settings page
            {"B3NATIVE_SCHED_JUMP", "0.15"},      // smoother displayed motion step
            {"B3NATIVE_HULL", "1"},               // (exact)
            {"B3NATIVE_PREP_CORE", "013"}, {"B3NATIVE_PREP_RAISE_SAFE", "2"}, {"B3NATIVE_TICK_REUSE", "1"},   // (exact)
            {"B3NATIVE_PREP_PRIO_AT", "161"},
            {"B3VITA_GPU_FULLONE_CHECK3D", "1"}, {"B3VITA_GPU_PBLEND_EXACT", "3"},   // the present's x k as two exact blend layers in the one-scene frame
            {"B3NATIVE_HUD_KEYS_CACHE", "1"}, {"B3NATIVE_HUD_KEYS_SAVE", "1"}, {"B3NATIVE_HUD_WARM_LOAD", "1"}, {"B3NATIVE_HUD_WARM_EARLY", "1"}, {"B3NATIVE_HUD_WARM_LOAD_N", "32"},   // (exact)
            {"B3VITA_GXM_2D_STATS_OFF", "1"}, {"B3VITA_GXM_DRAWPROF", "0"},   // (exact: the 2D statistics and per-draw profiler only fed log lines)
            {"B3VITA_LONGFLIP", "5"},   // log only: a flip of 5+ VBlanks prints its causes (b3live/longflip.h)
            {"B3NATIVE_DEFORM", "1"},             // (exact)
            {"B3NATIVE_RESPOND", "1"},            // (exact)
            {"B3NATIVE_NEAREST", "1"},            // (exact)
            {"B3NATIVE_HULLTRIS", "1"},           // (exact)
            {"B3NATIVE_VU0_FAST", "1"},           // (exact)
            {"B3NATIVE_COSTSINK", "1"},           // (exact)
            {"B3NATIVE_NEW_OVERFLOW", "1"},       // oversized new requests to memblocks when the heap has no hole
            {"B3VITA_GXM_ZOOMBLUR", "1"},           // the game's boost blur
            {"B3VITA_GXM_ZOOMBLUR_DIV", "4"},       // quarter-size buffers (2: the PS2's half size)
            {"B3VITA_START_CHECKS", "0"},           // the race's first frame without its two one-off checks
            {"B3NATIVE_MOVIE_GPUCSC", "0"},   // off: the menu movie's colour conversion on the CPU
            // the PS2's blur buffer is half the frame (320 x 224 of 640 x 448)
            {"B3NATIVE_RADIAL_BLUR", "100"},   // the speed radial blur at the PS2's amount (BLUR-4; the bridge sets it from SPEED BLUR)
            {"B3VITA_GXM_ZOOMBLUR_ONE", "1"},   // the blur chain as one scene (BLUR-4)
            {"B3VITA_MSAA_BLUR", "1"},          // blurred frames keep MSAA (BLUR-4)
            {"B3VITA_GXM_ZOOMBLUR_VARY", "1"},  // the speed blur's taps as varyings (FX-1: +0.8-1.2 fps, the same samples)
            {"B3VITA_GXM_SUN", "1"},            // the PS2's sun corona and lens flare (FX-1; never drawn on the Vita before)
            {"B3VITA_GXM_MAPBLUR", "1"},        // the World Tour map's zoom blur (FX-1; front end only)
            {"B3VITA_GXM_SKY_AMASK", "1"},      // the clouds keep the frame alpha, as the PS2 (SKY-BLUR: the specular whitened the cloudy skies)
            {"B3VITA_MEM_GUARD_QUIT", "1"},     // MEM-GUARD ends the game cleanly (PERF-LOAD 2: the old exit hung the next launch)
            {"B3VITA_GPU_CARP8", "1"},          // car textures at one level, P8, shared indices (PAINT-TEX, owner option (a): ~40 MB on EU P2_V1)
            {"B3NATIVE_LOAD_TEXQ", "2"},        // route textures on the load's workers (PERF-LOAD: race loads 17-24 s -> 12-15 s)
            {"B3NATIVE_ROUTE_EARLY", "1"},          // the race route loaded early
            {"B3NATIVE_FAST_ROUTE", "1"},           // the fast route load (no loading-screen freeze)
            {"B3NATIVE_CARSET_SLICE", "12"},        // traffic car models loaded ~12 ms a frame (the loading screen keeps moving)
            {"B3NATIVE_ROOM_AHEAD", "1"},           // the showroom loaded ahead
            {"B3NATIVE_PCPAGE_FAST", "0"},          // off: suspected of freezing the game on entering settings
            {"B3NATIVE_FE_HOLD", "2"},              // menus a locked 30, 2-VBlank flips
            {"B3NATIVE_FE_ADOPT", "1"},             // the worker's newest built tick, no rebuild on the render thread
            {"B3NATIVE_FE_PREP_PRIO", "159"},       // the menu 2D worker above the render / movie threads
            {"B3VITA_SHADER_CHECKS_OFF", "1"},      // car select's one-off shader checks off
            {"B3NATIVE_GLOBE_FAST", "1"},           // (exact)
            {"B3NATIVE_FE_PREP_CORES", "3"},        // the menu 2D worker on core 3
            {"B3NATIVE_SPARKS_CUT", "1"}, {"B3NATIVE_SPARKS_FAST", "1"}, {"B3NATIVE_SPARKS_DUE", "1"},   // (exact)
            {"B3NATIVE_POPCORN_PRIO", "-2"}, {"B3NATIVE_FEED_LOCK_BOOST", "1"}, {"B3NATIVE_SPARKS_DUE_PRIO", "-2"},   // the sparks helper above the loop it blocks
              // helper priorities: popcorn arrays built on the helpers
            {"B3NATIVE_MPEG_PIPE_CORE", "0123"}, {"B3NATIVE_MPEG_BPAR_CORE", "0123"},   // scheduling only
            {"B3NATIVE_IM3D_FAST", "1"}, {"B3NATIVE_FILL_NEON", "1"}, {"B3NATIVE_GLOBE_TABLE", "1"},   // (exact)
            {"B3NATIVE_LAG_TEXRELIEF", "1"},       // no lag-bound wait on the globe exit
            {"B3NATIVE_STATIC_EMIT_AUTO", "1"},    // (exact)
            {"B3NATIVE_MOVIE_LAZYGUEST", "1"},     // (exact)
            {"B3NATIVE_FE_UPLOAD_LATE", "1"}, {"B3NATIVE_MOVIE_ZEROCOPY_POOL", "24"},   // front-end uploads late; a 24-block movie pool
            {"B3NATIVE_GLOBE_FUSE", "1"},          // (exact)
            {"B3NATIVE_PIPE_HEAD_LEND", "1"},      // (exact)
            {"B3VITA_METER_QUIET", "1"},           // the meter's beat off the loop's core
            {"B3NATIVE_SPU_FAST", "1"},            // (exact)
            {"B3NATIVE_AUDIO_PRIO_AT", "157"},     // rwa_audio above the fx helpers
            {"B3VITA_GXM_REC_DEDUP", "1"},         // (exact)
            {"B3NATIVE_MPEG_IDCT_NOZERO", "1"},    // (exact)
            {"B3NATIVE_MPEG_VLC3", "1"}, {"B3NATIVE_MPEG_IDCT4", "1"},   // (exact)
            {"B3NATIVE_ROUTECACHE_NOBUF", "1"}, {"B3NATIVE_ROUTE_KEY_FILE", "1"},   // (exact)
            {"B3NATIVE_MPEG_NOSTRIPS", "1"}, {"B3NATIVE_MPEG_MC2", "1"}, {"B3NATIVE_MPEG_PLD", "1"},   // (exact)
            {"B3NATIVE_TRICLIP", "1"},             // func_00272EA0's triangle clip as one exact host function
            {"B3VITA_GXM_2D_LAZY", "1"},            // (exact)
            {"B3_LOD_HOLD", "1"},                   // the LOD gap fix for DETAIL Full too
            {"B3NATIVE_TOP_BIG_KB", "64"},          // big blocks to the top region
            {"B3NATIVE_TOP_KEEP_MB", "8"},
            {"B3NATIVE_RACE_EXIT_EVICT", "3"},      // car files + HUD textures freed at a race's exit
            {"B3NATIVE_MEM_RETRY", "1"},            // a failed load retried, then given up cleanly
            {"B3NATIVE_ROUTE_JOIN_LATE", "1"},      // the route join late (same bytes, same order)
            {"B3NATIVE_FAST_ROUTE_TOP", "1"},       // the fast route uses the top region
        };
        for (const auto& kv : kDefaults)
            if (!std::getenv(kv[0])) {
                setenv(kv[0], kv[1], 1);
                std::printf("[vita] AUD-1 default: %s=%s\n", kv[0], kv[1]);
            }
    }
    playlog_prepare(play_why ? "PLAY" : name.c_str(), playlog_detail);   // B3VITA_PLAYLOG=1: the file (rotated) and header
    // B3VITA_TEST_THROW_S=<s> (a test only): a worker thread throws an uncaught std::bad_alloc <s> seconds from here, to see
    // the crash note and exit on the device
    if (const char* e = std::getenv("B3VITA_TEST_THROW_S"); e && std::atoi(e) > 0) {
        const int s = std::atoi(e);
        std::printf("[vita] REL-2 crash test (B3VITA_TEST_THROW_S %d): an uncaught std::bad_alloc on a worker thread in %d s\n", s, s);
        std::fflush(stdout);
        std::thread([s] {
            std::this_thread::sleep_for(std::chrono::seconds(s));
            std::printf("[vita] REL-2 crash test: throwing now\n");
            std::fflush(stdout);
            throw std::bad_alloc();
        }).detach();
    }
    // B3VITA_START_CHECKS=0: the race's first frame skips the instancing and mid-scene flush checks (each two whole frames
    // offscreen: a long first frame). The features stay on. An item's own setting wins.
    if (const char* e = std::getenv("B3VITA_START_CHECKS"); e && *e == '0')
        for (const char* k : {"B3VITA_GXM_INST_VERIFY", "B3VITA_GPU_MSFLUSH_VERIFY"})
            if (!std::getenv(k)) {
                setenv(k, "0", 1);
                std::printf("[vita] FREEZE-60 B3VITA_START_CHECKS 0: %s=0\n", k);
            }
    // B3VITA_SHADER_CHECKS_OFF=1: the first car frame skips the CARVENV / SHCUT one-off shader checks (a stall entering car
    // select); the twins are used as before. B3NATIVE_MEMFIX=1 turns on the menu-memory fixes after a race (the race's route
    // and pool freed when the menus load, movie blocks from a memblock first, the real-headroom floor, HEAP_FLOOR_MB 24).
    if (const char* e = std::getenv("B3NATIVE_MEMFIX"); e && *e == '1') {
        static const char* const kMemfix[][2] = {
            {"B3NATIVE_RACE_EXIT_CLEAR", "1"}, {"B3NATIVE_RACE_EXIT_CLEAR_HEADROOM_MB", "0"},
            {"B3NATIVE_MOVIE_ZC_MEMBLOCK_FIRST", "1"}, {"B3NATIVE_MOVIE_ZEROCOPY_HEADROOM", "1"}, {"B3VITA_HEAP_FLOOR_MB", "24"},
        };
        for (const auto& kv : kMemfix) {
            const char* was = std::getenv(kv[0]);
            if (was && *was) {
                std::printf("[vita] MEMFIX (B3NATIVE_MEMFIX 1): %s=%s kept (set by the item / env.txt; MEMFIX's %s)\n", kv[0], was, kv[1]);
                continue;
            }
            setenv(kv[0], kv[1], 1);
            std::printf("[vita] MEMFIX (B3NATIVE_MEMFIX 1): %s=%s\n", kv[0], kv[1]);
        }
    }
    if (const char* e = std::getenv("B3VITA_SHADER_CHECKS_OFF"); e && *e == '1')
        for (const char* k : {"B3VITA_GPU_CARVENV_VERIFY", "B3VITA_GPU_SHCUT_VERIFY"})
            if (!std::getenv(k)) {
                setenv(k, "0", 1);
                std::printf("[vita] FE-60 WP-6 B3VITA_SHADER_CHECKS_OFF 1: %s=0\n", k);
            }
    // B3NATIVE_CORE_LAYOUT=<n>: a fixed core / priority layout through the workers' own placement switches (timing only).
    // 1: the submitter first on core 2 at 158; audio / SPU2 / fx helpers at 161. 2: 1 + audio off core 2, tick-prep at 158,
    // the feed decoder off core 1.
    if (const char* cl = std::getenv("B3NATIVE_CORE_LAYOUT"); cl && *cl && std::atoi(cl) > 0) {
        const int layout = std::atoi(cl);
        static const char* const kL1[][2] = {
            {"B3NATIVE_RENDER_PIPE_CORE", "2"}, {"B3NATIVE_RENDER_PIPE_PRIO", "-2"},
            {"B3NATIVE_AUDIO_CORE", "123"},     {"B3NATIVE_AUDIO_PRIO_AT", "161"},
            {"B3_SPU_WORKER_CORE", "123"},      {"B3_SPU_WORKER_PRIO_AT", "161"},
            {"B3NATIVE_PARTICLES_DUE_PRIO", "1"}, {"B3NATIVE_POPCORN_PRIO", "1"}, {"B3NATIVE_FX_OFFCORE_PRIO", "1"},
        };
        static const char* const kL2[][2] = {
            {"B3NATIVE_AUDIO_CORE", "013"}, {"B3_SPU_WORKER_CORE", "013"},
            {"B3NATIVE_PREP_PRIO_AT", "158"}, {"B3NATIVE_FEED_CORE", "03"},
        };
        auto put = [&](const char* k, const char* v) {
            const char* was = std::getenv(k);
            std::printf("[vita] R3 core layout %d (B3NATIVE_CORE_LAYOUT): %s=%s (was %s)\n", layout, k, v, was && *was ? was : "unset");
            setenv(k, v, 1);
        };
        if (layout == 1 || layout == 2)
            for (const auto& kv : kL1) put(kv[0], kv[1]);
        if (layout == 2)
            for (const auto& kv : kL2) put(kv[0], kv[1]);
        if (layout > 2) std::printf("[vita] R3 core layout %d (B3NATIVE_CORE_LAYOUT): unknown, nothing changed\n", layout);
    }
    // The rear touch panel's L2 / R2 stays off in scripted items unless set (a hand on the back would change a run)
    if (index >= 0 && !std::getenv("B3VITA_REAR_TOUCH")) setenv("B3VITA_REAR_TOUCH", "0", 1);
    // B3VITA_PLAY_METER=1: the meter's file in PLAY too, its lines written every 10 s
    if (const char* pm = std::getenv("B3VITA_PLAY_METER"); play_why && g_perf_fd < 0 && pm && *pm == '1') {
        g_perf_batch_us = 10000000ull;
        g_perf_fd = sceIoOpen(perfname, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        std::printf("[vita] PLAY meter (B3VITA_PLAY_METER 1): %s %s (written every 10 s)\n", perfname, g_perf_fd >= 0 ? "open" : "NOT opened");
    }
    alog_start(logname);
    b3vita_boot_t("the switches set");
    // B3VITA_SPLASH (unset: 1 in PLAY, 0 in plan items): 1 "loading..." text, 2 the game's own first loading screen as kept
    // from an earlier start (also B3VITA_BOOT_HOLD=1 / B3VITA_BOOT_FRAME=1 unless set), 0 none. A CPU-drawn CDRAM framebuffer
    // until GXM's first flip; the boot watcher frees it. B3VITA_BOOT_LATE_PREWARM=1: the MPEG prewarm after the first flip.
    const int splash_mode = [&] {
        const char* e = std::getenv("B3VITA_SPLASH");
        return e && *e ? (*e == '1' ? 1 : *e == '2' ? 2 : 0) : play_why != nullptr ? 1 : 0;
    }();
    const bool splash_want = splash_mode != 0;
    if (splash_mode == 2) {
        setenv("B3VITA_BOOT_HOLD", "1", 0);
        setenv("B3VITA_BOOT_FRAME", "1", 0);
        std::printf("[vita] BOOT-3 (B3VITA_SPLASH 2): B3VITA_BOOT_HOLD %s, B3VITA_BOOT_FRAME %s\n", std::getenv("B3VITA_BOOT_HOLD"),
                    std::getenv("B3VITA_BOOT_FRAME"));
    }
    const bool late_prewarm = [] { const char* e = std::getenv("B3VITA_BOOT_LATE_PREWARM"); return e && *e == '1'; }();
    bool prewarm_by_watcher = false;
    if (splash_want || splash_early || late_prewarm || boot_t_on()) {
        const SceUID th = sceKernelCreateThread("b3boot", boot_watch_thread, 0x48, 0x8000, 0, SCE_KERNEL_CPU_MASK_USER_2, nullptr);
        if (th >= 0) {
            BootWatch w{};
            // (already on the screen; the watcher frees it whatever B3VITA_SPLASH now says)
            w.splash = splash_early || (splash_want && b3vita_gxm_flips && b3vita::splash_show(splash_mode));
            w.late_prewarm = late_prewarm;
            if (w.splash && !splash_early) b3vita_boot_t("the splash on the screen");
            if (late_prewarm) std::printf("[vita] BOOT-LATE (B3VITA_BOOT_LATE_PREWARM 1): the MPEG prewarm after GXM's first flip\n");
            if (sceKernelStartThread(th, sizeof w, &w) >= 0) {
                prewarm_by_watcher = late_prewarm;
            } else {   // (not started: the splash's block is kept; it is replaced on the screen by GXM's first flip)
                std::printf("[vita] BOOT-SPLASH: the boot watcher did not start%s\n", w.splash ? ": the splash's block kept" : "");
                sceKernelDeleteThread(th);
            }
        } else {
            // (the splash is already up; its block is kept: freeing a block the display may still scan is not safe)
            std::printf("[vita] BOOT-SPLASH: no boot watcher thread (0x%08X): %s%s\n", unsigned(th),
                        splash_early ? "the early splash's block kept (2 MB CDRAM)" : "no splash", late_prewarm ? ", the prewarm now" : "");
        }
    }
    {
        SceDateTime dt{};
        sceRtcGetCurrentClockLocalTime(&dt);
        std::snprintf(g_tag, sizeof g_tag, "L%02d%02d%02d", dt.hour, dt.minute, dt.second);
    }
    const char* beat_spec = std::getenv("B3VITA_BEAT");
    beat_open(beat_spec ? beat_spec : B3VITA_BEAT_DEFAULT);
    if (const char* pin = std::getenv("B3VITA_PIN")) g_pin_game = std::atoi(pin);
    // B3VITA_MAIN_CORE=<0..2>: this (the main) thread on that user core alone: native_play runs the renderer's loop
    // here (b3r_run_main), so with B3VITA_PIN=1 the picture build keeps it off the game thread's core
    if (const char* mc = std::getenv("B3VITA_MAIN_CORE"); mc && *mc >= '0' && *mc <= '2')
        sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, pin_mask(*mc - '0'));
    if (const char* tf = std::getenv("B3VITA_TLS_FAST"); tf && std::atoi(tf) != 0) {
        b3vita::g_tls_fast = b3vita::tls_fast_check();
        std::printf("[vita] thread_local fast path: %s\n", b3vita::g_tls_fast ? "on" : "OFF (the TLS slot is not where expected)");
    }
    if (host_slot) std::printf("[vita] host thread state: TLS slot 0x%X\n", b3host::detail::kHostThreadSlot);
    else std::printf("[vita] host thread state: thread_local (TLS slot 0x%X OFF: %s)\n", b3host::detail::kHostThreadSlot, host_slot_why);
    if (old_root_moved > 0) std::printf("[vita] data folder: %d entries moved from ux0:data/b3native to %s (the rename)\n", old_root_moved, kRoot);

    // The start's ARM set (timed above) and the env's ARM / bus clocks (unset: no call, no line)
    if (const char* cl = std::getenv("B3VITA_CLOCK_LOG"); cl && *cl == '1')
        std::printf("[clock] set arm 444 MHz at the start: 0x%08X in %u us\n", unsigned(arm_boot_r), unsigned(arm_boot_us));
    b3vita_clock_set(0, 0, nullptr);
    b3vita_clock_set(2, 0, nullptr);
    std::printf("[vita] Burnout 3 native, Vita build; run %d '%s'; eboot %s; ARM %d MHz, bus %d, GPU %d; heap %u MB\n", index,
                name.c_str(), eboot_id().c_str(), scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
                scePowerGetGpuClockFrequency(), unsigned(B3_VITA_HEAP_MB));
    b3vita_new_init();          // (each default 0; the anchor line always)
    b3vita_load_arena_init();   // (B3NATIVE_LOAD_ARENA, default 0): low in the heap, before the game allocates
    {   // FPSCR at the start (bits 23:22 RMode: 0 nearest, 1 +inf, 2 -inf, 3 zero; 24 FZ; 25 DN; 26 AHP; 4:0 and 7 the
        // cumulative exception flags)
        static const char* const kRMode[4] = {"nearest", "plus-inf", "minus-inf", "zero"};
        std::printf("[vita] FPSCR at start 0x%08X: rounding %s, flush-to-zero %u, default NaN %u, AHP %u, flags 0x%02X\n",
                    unsigned(fpscr_start), kRMode[(fpscr_start >> 22) & 3], unsigned((fpscr_start >> 24) & 1),
                    unsigned((fpscr_start >> 25) & 1), unsigned((fpscr_start >> 26) & 1), unsigned(fpscr_start & 0x9F));
    }
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
    std::printf("[vita] mode: NATIVE (not exact), stage mask %s, B3_PS2_FLOAT %d, B3_BOUNCE_CANARY %d\n", B3NM_STR(B3NM_MASK),
                int(B3_PS2_FLOAT), int(B3_BOUNCE_CANARY));
#else
    std::printf("[vita] mode: exact\n");
#endif
    {   // the memory left beside the heap (user main memory, CDRAM: the GPU's pools and the renderer's offscreen targets)
        SceKernelFreeMemorySizeInfo fm{};
        fm.size = sizeof fm;
        if (sceKernelGetFreeMemorySize(&fm) >= 0)
            std::printf("[vita] free memory: user %d MB, CDRAM %d MB, phycont %d MB\n", fm.size_user >> 20, fm.size_cdram >> 20,
                        fm.size_phycont >> 20);
    }
    for (const std::string& kv : env) std::printf("[vita] env %s\n", kv.c_str());
    std::string line = "[vita] args:";
    for (const std::string& a : args) line += " " + a;
    std::printf("%s\n", line.c_str());
    if (play_why) {
        std::printf("[vita] PLAY mode (launch %d: %s; B3VITA_PLAN_COUNT %d): free play, the player's pad, no time limit, the owner "
                    "defaults (the 60 mode, 960, the paced reprojection, sound out), saves in %s, no test card\n",
                    index, play_why, b3vita::plan_count(), std::getenv("B3NATIVE_SAVES_ROOT") ? std::getenv("B3NATIVE_SAVES_ROOT") : "(none)");
        std::fflush(stdout);
    }
    beat("[vita] run %d '%s' starting", index, name.c_str());
    // The first start: the shader cache built before the game goes on, the screen up now (the splash's buffer)
    if (play_why && b3vita_shader_build_begin && b3vita_shader_build_begin(eboot_id().c_str())) {
        sceDisplayWaitVblankStart();
        sceDisplayWaitVblankStart();
        b3vita::draw_shader_wait(0, 0);
    }

    if (name == "done") {
        std::printf("[vita] the plan is done (%d runs); nothing to run\n", index);
        beat("[exit] plan done");
        std::fflush(stdout);
        alog_end();
        sceKernelExitProcess(0);
        return 0;
    }

    if (name == "bench") {   // micro-benchmarks only (vita_bench.cpp)
        const std::uint64_t b0 = now_us();
        // The bench's own heartbeat every 5 s: the session's guard relaunches an app it hears nothing from for 60 s
        std::atomic<bool> bench_done{false};
        std::thread bench_hb([&bench_done, b0] {
            while (!bench_done.load()) {
                for (int i = 0; i < 20 && !bench_done.load(); ++i) sceKernelDelayThread(250000);
                if (!bench_done.load()) beat("hb bench t=%.1f", double(now_us() - b0) / 1e6);
            }
        });
        const int brc = b3vita::run_bench();
        bench_done = true;
        bench_hb.join();
        std::fflush(stdout);
        beat("[exit] bench returned %d after %.1f s", brc, double(now_us() - b0) / 1e6);
        alog_end();
        perf_close();
        sceKernelExitProcess(brc);
        return brc;
    }

    // B3NATIVE_MPEG_PREWARM=1 (src/native/mpeg2_decoder.h): the movie decoder's first-use tables on their own thread from
    // here, not on the game thread at the first menu movie
    if (!prewarm_by_watcher) b3native::mpeg2_prewarm_start();   // (the boot watcher's, after GXM's first flip)

    // The test card (not in PLAY). B3VITA_TEST_CARD=0 writes none, =corrupt flips every 61st byte past 8 KB, =trunc its first
    // 4 KB only. A plan item never uses the player's card folder: its folder is ux0:data/burnout3/card_items.
    if (const char* sr = std::getenv("B3NATIVE_SAVES_ROOT"); sr && !play_why && std::string(sr) == std::string(kRoot) + "/card") {
        set_env("B3NATIVE_SAVES_ROOT=" + std::string(kRoot) + "/card_items");
        std::printf("[vita] OWNER-CARD: a plan item's saves in %s/card_items, not the player's card/\n", kRoot);
    }
    const char* test_card = std::getenv("B3VITA_TEST_CARD");
    // B3VITA_TEST_CARD=keep writes the card only when the folder has none
    const bool keep_card = test_card && !std::strcmp(test_card, "keep") && [] {
        const char* card = std::getenv("B3NATIVE_SAVES_ROOT");
        SceIoStat st;
        return card && sceIoGetstat((std::string(card) + "/profile-1.sav").c_str(), &st) >= 0;
    }();
    if (keep_card) std::printf("[vita] test card: kept (B3VITA_TEST_CARD keep: %s/profile-1.sav from the last run)\n", std::getenv("B3NATIVE_SAVES_ROOT"));
    if (const char* card = std::getenv("B3NATIVE_SAVES_ROOT"); card && b3vita::card_size() > 0 && !play_why && !keep_card && !(test_card && !std::strcmp(test_card, "0"))) {
        const std::string f = std::string(card) + "/profile-1.sav";
        sceIoMkdir(card, 0777);
        std::vector<unsigned char> img(static_cast<const unsigned char*>(b3vita::card_data()),
                                       static_cast<const unsigned char*>(b3vita::card_data()) + b3vita::card_size());
        const bool corrupt = test_card && !std::strcmp(test_card, "corrupt"), trunc = test_card && !std::strcmp(test_card, "trunc");
        if (corrupt)
            for (std::size_t i = 8192; i < img.size(); i += 61) img[i] ^= 0x5A;
        if (trunc) img.resize(std::min<std::size_t>(img.size(), 4096));
        const bool ok = write_file(f, img.data(), img.size());
        std::printf("[vita] test card: %s (%u bytes%s) %s\n", f.c_str(), unsigned(img.size()), corrupt ? ", corrupted (ROBUST-1)" : trunc ? ", cut to 4 KB (ROBUST-1)" : "",
                    ok ? "written" : "NOT written");
    } else if (test_card && !std::strcmp(test_card, "0")) {
        std::printf("[vita] test card: none written (B3VITA_TEST_CARD 0: a fresh install's card folder)\n");
    }

    // The core sampler (B3VITA_CORESAMP=1), started before the meter reads its counts
    std::thread coresamp;
    if (const char* ce = std::getenv("B3VITA_CORESAMP"); ce && *ce == '1') {
        g_coresamp_on = true;
        if (const char* us = std::getenv("B3VITA_CORESAMP_US"); us && *us) {
            const long n = std::strtol(us, nullptr, 10);
            if (n >= 200 && n <= 100000) g_coresamp_us = unsigned(n);
        }
        if (const char* cr = std::getenv("B3VITA_CORESAMP_READY"); cr && *cr == '1') g_coresamp_ready = true;
        if (const char* cc = std::getenv("B3VITA_CORESAMP_CORES"); cc && *cc) g_coresamp_cores = cc;
        coresamp = std::thread(coresamp_main);
    }
    if (g_coresamp_on)
        std::printf("[vita] core sampler (WP-1, B3VITA_CORESAMP): on (thread coresamp, priority 0x40, every %u us (B3VITA_CORESAMP_US): \"cs\" on the hb line%s)\n", g_coresamp_us,
                    g_coresamp_ready ? "; READY samples as /r<n> (B3VITA_CORESAMP_READY 1)" : "");
    else
        std::printf("[vita] core sampler (WP-1, B3VITA_CORESAMP): off\n");
    std::printf("[vita] power log (WP-1, B3VITA_POWER_LOG): %s\n",
                [] { const char* e = std::getenv("B3VITA_POWER_LOG"); return e && *e == '1'; }() ? "on (\"pw\" on every 10th hb line)" : "off");
    // B3VITA_METER_LIGHT=1 (meter_light_loop): the meter's heavy part on a worker below the game. B3VITA_METER_QUIET=1: no lift,
    // short lock holds. B3VITA_METER_SECTIONS=1: section times on the hb line.
    if (const char* ms = std::getenv("B3VITA_METER_SECTIONS"); ms && *ms == '1') {
        g_meter_sections = 1;
        std::printf("[vita] RACE-60 meter sections (B3VITA_METER_SECTIONS 1): \"sec=\" on the hb line (us: this line's thr / cnt / mi / "
                    "mem / ext | the last beat's wr / grd / m1 (mi, stk, stkn, cen) / th | hi (the meter's 0x40 part), hold (meterw lifted))\n");
    }
    const bool meter_quiet = [] { const char* e = std::getenv("B3VITA_METER_QUIET"); return e && *e == '1'; }();
    if (meter_quiet) {
        g_meter_quiet = 1;
        if (const char* se = std::getenv("B3VITA_METER_STACK_EVERY"); se && *se) {
            const int k = std::atoi(se);
            if (k >= 1 && k <= 600) g_meter_stack_every = k;
        }
        std::printf("[vita] RACE-60 meter quiet (B3VITA_METER_QUIET 1): the light split implied; meterw never lifted to 0x40, the thread "
                    "lists copied under the lock, the stacks read in 64 KB pieces, mallinfo once a beat, the stack guard every %d beats in a "
                    "race (B3VITA_METER_STACK_EVERY), meterw off core 1 (B3VITA_METER_QUIET_CORES)\n", g_meter_stack_every);
    }
    if (const char* ml = std::getenv("B3VITA_METER_LIGHT"); meter_quiet || (ml && *ml == '1')) {
        g_meter_light = 1;
        if (const char* mp = std::getenv("B3VITA_METER_LIGHT_PRIO"); mp && *mp) {
            const int pr = std::atoi(mp);
            if (pr >= 162 && pr <= 191) g_meter_light_prio = pr;
        }
        if (g_perf_fd >= 0 && g_perf_batch_us == 0) g_perf_batch_us = 10000000ull;
        std::printf("[vita] RACE-60 meter light (B3VITA_METER_LIGHT 1): power tick, MEM-GUARD and the low-memory state at 0x40; "
                    "hb / th lines, the stack guard and the census on thread meterw at priority %d; perf log written every %llu s\n",
                    g_meter_light_prio, static_cast<unsigned long long>(g_perf_batch_us / 1000000ull));
    }
    std::thread meter(meter_main);
    // B3VITA_PROF_CTX=1|<VBlanks> (a measurement): B3VITA_PROF's and B3VITA_RPROF's samples by race context (other / race /
    // start / crash / wreck; <VBlanks> > 1: the start's length, default 3600)
    if (const char* pc = std::getenv("B3VITA_PROF_CTX"); pc && *pc && *pc != '0') {
        const char* pe = std::getenv("B3VITA_PROF");
        const char* re = std::getenv("B3VITA_RPROF");
        if ((pe && *pe && *pe != '0') || (re && *re && *re != '0')) b3rmark::g_ctx_on = 1;
        std::printf("[vita] CRASH-CPU sampler contexts (B3VITA_PROF_CTX %s): %s\n", pc,
                    b3rmark::g_ctx_on ? "on (other / race / start / crash / wreck; B3VITA_PROF rows and B3VITA_RPROF kinds by context)"
                                      : "off (neither B3VITA_PROF nor B3VITA_RPROF is on)");
    }
    std::thread prof;
    if (const char* pe = std::getenv("B3VITA_PROF"); pe && *pe && *pe != '0') {
        g_self = new ProfTable;
        g_pair = new ProfTable;
        g_incl = new ProfTable;
        g_prof_from_v = std::strtoull(pe, nullptr, 10) > 1 ? std::strtoull(pe, nullptr, 10) : 0;   // B3VITA_PROF=<VBlank>: from there
        if (const char* sp = std::getenv("B3VITA_PROF_SPLIT")) g_prof_split = std::strtoull(sp, nullptr, 10);
        if (const char* su = std::getenv("B3VITA_PROF_UNTIL")) g_prof_until = std::strtoull(su, nullptr, 10);
        char pb[160];
        std::snprintf(pb, sizeof pb, "%s/logs/prof_%02d_%s", kRoot, index < 0 ? 0 : index, name.c_str());
        g_prof_base = pb;
        prof = std::thread(prof_main);
    }
    std::printf("[vita] sampling profiler (B3VITA_PROF): %s\n", prof.joinable() ? "on (thread prof, priority 0x40, every ~1 ms)" : "off");
    std::thread rprof;
    if (const char* re = std::getenv("B3VITA_RPROF"); re && *re && *re != '0') {   // this thread runs the renderer's loop
        g_rp = new RpTable;
        for (unsigned kd = 0; kd < (b3rmark::g_ctx_on ? b3rmark::kCtxCount : 4u); ++kd) g_rpk[kd] = new RpTable;   // (or 5 contexts)
        g_rp_uid = sceKernelGetThreadId();
        g_rp_from = std::strtoull(re, nullptr, 10) > 1 ? std::strtoull(re, nullptr, 10) : 0;
        if (const char* u = std::getenv("B3VITA_RPROF_UNTIL")) g_rp_until = std::strtoull(u, nullptr, 10);
        char pb[160];
        std::snprintf(pb, sizeof pb, "%s/logs/rprof_%02d_%s.txt", kRoot, index < 0 ? 0 : index, name.c_str());
        g_rp_path = pb;
        b3rmark::g_tp = b3rmark::tp();
        // B3VITA_RPROF_SUB=1: the render pipe's submitter followed instead of this thread (renderpipe.h place())
        if (const char* rs = std::getenv("B3VITA_RPROF_SUB"); rs && *rs == '1') {
            b3rmark::g_follow = 1;
            b3rmark::g_tp = 1;   // (no thread marks until the submitter runs)
        }
        rprof = std::thread(rprof_main);
    }
    std::printf("[vita] render-thread marker sampler (WP-H, B3VITA_RPROF): %s (TPIDRURO 0x%08x)%s\n",
                rprof.joinable() ? (b3rmark::g_follow ? "on (thread rprof, core 1, priority 0x40, every ~1 ms)" : "on (thread rprof, core 2, priority 0x40, every ~1 ms)")
                                 : "off",
                unsigned(b3rmark::tp()), b3rmark::g_follow ? "; HV-REC B3VITA_RPROF_SUB 1: following the render pipe's submitter once it runs" : "");
    std::thread fprof;
    if (const char* fe = std::getenv("B3VITA_FPROF"); fe && *fe && *fe != '0') {
        g_fp_from = std::strtoull(fe, nullptr, 10) > 1 ? std::strtoull(fe, nullptr, 10) : 0;
        if (const char* u = std::getenv("B3VITA_FPROF_UNTIL")) g_fp_until = std::strtoull(u, nullptr, 10);
        fprof = std::thread(fprof_main);
    }
    std::printf("[vita] feed decoder sampler (WP-B, B3VITA_FPROF): %s\n", fprof.joinable() ? "on (thread fprof, core 2, priority 0x40, every ~1 ms)" : "off");
    // B3VITA_AVC_PROBE=1 (vita_avcprobe.cpp): the H.264 hardware decoder's init / caps / teardown report before the game
    // (its own thread; 30 s watchdog); =2 the probe alone, then exit
    if (const char* ap = std::getenv("B3VITA_AVC_PROBE"); ap && (*ap == '1' || *ap == '2')) {
        static const char* volatile avc_step = "start";
        static std::string avc_summary;
        static std::atomic<bool> avc_done{false};
        std::printf("[vita] avcprobe (B3VITA_AVC_PROBE %c): starting\n", *ap);
        std::fflush(stdout);
        std::thread avc([] {
            avc_summary = b3vita::avc_probe(&avc_step);
            avc_done = true;
        });
        const std::uint64_t a0 = now_us();
        while (!avc_done.load() && now_us() - a0 < 30000000ull) sceKernelDelayThread(20000);
        if (!avc_done.load()) {
            avc.detach();
            std::printf("[vita] avcprobe watchdog: no result after 30 s, hung at step '%s'; the app exits\n", avc_step);
            beat("[exit] avcprobe hung at step '%s'", avc_step);
            std::fflush(stdout);
            alog_end();
            perf_close();
            sceKernelExitProcess(3);
            return 3;
        }
        avc.join();
        std::printf("%s (%.1f s)\n", avc_summary.c_str(), double(now_us() - a0) / 1e6);
        beat("%s", avc_summary.c_str());
        std::fflush(stdout);
        if (*ap == '2') {
            beat("[exit] avcprobe done (B3VITA_AVC_PROBE 2)");
            alog_end();
            perf_close();
            sceKernelExitProcess(0);
            return 0;
        }
    }
    std::vector<char*> argv;
    static char prog[] = "native_play";
    argv.push_back(prog);
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    const std::uint64_t t0 = now_us();
    int rc = 1;
    // B3VITA_GXM=1: the GPU path (vita_gxm.cpp: the movie pictures on the screen for now)
    const bool gxm = [] { const char* e = std::getenv("B3VITA_GXM"); return e && *e == '1'; }() && b3vita::gxm::start();
    b3vita_boot_t("the game starts (native_play)");
    try {
        rc = b3_native_play_main(int(argv.size()) - 1, argv.data());
    } catch (const std::exception& e) {
        std::printf("[vita] native_play threw: %s\n", e.what());
        std::fflush(stdout);
        crash_note("native_play threw an exception", e.what());
    }
    if (const std::uint64_t q = g_guard_quit_us.load()) {   // MEM-GUARD's clean end (B3VITA_MEM_GUARD_QUIT 1)
        std::printf("[vita] MEM-GUARD: native_play ended %.1f s after the guard asked (rc %d -> 3)\n", double(now_us() - q) / 1e6, rc);
        rc = 3;
    }
    if (rc != 0 && !g_crash_noted.load()) {   // an error end
        char rl[120];
        std::snprintf(rl, sizeof rl, "native_play returned %d (the run log's last lines say why)", rc);
        std::fflush(stdout);
        crash_note("native_play ended with an error code", rl);
    }
    const double secs = double(now_us() - t0) / 1e6;
    if (gxm) b3vita::gxm::stop();
#if B3VITA_PGO_GEN
    {   // the PGO profile (B3VITA_PGO=gen, vita_pgo.cpp): every unit's counters, once, while the meter still beats
        const std::string pp = std::string(kRoot) + "/pgo.stream";
        std::uint64_t bytes = 0;
        const std::uint64_t d0 = now_us();
        const int units = b3vita::pgo_dump(pp.c_str(), &bytes);
        std::printf("[vita] PGO profile: %d units, %llu bytes -> %s (%.1f s)\n", units, static_cast<unsigned long long>(bytes),
                    pp.c_str(), double(now_us() - d0) / 1e6);
        beat("[vita] PGO profile: %d units, %llu bytes", units, static_cast<unsigned long long>(bytes));
    }
#endif
    g_meter_stop = true;
    meter.join();
    if (coresamp.joinable()) {
        g_coresamp_stop = true;
        coresamp.join();
    }
    if (fprof.joinable()) {
        g_fp_stop = true;
        fprof.join();
        fprof_report();
    }
    if (rprof.joinable()) {
        g_rp_stop = true;
        rprof.join();
        b3rmark::g_tp = 1;
        rprof_write(true);
    }
    if (prof.joinable()) {
        g_prof_stop = true;
        prof.join();
        const std::string pp = g_prof_base + ".txt";
        prof_write(pp.c_str());
        if (!g_prof_pending_a.empty()) prof_put((g_prof_base + "_a.txt").c_str(), g_prof_pending_a);   // the window never ended
        std::printf("[vita] profile: %llu samples (%llu with no game thread running) -> %s\n", static_cast<unsigned long long>(g_prof_samples),
                    static_cast<unsigned long long>(g_prof_idle), pp.c_str());
    }
    std::printf("[vita] native_play returned %d after %.1f s; VBlank %llu, polls %llu\n", rc, secs,
                static_cast<unsigned long long>(b3native::platform::vblank_count()),
                static_cast<unsigned long long>(b3gv_native::poll_count()));
    beat("[exit] native_play returned %d after %.1f s; VBlank %llu", rc, secs,
         static_cast<unsigned long long>(b3native::platform::vblank_count()));
    std::fflush(stdout);
    alog_end();
    perf_close();
    sceKernelExitProcess(rc);
    return rc;
}
