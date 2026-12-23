// platform_movie.cpp -- the movies without the IPU: Sony libmpeg (sceMpeg*) and the SDK sample's ViBuf (viBuf*), the
// two libraries CGtVideoDecoder drives, replaced natively.
//   Prepare: viBufCreate(vb, data 1 MB, tags, 16 units, 0, 0); sceMpegCreate(mp, work, size); three callbacks (1 no
//            data, 2 stop DMA, 3 restart DMA); viBufReset; sceMpegReset; feeds 0x80000 bytes (BeginPut, the file's
//            read into ptr0, EndPut later) and waits for viBufCount > 0x10000.
//   Update:  feeds 0x10000 more while the file is idle; sceMpegGetPicture(mp, slot picture, mb count) up to twice
//   NodataCallback: called by libmpeg when the IPU's input runs dry; feeds or, at the file's end (+0x4C), sets +0x4D
//            (the movie ends after this picture) and puts 0x10000 more bytes.
#include "mpeg2_decoder.h"
#include "mpeg_dsp.h"
#include "platform.h"

#include "b3host/call.h"
#include "b3host/movie_lazy.h"       // B3NATIVE_MOVIE_LAZYGUEST (the deferred copy into the guest's slot)
#include "b3host/movie_pictures.h"   // the pictures written, for the capture
#include "b3host/movie_serial.h"     // B3NATIVE_MOVIE_NOGUEST
#include "b3host/native_backend.h"
#include "b3live/core_mask.h"   // the decode-ahead worker's cores
#include "b3live/fe_cores.h"    // the reconstruction thread's front-end placement
#include "b3live/game_waits.h"  // the copy timer (B3NATIVE_GAME_WAITS=2)
#include "platform_disc.h"      // B3NATIVE_MPEG_BENCH reads the movie from the disc

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__linux__) && !defined(__vita__)
#include <signal.h>     // B3_LAZYGUEST_TRAP (the PC's proof of the read set)
#include <sys/mman.h>
#include <unistd.h>
#endif

#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
extern "C" volatile int b3host_phase;   // src/b3host/hw.cpp: the host phase for the Vita's sampler
extern "C" void b3vita_movie_picture(const std::uint8_t* strips, std::uint32_t bytes, int mbw, int mbh) __attribute__((weak));
#endif

namespace b3native::platform {
namespace {

using b3host::CallArgs;
using b3host::CallResult;
using b3host::gaddr;

void ret(CallResult& r, std::int32_t v) {
    r = CallResult{};
    r.v0 = b3host::detail::gpr64(b3host::detail::sext32(static_cast<std::uint32_t>(v)));
}
gaddr arg(const CallArgs& a, unsigned k) { return a.gpr[k].w[0]; }
gaddr cached(gaddr p) { return p & 0x0FFFFFFFu; }   // the uncached (0x20000000) / accelerated (0x30000000) mirrors

constexpr std::uint32_t kUnit = 0x10000u;

// B3NATIVE_MOVIE_LOG=1: a line per movie start / end (pictures, the VBlank) on stderr
bool movie_log() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MOVIE_LOG"); return e && *e && *e != '0'; }();
    return on;
}

// B3NATIVE_MOVIE_AHEAD=<n> (default 3; 0 off): each movie's pictures decoded ahead on a worker thread, at most n not
// yet taken
int movie_ahead() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MOVIE_AHEAD"); return e && *e ? std::max(0, std::atoi(e)) : 3; }();
    return n;
}
bool mpeg_fe5() {   // (mpeg2_decoder.cpp's switch, for the line)
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_FE5"); return !(e && *e == '0'); }();
    return on;
}
bool mpeg_fe6() {   // (mpeg2_decoder.cpp's switch, for the lines)
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_FE6"); return mpeg_fe5() && !(e && *e == '0'); }();
    return on;
}
bool mpeg_fe7() {   // (mpeg2_decoder.cpp's switch, for the line)
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_FE7"); return !(e && *e == '0'); }();
    return on;
}
void movie_worker_init() {
#if defined(__vita__)
    const b3live::CoreSpec spec = b3live::core_spec(std::getenv("B3NATIVE_MOVIE_CORE"), "02");
    unsigned mask = spec.mask;
    if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) mask = 0;
    int prio = 160;
    if (const char* e = std::getenv("B3NATIVE_MOVIE_PRIO"); e && *e) prio = std::atoi(e);
    if (prio < 64 || prio > 191 || sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio) < 0) prio = -1;
    static bool told = false;
    if (!told) {
        told = true;
        char ctext[16];
        std::printf("platform: movieahead worker (B3NATIVE_MOVIE_AHEAD %d): core %s, priority %d\n", movie_ahead(), b3live::core_text(mask, ctext), prio);
        std::fflush(stdout);
    }
    // the meter's thread map. every worker named, not only the first (the label sat inside the once-only line above:
    // each later movie's new worker printed as "?")
    b3live::thread_label("movie");
#endif
}

// B3NATIVE_MPEG_BENCH=N (default 0; 1..20) -- the first B3NATIVE_MPEG_BENCH_PICTURES (default 60) pictures of
// B3NATIVE_MPEG_BENCH_FILE
int bench_passes() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MPEG_BENCH"); return e && *e ? std::clamp(std::atoi(e), 0, 20) : 0; }();
    return n;
}
std::uint64_t bench_at() {
    static const std::uint64_t v = [] { const char* e = std::getenv("B3NATIVE_MPEG_BENCH_AT"); return e && *e ? std::strtoull(e, nullptr, 10) : 0ull; }();
    return v;
}
bool g_bench_started = false;   // (the game thread's: sceMpegCreate / sceMpegGetPicture)
void bench_thread_init() {
#if defined(__vita__)
    const b3live::CoreSpec spec = b3live::core_spec(std::getenv("B3NATIVE_MPEG_BENCH_CORE"), "02");
    unsigned mask = spec.mask;
    if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) mask = 0;
    int prio = 160;
    if (const char* e = std::getenv("B3NATIVE_MPEG_BENCH_PRIO"); e && *e) prio = std::atoi(e);
    if (prio < 64 || prio > 191 || sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio) < 0) prio = -1;
    char ctext[16];
    std::printf("platform: MENU-30 P2 MPEG_BENCH thread: core %s, priority %d\n", b3live::core_text(mask, ctext), prio);
    std::fflush(stdout);
    b3live::thread_label("mpegbench");
#endif
}
void bench_start(bool alone) {
    if (g_bench_started) return;
    g_bench_started = true;
    const char* fe = std::getenv("B3NATIVE_MPEG_BENCH_FILE");
    const std::string file = fe && *fe ? fe : "TRACKS/_FEMAIN.M2V";
    int pictures = 60;
    if (const char* e = std::getenv("B3NATIVE_MPEG_BENCH_PICTURES"); e && *e) pictures = std::clamp(std::atoi(e), 1, 600);
    disc::File f;   // (opened here, on the game thread; read on the bench's)
    if (!f.open(file)) {
        std::printf("platform: MENU-30 P2 MPEG_BENCH: %s is not on the disc; no bench\n", file.c_str());
        std::fflush(stdout);
        return;
    }
    char what[48];
    if (alone) std::snprintf(what, sizeof what, "alone");
    else std::snprintf(what, sizeof what, "during (VBlank %llu)", static_cast<unsigned long long>(kernel().vblanks));
    std::printf("platform: MENU-30 P2 MPEG_BENCH (B3NATIVE_MPEG_BENCH %d): %s, %d pictures of %s (%llu bytes), %s\n", bench_passes(),
                what, pictures, file.c_str(), static_cast<unsigned long long>(f.size), alone ? "the game thread waits" : "on its own thread");
    std::fflush(stdout);
    std::thread th([f, file, pictures, w = std::string(what)] {
        bench_thread_init();
        constexpr std::size_t kCap = std::size_t(8) << 20, kChunk = std::size_t(256) << 10;
        std::vector<std::uint8_t> es;
        std::size_t cut = 0;
        while (es.size() < f.size && es.size() < kCap) {
            const std::size_t old = es.size();
            const std::size_t n = std::min<std::size_t>({kChunk, std::size_t(f.size - old), kCap - old});
            es.resize(old + n);
            f.read(old, es.data() + old, n);
            cut = mpeg2_bench_cut(es.data(), es.size(), pictures);
            if (cut) break;
        }
        if (cut) es.resize(cut);
        else std::printf("platform: MENU-30 P2 MPEG_BENCH: %s has fewer than %d pictures in its first %zu bytes; all of them benched\n",
                         file.c_str(), pictures, es.size());
        mpeg2_bench(es.data(), es.size(), bench_passes(), w.c_str());
        std::printf("platform: MENU-30 P2 MPEG_BENCH: done (%s)\n", w.c_str());
        std::fflush(stdout);
    });
    if (alone) th.join();
    else th.detach();
}

// B3NATIVE_MPEG_SPLIT: the worker decoder's reconstruction thread.
#if defined(__vita__)
b3live::fe_cores::Placement& split_place() {
    static b3live::fe_cores::Placement p;
    return p;
}
#endif
std::atomic<int> g_split_tid{-1}, g_split_prio{-1};                 // the reconstruction thread, its priority
std::atomic<std::uint64_t> g_boosts{0}, g_boost_refused{0};         // (movie_split_boost below)
void movie_split_init() {
#if defined(__vita__)
    const b3live::CoreSpec spec = b3live::core_spec(std::getenv("B3NATIVE_MPEG_SPLIT_CORE"), "2");
    unsigned mask = spec.mask;
    if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) mask = 0;
    int prio = 161;
    if (const char* e = std::getenv("B3NATIVE_MPEG_SPLIT_PRIO"); e && *e) prio = std::atoi(e);
    if (prio < 64 || prio > 191 || sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio) < 0) prio = -1;
    split_place().set("movie reconstruction thread", mask, prio, prio);
    g_split_prio.store(prio, std::memory_order_relaxed);   // its own priority (race and front end alike)
    g_split_tid.store(sceKernelGetThreadId(), std::memory_order_release);
    char ctext[16];
    std::printf("platform: FE-7 movie reconstruction thread (B3NATIVE_MPEG_SPLIT 1): core %s, priority %d\n", b3live::core_text(mask, ctext), prio);
    std::fflush(stdout);
    b3live::thread_label("mpeg_split");   // the meter's thread map
    split_place().apply();
#endif
}
void movie_split_tick() {
#if defined(__vita__)
    split_place().apply();
#endif
}
// B3NATIVE_JOIN_BOOST=1: while the parse thread (the movie worker) waits for the reconstruction thread (the ring full,
// a drain)
void movie_split_boost(int on) {
#if defined(__vita__)
    const int tid = g_split_tid.load(std::memory_order_acquire), own = g_split_prio.load(std::memory_order_relaxed);
    if (tid < 0 || own < 0) return;
    static thread_local bool boosted = false;
    if (on) {
        const int mine = sceKernelGetThreadCurrentPriority();
        if (mine >= 64 && mine < own) {
            if (sceKernelChangeThreadPriority(tid, mine) >= 0) {
                boosted = true;
                g_boosts.fetch_add(1, std::memory_order_relaxed);
            } else g_boost_refused.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (boosted) {
        boosted = false;
        sceKernelChangeThreadPriority(tid, own);
    }
#else
    (void)on;
#endif
}

// B3NATIVE_MPEG_PIPE: the worker's pipeline thread (each decoded picture's conversion and hand-over while the worker
// decodes the next).
void movie_pipe_init() {
#if defined(__vita__)
    const b3live::CoreSpec spec = b3live::core_spec(std::getenv("B3NATIVE_MPEG_PIPE_CORE"), "13");
    unsigned mask = spec.mask;
    if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) mask = 0;
    int prio = 161;
    if (const char* e = std::getenv("B3NATIVE_MPEG_PIPE_PRIO"); e && *e) prio = std::atoi(e);
    if (prio < 64 || prio > 191 || sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio) < 0) prio = -1;
    static bool told = false;
    if (!told) {
        told = true;
        char ctext[16];
        std::printf("platform: FE-10 movie pipeline thread (B3NATIVE_MPEG_PIPE 1): core %s, priority %d\n", b3live::core_text(mask, ctext), prio);
        std::fflush(stdout);
    }
    b3live::thread_label("mpeg_pipe");   // the meter's thread map (every pipeline thread, not the first only)
#endif
}
// B3NATIVE_MPEG_BPAR: the B helper thread (a B picture decoded and converted while the worker decodes the next
// pictures).
int mpeg_bpar();   // (below)
void movie_bpar_init() {
#if defined(__vita__)
    const b3live::CoreSpec spec = b3live::core_spec(std::getenv("B3NATIVE_MPEG_BPAR_CORE"), "123");
    unsigned mask = spec.mask;
    if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) mask = 0;
    int prio = 161;
    if (const char* e = std::getenv("B3NATIVE_MPEG_BPAR_PRIO"); e && *e) prio = std::atoi(e);
    if (prio < 64 || prio > 191 || sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio) < 0) prio = -1;
    static bool told = false;
    if (!told) {
        told = true;
        char ctext[16];
        std::printf("platform: FE-11 movie B helper thread (B3NATIVE_MPEG_BPAR %d): core %s, priority %d\n", mpeg_bpar(), b3live::core_text(mask, ctext), prio);
        std::fflush(stdout);
    }
    b3live::thread_label("mpeg_bpar");   // the B helpers in the meter's thread map (were "?")
#endif
}
int mpeg_bpar() {   // (mpeg2_decoder.cpp's switch, for the line; with the pipeline only; the helpers' count)
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MPEG_BPAR"); return e && *e ? std::clamp(std::atoi(e), 0, 3) : 1; }();
    return n;
}
bool mpeg_pipe() {   // (mpeg2_decoder.cpp's switch, for the line)
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_PIPE"); return !(e && *e == '0'); }();
    return on;
}

struct Ring {
    gaddr data = 0;
    std::uint32_t size = 0;    // bytes (units x 64 KB)
    std::uint32_t read = 0;    // the next byte the decoder takes
    std::uint32_t count = 0;   // bytes put and not yet decoded
    std::uint64_t total = 0;
};
std::map<gaddr, Ring> g_rings;   // by the ViBuf's address

struct Movie {
    Mpeg2Decoder dec;
    Mpeg2Decoder::AheadStats told;   // the counts at the last line
    gaddr cb_fn[4] = {}, cb_data[4] = {};
    std::uint64_t pictures = 0;
    bool end = false;
    std::vector<std::uint8_t> rgba, strips;
    Ring* ring = nullptr;   // the ring its data comes from (the one ViBuf a CGtVideoDecoder owns)
    gaddr ring_at = 0;
};
std::map<gaddr, std::unique_ptr<Movie>> g_movies;   // by the sceMpeg's address

// the ViBuf's fields as the SDK's own code would leave them (no reader so far besides viBuf*; kept for a capture)
void publish(gaddr vb, const Ring& r) {
    const std::uint32_t units = r.count / kUnit, part = r.count % kUnit;
    const std::uint32_t start = (r.read / kUnit) % std::max(1u, r.size / kUnit);
    b3host::store<std::int32_t>(vb + 0x0C, static_cast<std::int32_t>(start));
    b3host::store<std::int32_t>(vb + 0x10, static_cast<std::int32_t>(units));
    b3host::store<std::int32_t>(vb + 0x14, static_cast<std::int32_t>(part));
    b3host::store<std::uint32_t>(vb + 0x48, static_cast<std::uint32_t>(r.total));
    b3host::store<std::uint32_t>(vb + 0x4C, static_cast<std::uint32_t>(r.total >> 32));
}
Ring& ring_of(const char* who, gaddr vb) {
    const auto it = g_rings.find(vb);
    if (it == g_rings.end()) stub_unexpected(who, "a ViBuf viBufCreate did not make");
    return it->second;
}
Movie& movie_of(const char* who, gaddr mp) {
    const auto it = g_movies.find(mp);
    if (it == g_movies.end()) stub_unexpected(who, "an sceMpeg sceMpegCreate did not make");
    return *it->second;
}
// the movie whose ring a ViBuf is (CGtVideoDecoder's pair: the sceMpeg at the ViBuf - 0x48; see ring_for)
Movie* movie_of_ring(gaddr vb) {
    const auto it = g_movies.find(vb - 0x48);
    return it == g_movies.end() ? nullptr : it->second.get();
}
// the ring's bytes [from, from + n) (wrapping) to the movie's decode-ahead worker
void ahead_put(Movie& m, const Ring& g, std::uint32_t from, std::uint32_t n) {
    if (n == 0 || g.size == 0 || movie_ahead() <= 0) return;
    static std::vector<std::uint8_t> tmp;
    tmp.resize(n);
    const std::uint32_t at = from % g.size, first = std::min(n, g.size - at);
    b3host::copy_from_guest(tmp.data(), g.data + at, first);
    if (first < n) b3host::copy_from_guest(tmp.data() + first, g.data, n - first);
    m.dec.put(tmp.data(), n);
}
// a line per movie stream (at its reset / delete) when the worker did anything since the last
void ahead_line(Movie& m, gaddr mp, const char* at) {
    const Mpeg2Decoder::AheadStats s = m.dec.ahead_stats();
    const std::uint64_t taken = s.taken - m.told.taken, in_place = s.in_place - m.told.in_place;
    if (taken + in_place == 0) return;
    const std::uint64_t waits = s.waits - m.told.waits;
    const double wait_ms = s.wait_ms - m.told.wait_ms;
    std::printf("platform: movieahead: sceMpeg 0x%08X (%s, VBlank %llu): %llu pictures from the worker, %llu decoded in place; "
                "%llu waits for the worker, %.1f ms in all (%.1f ms each), the longest %.1f ms (since start); %llu mismatches%s%s\n",
                mp, at, static_cast<unsigned long long>(kernel().vblanks), static_cast<unsigned long long>(taken),
                static_cast<unsigned long long>(in_place), static_cast<unsigned long long>(waits), wait_ms,
                waits ? wait_ms / double(waits) : 0.0, s.wait_max_ms, static_cast<unsigned long long>(s.mismatch - m.told.mismatch),
                s.off != m.told.off ? "; off: " : "", s.off != m.told.off ? s.why.c_str() : "");
    // the worker's own time a picture (B3NATIVE_MPEG_FE5) and, with B3NATIVE_MPEG_STAGES, its stages
    if (const std::uint64_t wp = s.w_pictures - m.told.w_pictures; wp != 0) {
        std::printf("platform: FE-5 movie worker (B3NATIVE_MPEG_FE5 %d, B3NATIVE_MPEG_FE6 %d): %llu pictures, decode %.2f ms + strips %.2f ms a picture; "
                    "buffers %llu reused, %llu made (since start)\n",
                    mpeg_fe5() ? 1 : 0, mpeg_fe6() ? 1 : 0, static_cast<unsigned long long>(wp), (s.w_decode_ms - m.told.w_decode_ms) / double(wp),
                    (s.w_strips_ms - m.told.w_strips_ms) / double(wp), static_cast<unsigned long long>(s.w_pooled),
                    static_cast<unsigned long long>(s.w_fresh));
        // the pictures decoded with the reconstruction thread: decode (wall) = the parse thread's work + its waits; the
        // reconstruction thread's busy time; the strips (two halves, wall); prediction blocks across an edge
        if (const std::uint64_t ws = s.w_split - m.told.w_split; ws != 0 || s.w_linear != m.told.w_linear) {
            const double k = ws ? 1.0 / double(ws) : 0.0;
            std::printf("platform: FE-7 movie split (B3NATIVE_MPEG_SPLIT, B3NATIVE_MPEG_FE7 %d, B3NATIVE_MOVIE_LINEAR %d): %llu pictures split: "
                        "decode %.2f ms a picture (parse thread waited %.2f of it), reconstruction thread %.2f ms busy a picture, "
                        "strips %.2f ms (two halves); %llu linear images; %llu edge blocks (since start)\n",
                        mpeg_fe7() ? 1 : 0, b3host::movie_linear_on() ? 1 : 0, static_cast<unsigned long long>(ws),
                        (s.w_split_decode_ms - m.told.w_split_decode_ms) * k, (s.w_split_wait_ms - m.told.w_split_wait_ms) * k,
                        (s.w_split_recon_ms - m.told.w_split_recon_ms) * k, (s.w_split_strips_ms - m.told.w_split_strips_ms) * k,
                        static_cast<unsigned long long>(s.w_linear - m.told.w_linear), static_cast<unsigned long long>(s.w_edge));
        }
        // the images sampled in place (B3NATIVE_MOVIE_ZEROCOPY: in GPU-mapped blocks, cleaned by the platform: the
        // Vita's GXM device) and their cleans; the side fills the worker made (B3NATIVE_MOVIE_FILL)
        {
            const b3host::MovieImagePool& ip = b3host::movie_image_pool();
            const std::uint64_t wm = s.w_mapped - m.told.w_mapped;
            static const bool csc2 = [] { const char* e = std::getenv("B3NATIVE_MPEG_CSC2"); return !(e && *e == '0'); }();
            static const bool boost = [] { const char* e = std::getenv("B3NATIVE_JOIN_BOOST"); return e && *e && *e != '0'; }();
            const std::uint64_t wf = s.w_fill - m.told.w_fill;
            std::printf("platform: FE-8 movie (B3NATIVE_MOVIE_ZEROCOPY %d, B3NATIVE_MPEG_CSC2 %d, B3NATIVE_MOVIE_FILL %d, B3NATIVE_JOIN_BOOST %d): "
                        "%llu of %llu pictures' images sampled in place (GPU-mapped, cleaned), clean %.3f ms a picture; %llu side fills made, "
                        "blur %.3f ms a picture; images made %llu mapped, %llu on the heap; cleans %llu, %llu failed; %llu boosts, %llu refused "
                        "(since start)\n",
                        b3host::movie_zerocopy(), csc2 ? 1 : 0, b3host::movie_fill_on() ? 1 : 0, boost ? 1 : 0, static_cast<unsigned long long>(wm),
                        static_cast<unsigned long long>(wp), wm ? (s.w_clean_ms - m.told.w_clean_ms) / double(wm) : 0.0,
                        static_cast<unsigned long long>(wf), wf ? (s.w_fill_ms - m.told.w_fill_ms) / double(wf) : 0.0,
                        static_cast<unsigned long long>(ip.made.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(ip.heap.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(ip.cleaned.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(ip.unclean.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_boosts.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_boost_refused.load(std::memory_order_relaxed)));
        }
        // the pipeline (B3NATIVE_MPEG_PIPE): pictures converted by the pipeline thread; the worker's decode
        {
            const std::uint64_t pp = s.w_pipe - m.told.w_pipe;
            const double k = 1.0 / double(wp), kp = pp ? 1.0 / double(pp) : 0.0;
            static const bool regs = [] { const char* e = std::getenv("B3NATIVE_FILL_REGS"); return !(e && *e == '0'); }();
            std::printf("platform: FE-10 movie pipeline (B3NATIVE_MPEG_PIPE %d, B3NATIVE_FILL_REGS %d): %llu of %llu pictures converted on the "
                        "pipeline thread, %.2f ms a picture there; the worker: decode %.2f ms, waited %.2f ms for the pipeline thread, "
                        "%.2f ms at the gate (lead full) a picture, waited for input bytes %llu times, %.1f ms in all; %llu side fills summed in "
                        "the registers (since start)\n",
                        mpeg_pipe() ? 1 : 0, regs ? 1 : 0, static_cast<unsigned long long>(pp), static_cast<unsigned long long>(wp),
                        (s.w_pipe_strips_ms - m.told.w_pipe_strips_ms) * kp, (s.w_decode_ms - m.told.w_decode_ms) * k,
                        (s.w_pipe_wait_ms - m.told.w_pipe_wait_ms) * k, (s.w_gate_ms - m.told.w_gate_ms) * k,
                        static_cast<unsigned long long>(s.w_input_waits - m.told.w_input_waits), s.w_input_wait_ms - m.told.w_input_wait_ms,
                        static_cast<unsigned long long>(s.w_fill_regs - m.told.w_fill_regs));
        }
        // B3NATIVE_MPEG_STAGES_CPU=1: the worker's own pictures in its thread CPU time beside their wall time: decode,
        // and the conversion where the worker made it (the pipeline off; else on the pipeline thread).
        if (const std::uint64_t cp = s.w_cpu_pictures - m.told.w_cpu_pictures; cp != 0) {
            const double k = 1.0 / double(cp);
            std::printf("platform: WP-1 movie worker CPU (B3NATIVE_MPEG_STAGES_CPU 1): %llu pictures: decode %.2f ms wall, %.2f ms CPU a picture; "
                        "its own conversion %.2f ms wall, %.2f ms CPU a picture (since start)\n",
                        static_cast<unsigned long long>(cp), (s.w_cpu_wall_decode_ms - m.told.w_cpu_wall_decode_ms) * k,
                        (s.w_cpu_decode_ms - m.told.w_cpu_decode_ms) * k, (s.w_cpu_wall_strips_ms - m.told.w_cpu_wall_strips_ms) * k,
                        (s.w_cpu_strips_ms - m.told.w_cpu_strips_ms) * k);
        }
        // B3NATIVE_MPEG_STAGES_CPU=1: the pipeline thread's and the B helper's conversions by part in their thread CPU
        // ms a picture
        for (int kc = 0; kc < 2; ++kc) {
            const std::uint64_t cn = s.w_cv_pictures[kc] - m.told.w_cv_pictures[kc];
            if (!cn) continue;
            const double k = 1.0 / double(cn);
            double part[5], sum = 0;
            for (int p = 0; p < 5; ++p) {
                part[p] = (s.w_cv_cpu_ms[kc][p] - m.told.w_cv_cpu_ms[kc][p]) * k;
                sum += part[p];
            }
            char dec_s[64];
            if (kc == 1)
                std::snprintf(dec_s, sizeof dec_s, "the B helper's decode %.2f ms CPU",
                              (s.w_bpar_cpu_decode_ms - m.told.w_bpar_cpu_decode_ms) * k);
            else
                std::snprintf(dec_s, sizeof dec_s, "the decode on the worker (the WP-1 line)");
            std::printf("platform: MENU-30 M3 movie conversion CPU (B3NATIVE_MPEG_STAGES_CPU 1) on the %s: %llu pictures, ms CPU a picture: "
                        "strips_range %.2f + planes copy %.2f + blur %.2f + set_fill %.2f + clean %.2f = %.2f; conversion wall %.2f ms a "
                        "picture; %s a picture (since start)\n",
                        kc ? "B helper" : "pipeline thread", static_cast<unsigned long long>(cn), part[0], part[1], part[2], part[3], part[4],
                        sum, (s.w_cv_wall_ms[kc] - m.told.w_cv_wall_ms[kc]) * k, dec_s);
        }
        // the B helper (B3NATIVE_MPEG_BPAR): B pictures decoded and converted there (its decode / conversion ms a
        // picture), B pictures the worker decoded itself (the helper busy), the most pictures held for an earlier one
        {
            const std::uint64_t bp = s.w_bpar - m.told.w_bpar, bs = s.w_bpar_self - m.told.w_bpar_self;
            const double kb = bp ? 1.0 / double(bp) : 0.0;
            std::printf("platform: FE-11 movie B helper (B3NATIVE_MPEG_BPAR %d): %llu of %llu pictures decoded and converted on the B helper "
                        "(decode %.2f + conversion %.2f ms a picture there), %llu B pictures on the worker (the helper busy); at most %llu "
                        "pictures held for an earlier one (since start)\n",
                        mpeg_pipe() ? mpeg_bpar() : 0, static_cast<unsigned long long>(bp), static_cast<unsigned long long>(wp),
                        (s.w_bpar_decode_ms - m.told.w_bpar_decode_ms) * kb, (s.w_bpar_conv_ms - m.told.w_bpar_conv_ms) * kb,
                        static_cast<unsigned long long>(bs), static_cast<unsigned long long>(s.w_bpar_held_max));
        }
        if (const std::uint64_t sp = s.s_pictures - m.told.s_pictures; sp != 0 && s.s_period >= 2) {
            // B3NATIVE_MPEG_STAGES=N: every Nth block / prediction / reconstruction timed and scaled by N, one clock
            // read's cost out of each interval; "clock" = the reads' own cost, "rest" what is left of the decode
            const double k = 1.0 / double(sp);
            const double dec = (s.s_decode_ms - m.told.s_decode_ms) * k, coef = (s.s_coef_ms - m.told.s_coef_ms) * k,
                         idct = (s.s_idct_ms - m.told.s_idct_ms) * k, pred = (s.s_pred_ms - m.told.s_pred_ms) * k,
                         sto = (s.s_store_ms - m.told.s_store_ms) * k, clk = (s.s_clock_ms - m.told.s_clock_ms) * k;
            const double reads = double(s.s_reads - m.told.s_reads) * k;
            std::printf("platform: FE-6 movie worker stages (B3NATIVE_MPEG_STAGES %llu, B3NATIVE_MPEG_FE6 %d, %llu pictures): decode "
                        "%.2f ms a picture = coefficients %.2f + IDCT %.2f + prediction %.2f + reconstruction %.2f + clock %.2f + "
                        "rest %.2f; %.0f clock reads a picture (%.2f us each)\n",
                        static_cast<unsigned long long>(s.s_period), mpeg_fe6() ? 1 : 0, static_cast<unsigned long long>(sp), dec,
                        coef, idct, pred, sto, clk, dec - coef - idct - pred - sto - clk, reads, reads > 0 ? clk / reads * 1000.0 : 0.0);
        } else if (sp != 0) {
            const double k = 1.0 / double(sp);
            std::printf("platform: FE-5 movie worker stages (B3NATIVE_MPEG_STAGES, %llu pictures timed): decode %.2f ms a picture = "
                        "coefficients %.2f + IDCT %.2f + prediction %.2f + reconstruction %.2f + rest %.2f; %.0f clock reads a picture\n",
                        static_cast<unsigned long long>(sp), (s.s_decode_ms - m.told.s_decode_ms) * k, (s.s_coef_ms - m.told.s_coef_ms) * k,
                        (s.s_idct_ms - m.told.s_idct_ms) * k, (s.s_pred_ms - m.told.s_pred_ms) * k, (s.s_store_ms - m.told.s_store_ms) * k,
                        ((s.s_decode_ms - m.told.s_decode_ms) - (s.s_coef_ms - m.told.s_coef_ms) - (s.s_idct_ms - m.told.s_idct_ms) -
                         (s.s_pred_ms - m.told.s_pred_ms) - (s.s_store_ms - m.told.s_store_ms)) * k,
                        double(s.s_reads - m.told.s_reads) * k);
        }
    }
    std::fflush(stdout);
    m.told = s;
}

// The movie's ring: CGtVideoDecoder keeps its sceMpeg at +0x78 and its ViBuf at +0xC0 [C Prepare draft], so the ring is
// mp + 0x48. Any other pairing is not modelled.
Ring* ring_for(Movie& m, gaddr mp) {
    if (!m.ring) {
        const auto it = g_rings.find(mp + 0x48);
        if (it == g_rings.end()) stub_unexpected("sceMpegGetPicture", "no ViBuf at sceMpeg + 0x48 (CGtVideoDecoder's pair)");
        m.ring = &it->second;
        m.ring_at = mp + 0x48;
    }
    return m.ring;
}

// ---- B3NATIVE_MOVIE_LAZYGUEST (b3host/movie_lazy.h): a picture's copy into the guest's slot deferred to
// the next fence (a read of guest RAM that could see the slot); =2 every fence compares the slot with the bytes last
// written there; B3_LAZYGUEST_TRAP=1 (PC, Linux) shuts a pending slot's inner pages until its flush.
int lazy_mode() {
    static const int m = [] { const char* e = std::getenv("B3NATIVE_MOVIE_LAZYGUEST"); return e && *e ? std::clamp(std::atoi(e), 0, 2) : 0; }();
    return m;
}

struct LazySlot {
    gaddr addr = 0;                 // the slot (cached mirror)
    std::uint32_t bytes = 0;        // the pending picture's (else the last one's) length
    std::shared_ptr<const std::vector<std::uint8_t>> pending;   // the worker's strips not yet in guest RAM (null: none)
    // B3NATIVE_MPEG_NOSTRIPS, b3host/movie_strips.h: instead of pending, the source of strips the worker did not make
    // (made at the flush), the picture's linear image and macroblocks (=2: the rebuilt strips checked against it)
    b3host::MovieStripsSourcePtr pending_src;
    b3host::MovieImagePtr pending_lin;
    int mbw = 0, mbh = 0;
    bool busy() const { return pending || pending_src; }
    void drop() {
        pending.reset();
        pending_src.reset();
        pending_lin.reset();
    }
    std::vector<std::uint8_t> shadow;   // =2: the bytes last written there, the first shadow_n of them (0: not known)
    std::size_t shadow_n = 0;
    int trap_k = -1;                    // B3_LAZYGUEST_TRAP: its range's entry
    std::uintptr_t trap_lo = 0, trap_hi = 0;   // B3_LAZYGUEST_TRAP: the pages shut now (0: none)
};
struct LazyGuest {
    static constexpr std::size_t kSlots = 8;   // (a movie's two slots; more only across movies)
    std::mutex mu;
    std::vector<LazySlot> slots;
    std::uint64_t deferred = 0, replaced = 0, flushed = 0, eager = 0, fences = 0, compared = 0, differ = 0, unchecked = 0;
    // pending pictures without strips deferred, their strips made at a flush; =2 (LAZYGUEST): those checked against the
    // linear image, differing, not checkable; NOSTRIPS 2: replaced ones made anyway (every 16th) for the check
    std::uint64_t ns_deferred = 0, ns_built = 0, ns_compared = 0, ns_differ = 0, ns_unchecked = 0, ns_replaced = 0, ns_probed = 0;
    struct Why {
        const char* name = nullptr;
        std::uint64_t n = 0;
    };
    Why why[12];
    std::uint64_t next_line = 600;
    LazyGuest() { slots.reserve(kSlots); }
};
LazyGuest& lazy_guest() {
    static LazyGuest l;
    return l;
}

#if defined(__linux__) && !defined(__vita__)
// B3_LAZYGUEST_TRAP=1: the pending slots' whole pages inside the slot PROT_NONE; a fault there from anything but the
// flush is counted and opens the pages (the access then goes ahead); any other fault goes to the handler before
constexpr int kTrapRanges = int(LazyGuest::kSlots);
std::atomic<std::uintptr_t> g_trap_lo[kTrapRanges], g_trap_hi[kTrapRanges];
std::atomic<std::uint64_t> g_trap_faults{0};
std::atomic<std::uintptr_t> g_trap_first{0};
struct sigaction g_trap_old;
bool trap_on() {
    static const bool on = [] { const char* e = std::getenv("B3_LAZYGUEST_TRAP"); return e && *e && *e != '0'; }();
    return on;
}
void trap_handler(int sig, siginfo_t* si, void* uc) {
    const std::uintptr_t a = reinterpret_cast<std::uintptr_t>(si->si_addr);
    for (int k = 0; k < kTrapRanges; ++k) {
        const std::uintptr_t lo = g_trap_lo[k].load(std::memory_order_acquire), hi = g_trap_hi[k].load(std::memory_order_acquire);
        if (lo != 0 && a >= lo && a < hi) {
            mprotect(reinterpret_cast<void*>(lo), hi - lo, PROT_READ | PROT_WRITE);
            g_trap_faults.fetch_add(1, std::memory_order_relaxed);
            std::uintptr_t none = 0;
            g_trap_first.compare_exchange_strong(none, a, std::memory_order_relaxed);
            return;
        }
    }
    if ((g_trap_old.sa_flags & SA_SIGINFO) && g_trap_old.sa_sigaction) {
        g_trap_old.sa_sigaction(sig, si, uc);
        return;
    }
    if (!(g_trap_old.sa_flags & SA_SIGINFO) && g_trap_old.sa_handler != SIG_DFL && g_trap_old.sa_handler != SIG_IGN) {
        g_trap_old.sa_handler(sig);
        return;
    }
    ::signal(SIGSEGV, SIG_DFL);   // (the access faults again and ends the program as it would have)
}
void trap_install() {
    static const bool done = [] {
        struct sigaction sa;
        std::memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = trap_handler;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        ::sigaction(SIGSEGV, &sa, &g_trap_old);
        std::printf("platform: MENU-30 LAZYGUEST trap (B3_LAZYGUEST_TRAP 1): pending slots' pages shut until their flush; "
                    "any other access counted\n");
        std::fflush(stdout);
        return true;
    }();
    (void)done;
}
void trap_open(LazySlot& s) {   // the slot's pages readable and writable again (a compare, a copy)
    if (s.trap_hi == 0) return;
    mprotect(reinterpret_cast<void*>(s.trap_lo), s.trap_hi - s.trap_lo, PROT_READ | PROT_WRITE);
    s.trap_lo = s.trap_hi = 0;   // (the entry stays until the slot goes: a fault racing this is still the trap's)
}
void trap_close(LazySlot& s) {   // the pending slot's whole inner pages shut
    if (!trap_on()) return;
    auto* const p = static_cast<std::uint8_t*>(b3host::host_pointer(s.addr, s.bytes));
    if (!p) return;
    const std::uintptr_t page = std::uintptr_t(sysconf(_SC_PAGESIZE));
    const std::uintptr_t lo = (reinterpret_cast<std::uintptr_t>(p) + page - 1) & ~(page - 1);
    const std::uintptr_t hi = (reinterpret_cast<std::uintptr_t>(p) + s.bytes) & ~(page - 1);
    if (hi <= lo) return;
    trap_install();
    if (s.trap_k < 0)
        for (int k = 0; k < kTrapRanges && s.trap_k < 0; ++k)
            if (g_trap_lo[k].load(std::memory_order_relaxed) == 0) s.trap_k = k;
    if (s.trap_k < 0) return;
    g_trap_hi[s.trap_k].store(hi, std::memory_order_release);
    g_trap_lo[s.trap_k].store(lo, std::memory_order_release);
    s.trap_lo = lo;
    s.trap_hi = hi;
    mprotect(reinterpret_cast<void*>(lo), hi - lo, PROT_NONE);
}
void trap_release(LazySlot& s) {   // the slot forgotten: its entry freed
    trap_open(s);
    if (s.trap_k >= 0) {
        g_trap_lo[s.trap_k].store(0, std::memory_order_release);
        g_trap_hi[s.trap_k].store(0, std::memory_order_release);
        s.trap_k = -1;
    }
}
std::uint64_t trap_faults() { return g_trap_faults.load(std::memory_order_relaxed); }
std::uintptr_t trap_first() { return g_trap_first.load(std::memory_order_relaxed); }
#else
bool trap_on() { return false; }   // (the trap is the PC's, Linux only)
void trap_open(LazySlot&) {}
void trap_close(LazySlot&) {}
void trap_release(LazySlot&) {}
std::uint64_t trap_faults() { return 0; }
std::uintptr_t trap_first() { return 0; }
#endif

bool lazy_overlap(gaddr a, std::uint32_t an, gaddr b, std::uint32_t bn) { return a < b + bn && b < a + an; }

void lazy_count(LazyGuest& l, const char* why) {   // (lock held)
    for (LazyGuest::Why& w : l.why) {
        if (!w.name) {
            w.name = why;
            w.n = 1;
            return;
        }
        if (w.name == why || std::strcmp(w.name, why) == 0) {
            ++w.n;
            return;
        }
    }
}

void lazy_line(LazyGuest& l, const char* at) {   // (lock held)
    char by[256];
    int n = 0;
    by[0] = '\0';
    for (const LazyGuest::Why& w : l.why) {
        if (!w.name || n >= int(sizeof by) - 32) break;
        n += std::snprintf(by + n, sizeof by - std::size_t(n), "%s%s %llu", n ? ", " : "", w.name, static_cast<unsigned long long>(w.n));
    }
    std::printf("[b3live] MENU-30 LAZYGUEST (B3NATIVE_MOVIE_LAZYGUEST %d) at %s: %llu deferred, %llu never copied (replaced), "
                "%llu flushed (by fence: %s), %llu eager; check: %llu fences, %llu compared, %llu differ, %llu not known; "
                "trap: %llu faults (first at host 0x%llx)\n",
                lazy_mode(), at, static_cast<unsigned long long>(l.deferred), static_cast<unsigned long long>(l.replaced),
                static_cast<unsigned long long>(l.flushed), n ? by : "none", static_cast<unsigned long long>(l.eager),
                static_cast<unsigned long long>(l.fences), static_cast<unsigned long long>(l.compared),
                static_cast<unsigned long long>(l.differ), static_cast<unsigned long long>(l.unchecked),
                static_cast<unsigned long long>(trap_faults()), static_cast<unsigned long long>(trap_first()));
    if (l.ns_deferred)   // MPEG D2 (B3NATIVE_MPEG_NOSTRIPS)
        std::printf("[b3live] MPEG D2 NOSTRIPS at %s: %llu pictures deferred without strips, %llu strips made at a flush; check "
                    "(LAZYGUEST 2): %llu compared with the linear image, %llu differ, %llu not known; %llu replaced ones made for "
                    "the check (NOSTRIPS 2)\n",
                    at, static_cast<unsigned long long>(l.ns_deferred), static_cast<unsigned long long>(l.ns_built),
                    static_cast<unsigned long long>(l.ns_compared), static_cast<unsigned long long>(l.ns_differ),
                    static_cast<unsigned long long>(l.ns_unchecked), static_cast<unsigned long long>(l.ns_probed));
    std::fflush(stdout);
}

// =2: the slot's guest bytes against the bytes last written there (lock held; the slot's pages open)
void lazy_fence_check(LazyGuest& l, const LazySlot& s, const char* why) {
    if (lazy_mode() != 2) return;
    ++l.fences;
    const auto* g = s.shadow_n ? static_cast<const std::uint8_t*>(b3host::host_pointer(s.addr, std::uint32_t(s.shadow_n))) : nullptr;
    if (!g) {
        ++l.unchecked;
        return;
    }
    ++l.compared;
    if (std::memcmp(g, s.shadow.data(), s.shadow_n) == 0) return;
    std::size_t at = 0;
    while (at < s.shadow_n && g[at] == s.shadow[at]) ++at;
    if (l.differ++ < 10)
        std::printf("[b3live] MENU-30 LAZYGUEST check: slot 0x%08X (%zu bytes) differs from the bytes last written there at "
                    "+0x%zX (guest %02X, written %02X; fence %s): something else wrote the slot\n",
                    unsigned(s.addr), s.shadow_n, at, unsigned(g[at]), unsigned(s.shadow[at]), why);
}
// =2: the shadow from these bytes
void lazy_shadow(LazySlot& s, const std::uint8_t* src, std::size_t n) {
    if (!src) {
        s.shadow_n = 0;
        return;
    }
    if (s.shadow.size() < n) s.shadow.resize(n);
    std::memcpy(s.shadow.data(), src, n);
    s.shadow_n = n;
}

// MPEG D2, =2: strips made from the kept planes (b) against the picture's linear image (the worker's conversion of the
// same planes when it was decoded: each strip row's linear16, alpha 0x80 -> 0xFF), every byte
std::shared_ptr<const std::vector<std::uint8_t>> lazy_strips_check(LazyGuest& l, const LazySlot& s,
                                                                   std::shared_ptr<const std::vector<std::uint8_t>> b, const char* why) {
    const b3host::MovieImage* im = s.pending_lin.get();
    const std::size_t n = s.mbw > 0 && s.mbh > 0 ? std::size_t(s.mbw) * std::size_t(s.mbh) : 0;
    if (!b || !im || n == 0 || im->planes() || im->size() < n * 1024u || b->size() < n * 1024u) {
        ++l.ns_unchecked;
        return b;
    }
    ++l.ns_compared;
    const std::size_t lrow = std::size_t(s.mbw) * 64u, mbh = std::size_t(s.mbh);
    std::uint64_t differ = 0;
    std::size_t first = 0;
    for (std::size_t k = 0; k < n; ++k)
        for (std::size_t yy = 0; yy < 16; ++yy) {
            const std::uint8_t* sp = b->data() + k * 1024u + yy * 64u;
            const std::uint8_t* lp = im->data() + ((k % mbh) * 16u + yy) * lrow + (k / mbh) * 64u;
            for (std::size_t i = 0; i < 64; ++i) {
                const int want = (i & 3) == 3 ? std::min(255, 2 * int(sp[i])) : int(sp[i]);
                if (int(lp[i]) == want) continue;
                if (differ++ == 0) first = k * 1024u + yy * 64u + i;
            }
        }
    if (differ == 0) return b;
    if (l.ns_differ++ < 10)
        std::printf("[b3live] MPEG D2 NOSTRIPS check: slot 0x%08X: the strips made from the kept planes differ from the picture's "
                    "linear image in %llu bytes (first +0x%zX; fence %s): the image's bytes used\n",
                    unsigned(s.addr), static_cast<unsigned long long>(differ), first, why);
    auto o = std::make_shared<std::vector<std::uint8_t>>(n * 1024u);
    for (std::size_t k = 0; k < n; ++k)
        for (std::size_t yy = 0; yy < 16; ++yy) {
            std::uint8_t* op = o->data() + k * 1024u + yy * 64u;
            const std::uint8_t* lp = im->data() + ((k % mbh) * 16u + yy) * lrow + (k / mbh) * 64u;
            for (std::size_t i = 0; i < 64; ++i) op[i] = (i & 3) == 3 ? std::uint8_t(0x80) : lp[i];
        }
    return o;
}

// the pending picture into guest RAM (lock held)
void lazy_flush_slot(LazyGuest& l, LazySlot& s, const char* why) {
    if (!s.busy()) return;
    trap_open(s);
    lazy_fence_check(l, s, why);
    const std::uint8_t* data = nullptr;
    std::shared_ptr<const std::vector<std::uint8_t>> built;   // the strips made now from the kept planes
    if (s.pending) {
        data = s.pending->data();
    } else {
        {
            b3live::game_waits::CpuScope part(b3live::game_waits::kPartConvert);   // (the conversion timer: the strips, now at their fence)
            built = s.pending_src->get();
        }
        ++l.ns_built;
        if (lazy_mode() == 2) built = lazy_strips_check(l, s, std::move(built), why);
        data = built->data();
    }
    {
        b3live::game_waits::CpuScope part(b3live::game_waits::kPartCopy);   // (the copy timer: the copy, now at its fence)
        b3host::copy_to_guest(s.addr, data, s.bytes);
    }
    if (lazy_mode() == 2) lazy_shadow(s, data, s.bytes);
    s.drop();
    ++l.flushed;
    lazy_count(l, why);
}

// the installed flush (b3host::movie_guest_flush): every pending picture overlapping [addr, addr + bytes); bytes 0: all
void lazy_flush(std::uint32_t addr, std::uint32_t bytes, const char* why) {
    LazyGuest& l = lazy_guest();
    std::lock_guard<std::mutex> lock(l.mu);
    const gaddr a = cached(addr);
    for (LazySlot& s : l.slots)
        if (s.busy() && (bytes == 0 || lazy_overlap(s.addr, s.bytes, a, bytes))) lazy_flush_slot(l, s, why);
    if (bytes == 0 && std::strcmp(why, "exit") == 0) lazy_line(l, why);
}

// sceMpegCreate / sceMpegDelete: every pending picture flushed, the slots forgotten (their memory may be reused)
void lazy_forget(const char* why) {
    LazyGuest& l = lazy_guest();
    std::lock_guard<std::mutex> lock(l.mu);
    for (LazySlot& s : l.slots) {
        lazy_flush_slot(l, s, why);
        trap_release(s);
    }
    l.slots.clear();
    if (std::strcmp(why, "delete") == 0) lazy_line(l, why);
}

bool lazy_on() {
    static const bool on = [] {
        const int mode = lazy_mode();
        if (mode == 0) return false;
        const char* hc = std::getenv("B3NATIVE_HOT_CHECK");
        const char* off = b3host::movie_noguest_on()                 ? "B3NATIVE_MOVIE_NOGUEST"
                          : hc && *hc                                ? "B3NATIVE_HOT_CHECK"
                          : b3host::movie_linear_check_on()          ? "B3_FEED_MOVIE_LINEAR_CHECK"
                          : b3host::detail::g_windows.record_stores ? "a backend recording stores"
                          : !(b3host::movie_direct_on() && b3host::movie_linear_on() && b3host::movie_serial_only_on())
                              ? "B3PORT_SCENE_MOVIE_DIRECT, B3NATIVE_MOVIE_LINEAR or the serial-only feed off"
                              : nullptr;
        if (off) {
            std::printf("platform: MENU-30 LAZYGUEST (B3NATIVE_MOVIE_LAZYGUEST %d): off (%s): every picture copied into the "
                        "guest's slot as before\n", mode, off);
        } else {
            lazy_guest();
            b3host::movie_guest_flush_fn().store(&lazy_flush, std::memory_order_release);
            const char* t = std::getenv("B3_LAZYGUEST_TRAP");
            std::printf("platform: MENU-30 LAZYGUEST (B3NATIVE_MOVIE_LAZYGUEST %d): a picture the worker converted is copied into "
                        "the guest's slot at the next fence, not at sceMpegGetPicture%s%s\n",
                        mode, mode == 2 ? "; check: each fence compares the slot with the bytes last written there" : "",
                        trap_on() ? "; trap on" : t && *t && *t != '0' ? "; B3_LAZYGUEST_TRAP: not on this platform (Linux only)" : "");
        }
        std::fflush(stdout);
        return off == nullptr;
    }();
    return on;
}

// b3host/movie_strips.h: B3NATIVE_MPEG_NOSTRIPS (default 0).
int nostrips_mode() {
    static const int mode = [] {
        const char* e = std::getenv("B3NATIVE_MPEG_NOSTRIPS");
        const int want = e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
        if (want == 0) return 0;
        const char* g = std::getenv("B3VITA_GXM");
        const char* off = !lazy_on()                     ? "B3NATIVE_MOVIE_LAZYGUEST off or its preconditions not met"
                          : g && *g == '1'               ? "B3VITA_GXM 1 (its picture hook reads the strips)"
                          : b3host::movie_gpucsc() > 0   ? "B3NATIVE_MOVIE_GPUCSC on"
                                                         : nullptr;
        if (off)
            std::printf("platform: MPEG D2 NOSTRIPS (B3NATIVE_MPEG_NOSTRIPS %d): off (%s): the worker makes the strips as before\n", want, off);
        else
            std::printf("platform: MPEG D2 NOSTRIPS (B3NATIVE_MPEG_NOSTRIPS %d): the worker makes the linear image only; the strips "
                        "made from the kept planes at a LAZYGUEST fence or a read%s\n",
                        want, want == 2 ? "; check: the worker's strips made too and every rebuild compared" : "");
        std::fflush(stdout);
        return off ? 0 : want;
    }();
    return mode;
}

// B3NATIVE_MPEG_NOSTRIPS: 0 off, 1 on, 2 the check (below)
int nostrips_mode();

// write_picture: the picture's strips pending for the slot instead of copied (buf null, src their source; lin the
// picture's linear image, mbw x mbh its macroblocks)
void lazy_defer(gaddr addr, std::uint32_t bytes, std::shared_ptr<const std::vector<std::uint8_t>> buf,
                b3host::MovieStripsSourcePtr src = nullptr, b3host::MovieImagePtr lin = nullptr, int mbw = 0, int mbh = 0) {
    LazyGuest& l = lazy_guest();
    std::lock_guard<std::mutex> lock(l.mu);
    LazySlot* s = nullptr;
    for (LazySlot& o : l.slots) {
        if (o.addr == addr) {
            s = &o;
            continue;
        }
        if (!lazy_overlap(o.addr, o.bytes, addr, bytes)) continue;
        lazy_flush_slot(l, o, "overlap");   // (another slot's picture first, in the eager order)
        trap_open(o);
        o.shadow_n = 0;   // (=2: its bytes are about to change)
    }
    if (!s) {
        if (l.slots.size() >= LazyGuest::kSlots) {   // (the oldest slot written and forgotten)
            lazy_flush_slot(l, l.slots.front(), "slots");
            trap_release(l.slots.front());
            l.slots.erase(l.slots.begin());
        }
        l.slots.emplace_back();
        s = &l.slots.back();
        s->addr = addr;
        s->bytes = bytes;
    }
    if (s->busy() && s->bytes > bytes) lazy_flush_slot(l, *s, "shorter");   // (the longer picture's tail stays in the guest)
    trap_open(*s);
    if (s->busy()) {   // replaced before any fence: never copied (the guest still holds the bytes last written there)
        lazy_fence_check(l, *s, "replaced");
        ++l.replaced;
        // MPEG D2, NOSTRIPS 2: every 16th picture replaced without strips made anyway, as late as it could have been
        // needed (the decoder compares them with the worker's; LAZYGUEST 2 also with the linear image)
        if (s->pending_src && nostrips_mode() == 2 && ++l.ns_replaced % 16 == 0) {
            ++l.ns_probed;
            std::shared_ptr<const std::vector<std::uint8_t>> b = s->pending_src->get();
            if (lazy_mode() == 2) lazy_strips_check(l, *s, std::move(b), "replaced");
        }
    } else if (lazy_mode() == 2 && s->shadow_n == 0) {   // =2: the guest's bytes now are the ones to keep until the flush
        lazy_shadow(*s, static_cast<const std::uint8_t*>(b3host::host_pointer(addr, bytes)), bytes);
    }
    s->bytes = bytes;
    s->pending = std::move(buf);
    if (src) {   // MPEG D2
        s->pending_src = std::move(src);
        s->pending_lin = std::move(lin);
        s->mbw = mbw;
        s->mbh = mbh;
        ++l.ns_deferred;
    } else if (s->pending_src) {
        s->pending_src.reset();
        s->pending_lin.reset();
    }
    ++l.deferred;
    trap_close(*s);
    if (l.deferred >= l.next_line) {
        l.next_line += 600;
        lazy_line(l, "600 deferred");
    }
}

void lazy_before_eager(gaddr addr, std::uint32_t bytes) {
    LazyGuest& l = lazy_guest();
    std::lock_guard<std::mutex> lock(l.mu);
    for (LazySlot& s : l.slots) {
        if (!lazy_overlap(s.addr, s.bytes, addr, bytes)) continue;
        trap_open(s);
        if (s.busy() && s.addr == addr && bytes >= s.bytes) {
            lazy_fence_check(l, s, "eager");
            s.drop();
            ++l.replaced;
        } else lazy_flush_slot(l, s, "eager");
        s.shadow_n = 0;   // (=2: the copy's bytes not kept; the next deferral takes the guest's)
    }
    ++l.eager;
}

// picture -> the RGB32 output: macroblock columns of 16 x (rows x 16) pixels, 64 bytes a row One pass straight from the
// planes into the strips
void write_picture(Movie& m, const Mpeg2Picture& p, gaddr out, std::uint32_t mbs) {
#if defined(__vita__)
    struct Phase {   // 4 while a picture is converted into the strips
        int saved;
        Phase() : saved(b3host_phase) { b3host_phase = 4; }
        ~Phase() { b3host_phase = saved; }
    } phase;
#endif
    const int w = p.display_w, h = p.display_h;
    const int mbw = (w + 15) / 16, mbh = (h + 15) / 16;
    const std::uint32_t n = std::min<std::uint32_t>(mbs, static_cast<std::uint32_t>(mbw * mbh));
    const std::uint8_t* src = nullptr;
    // the worker's strips (or made here from its kept planes); deferred (B3NATIVE_MPEG_NOSTRIPS): a picture without
    // strips whose source LAZYGUEST takes (its strips made at the fence)
    std::shared_ptr<const std::vector<std::uint8_t>> wbuf;
    bool deferred = false;
    if (p.strips && p.strips->size() >= std::size_t(n) * 1024u) {
        wbuf = p.strips;   // converted by the worker (mpeg2_strips: the same bytes; each strip its own)
    } else if (p.strips_src && p.strips_src->bytes() >= n * 1024u) {   // MPEG D2
        if (lazy_on() && p.linear && std::uint32_t(mbw * mbh) == n && p.strips_src->bytes() == n * 1024u) {
            deferred = true;
        } else {   // (a part of the picture asked for: the strips now)
            b3live::game_waits::CpuScope part(b3live::game_waits::kPartConvert);
            wbuf = p.strips_src->get();
        }
    }
    if (wbuf) {
        src = wbuf->data();
    } else if (!deferred) {
        b3live::game_waits::CpuScope part(b3live::game_waits::kPartConvert);   // MENU-30 P2 (B3NATIVE_GAME_WAITS=2)
        m.strips.resize(std::size_t(n) * 1024u);   // every byte written by mpeg2_strips (vita1's loop, moved there)
        mpeg2_strips(p.y.data(), p.cb.data(), p.cr.data(), p.width, w, h, n, m.strips.data());
        src = m.strips.data();
    }
    // b3host/movie_serial.h, B3NATIVE_MOVIE_NOGUEST=1, NOT exact: a picture the capture and the feed have by reference
    // (the worker's strips with its linear image, handed by serial) not copied into the guest's slot
    const bool noguest = b3host::movie_noguest_on() && b3host::movie_direct_on() && b3host::movie_linear_on() &&
                         b3host::movie_serial_only_on() && wbuf && wbuf->size() == std::size_t(n) * 1024u &&
                         p.linear && std::uint32_t(mbw * mbh) == n;
    // b3host/movie_lazy.h, B3NATIVE_MOVIE_LAZYGUEST: under NOGUEST's preconditions the worker's strips are the slot's
    // pending bytes, copied at the next fence (exact: every read of the slot's guest bytes flushes first)
    const bool lazy = !noguest && (deferred || (lazy_on() && wbuf && wbuf->size() == std::size_t(n) * 1024u && p.linear &&
                                                std::uint32_t(mbw * mbh) == n));
    if (noguest) b3host::movie_serial_only().noguest.fetch_add(1, std::memory_order_relaxed);
    else if (lazy && deferred) lazy_defer(cached(out), n * 1024u, nullptr, p.strips_src, p.linear, mbw, mbh);   // MPEG D2
    else if (lazy) lazy_defer(cached(out), n * 1024u, wbuf);
    else {
        if (lazy_on()) lazy_before_eager(cached(out), n * 1024u);   // a pending picture under it first
        b3live::game_waits::CpuScope part(b3live::game_waits::kPartCopy);   // B3NATIVE_GAME_WAITS=2: the copy timer
        b3host::copy_to_guest(cached(out), src, n * 1024u);
    }
    // the capture may take the worker's buffer for these bytes (b3host/movie_pictures.h); a picture converted here has
    // no such buffer
    if (b3host::movie_direct_on()) {
        if (deferred)   // the entry holds the source (the strips made by the reader that needs them)
            b3host::movie_pictures().put(cached(out), n * 1024u, nullptr, p.linear, mbw, mbh, p.strips_src);
        else if (wbuf && wbuf->size() == std::size_t(n) * 1024u)   // (with the worker's linear image)
            b3host::movie_pictures().put(cached(out), n * 1024u, wbuf, std::uint32_t(mbw * mbh) == n ? p.linear : nullptr, mbw, mbh);
        else b3host::movie_pictures().drop(cached(out));
    }
#if defined(__vita__)
    // the Vita's GPU path shows the picture (vita/src/vita_gxm.cpp; absent from programs without it; src is set
    // whenever it is on)
    if (b3vita_movie_picture && src) b3vita_movie_picture(src, n * 1024u, mbw, mbh);
#endif
}

// feed the ring's bytes to the decoder (in 64 KB pieces, as the DMA would)
bool feed_from_ring(Movie& m, Ring& r, std::vector<std::uint8_t>& tmp) {
    if (r.count == 0 || r.size == 0) return false;
    b3live::game_waits::CpuScope part(b3live::game_waits::kPartFeed);   // MENU-30 P2 (B3NATIVE_GAME_WAITS=2)
    const std::uint32_t n = std::min({r.count, kUnit, r.size - r.read});
    tmp.resize(n);
    b3host::copy_from_guest(tmp.data(), r.data + r.read, n);
    r.read = (r.read + n) % r.size;
    r.count -= n;
    m.dec.feed(tmp.data(), n);
    return true;
}

// ---- ViBuf
// int viBufCreate(ViBuf *f, u_long128 *data, u_long128 *tag, int size (64 KB units), TimeStamp *ts, int n_ts)
void vibuf_create(const CallArgs& a, CallResult& r) {
    const gaddr vb = arg(a, 0), data = cached(arg(a, 1));
    const std::uint32_t units = arg(a, 3);
    if (units < 3 || units > 256) stub_unexpected("viBufCreate", "ring of " + std::to_string(units) + " units");
    Ring& g = g_rings[vb];
    g = Ring{};
    g.data = data;
    g.size = units * kUnit;
    b3host::store<std::uint32_t>(vb + 0x00, data);
    b3host::store<std::uint32_t>(vb + 0x04, arg(a, 2));
    b3host::store<std::int32_t>(vb + 0x08, static_cast<std::int32_t>(units));
    b3host::store<std::int32_t>(vb + 0x18, static_cast<std::int32_t>(g.size));
    b3host::store<std::int32_t>(vb + 0x44, 1);
    publish(vb, g);
    stub_note("viBufCreate", "movie3: the ring is the platform's (no DMA tags, no semaphore; the decoder reads the bytes)");
    ret(r, 1);
}
void vibuf_reset(const CallArgs& a, CallResult& r) {
    const gaddr vb = arg(a, 0);
    Ring& g = ring_of("viBufReset", vb);
    if (g.count != 0)
        if (Movie* m = movie_of_ring(vb)) m->dec.drop_unfed();   // those bytes will not be decoded
    g.read = g.count = 0;
    g.total = 0;
    publish(vb, g);
    ret(r, 1);
}
// void viBufBeginPut(ViBuf *f, u_char **ptr0, int *len0, u_char **ptr1, int *len1)
void vibuf_begin_put(const CallArgs& a, CallResult& r) {
    const gaddr vb = arg(a, 0);
    const Ring& g = ring_of("viBufBeginPut", vb);
    const std::int32_t space = std::max<std::int32_t>(0, std::int32_t(g.size) - 2 * std::int32_t(kUnit) - std::int32_t(g.count));
    const std::uint32_t at = (g.read + g.count) % g.size;
    const std::int32_t len0 = std::min<std::int32_t>(space, std::int32_t(g.size - at));
    b3host::store<std::uint32_t>(arg(a, 1), g.data + at);
    b3host::store<std::int32_t>(arg(a, 2), len0);
    b3host::store<std::uint32_t>(arg(a, 3), g.data);
    b3host::store<std::int32_t>(arg(a, 4), space - len0);
    r = CallResult{};
}
// void viBufEndPut(ViBuf *f, int size)
void vibuf_end_put(const CallArgs& a, CallResult& r) {
    const gaddr vb = arg(a, 0);
    Ring& g = ring_of("viBufEndPut", vb);
    const std::int32_t n = static_cast<std::int32_t>(arg(a, 1));
    if (n < 0 || std::uint32_t(n) > g.size - g.count) stub_unexpected("viBufEndPut", "size " + std::to_string(n));
    if (Movie* m = movie_of_ring(vb)) ahead_put(*m, g, g.read + g.count, std::uint32_t(n));   // movieahead
    g.count += std::uint32_t(n);
    g.total += std::uint32_t(n);
    publish(vb, g);
    r = CallResult{};
}
void vibuf_count(const CallArgs& a, CallResult& r) { ret(r, static_cast<std::int32_t>(ring_of("viBufCount", arg(a, 0)).count)); }
void vibuf_add_dma(const CallArgs& a, CallResult& r) {
    ring_of("viBufAddDMA", arg(a, 0));
    ret(r, 1);
}
void vibuf_nop(const CallArgs&, CallResult& r) { ret(r, 1); }   // Stop / RestartDMA: no DMA to hold
void vibuf_delete(const CallArgs& a, CallResult& r) {
    const gaddr vb = arg(a, 0);
    for (auto& [mp, m] : g_movies)
        if (m->ring_at == vb) { m->ring = nullptr; m->ring_at = 0; }
    g_rings.erase(vb);
    ret(r, 1);
}

// ---- libmpeg
void mpeg_init(const CallArgs&, CallResult& r) {
    stub_note("sceMpegInit", "movie3: libmpeg is native (platform_movie.cpp); the IPU and its DMAC handlers stay unused");
    ret(r, 0);
}
// sceMpeg *sceMpegCreate(sceMpeg *mp, u_char *work_area, int work_area_size)
void mpeg_create(const CallArgs& a, CallResult& r) {
    const gaddr mp = arg(a, 0);
    if (bench_passes() && bench_at() == 0 && !g_bench_started) bench_start(true);   // B3NATIVE_MPEG_BENCH alone
    if (lazy_on()) lazy_forget("create");   // the pending pictures in guest RAM, the slots forgotten
    if (b3host::movie_direct_on()) b3host::movie_pictures().clear();   // a slot's memory may be reused
    g_movies[mp] = std::make_unique<Movie>();
    if (movie_ahead() > 0) {   // movieahead
        Mpeg2Decoder::set_worker_init(movie_worker_init);
        Mpeg2Decoder::set_split_init(movie_split_init, movie_split_tick);
        Mpeg2Decoder::set_split_boost(movie_split_boost);                   // A7, B3NATIVE_JOIN_BOOST
        Mpeg2Decoder::set_pipe_init(movie_pipe_init, nullptr);              // B3NATIVE_MPEG_PIPE
        Mpeg2Decoder::set_bpar_init(movie_bpar_init);                       // B3NATIVE_MPEG_BPAR
        g_movies[mp]->dec.set_ahead(movie_ahead(), false, nostrips_mode());   // (B3NATIVE_MPEG_NOSTRIPS)
    }
    for (unsigned k = 0; k < 0x48; k += 4) b3host::store<std::uint32_t>(mp + k, 0);
    ret(r, static_cast<std::int32_t>(mp));
}
void mpeg_delete(const CallArgs& a, CallResult& r) {
    if (lazy_on()) lazy_forget("delete");   // the pending pictures in guest RAM, the slots forgotten
    if (b3host::movie_direct_on()) b3host::movie_pictures().clear();
    if (const auto it = g_movies.find(arg(a, 0)); it != g_movies.end()) ahead_line(*it->second, arg(a, 0), "delete");
    g_movies.erase(arg(a, 0));
    ret(r, 0);
}
void mpeg_reset(const CallArgs& a, CallResult& r) {
    Movie& m = movie_of("sceMpegReset", arg(a, 0));
    if (movie_log())
        std::fprintf(stderr, "movie3: sceMpeg 0x%08X: reset after %llu pictures, VBlank %llu\n", arg(a, 0),
                     static_cast<unsigned long long>(m.pictures), static_cast<unsigned long long>(kernel().vblanks));
    ahead_line(m, arg(a, 0), "reset");
    m.dec.reset();
    if (lazy_on()) lazy_flush(0, 0, "reset");   // the pending pictures in guest RAM
    if (b3host::movie_direct_on()) b3host::movie_pictures().clear();
    // the new stream starts with the ring's bytes not yet decoded (none after a viBufReset)
    if (const auto it = g_rings.find(arg(a, 0) + 0x48); it != g_rings.end() && it->second.count != 0)
        ahead_put(m, it->second, it->second.read, it->second.count);
    m.end = false;
    m.pictures = 0;
    b3host::store<std::int32_t>(arg(a, 0) + 8, 0);
    ret(r, 0);
}
void mpeg_clear_ref(const CallArgs& a, CallResult& r) {
    movie_of("sceMpegClearRefBuff", arg(a, 0));
    ret(r, 1);
}
// sceMpegCallback sceMpegAddCallback(sceMpeg *mp, sceMpegCbType type, sceMpegCallback func, void *data)
void mpeg_add_callback(const CallArgs& a, CallResult& r) {
    Movie& m = movie_of("sceMpegAddCallback", arg(a, 0));
    const std::uint32_t type = arg(a, 1);
    if (type > 3) stub_unexpected("sceMpegAddCallback", "callback type " + std::to_string(type));
    const gaddr prev = m.cb_fn[type];
    m.cb_fn[type] = arg(a, 2);
    m.cb_data[type] = arg(a, 3);
    ret(r, static_cast<std::int32_t>(prev));
}
void mpeg_is_end(const CallArgs& a, CallResult& r) { ret(r, movie_of("sceMpegIsEnd", arg(a, 0)).end ? 1 : 0); }

// int sceMpegGetPicture(sceMpeg *mp, sceIpuRGB32 *rgb32, int mbcount): the next picture in display order
void mpeg_get_picture(const CallArgs& a, CallResult& r) {
    const gaddr mp = arg(a, 0), out = arg(a, 1);
    const std::uint32_t mbs = arg(a, 2);
    if (bench_passes() && bench_at() && !g_bench_started && kernel().vblanks >= bench_at()) bench_start(false);   // during
    Movie& m = movie_of("sceMpegGetPicture", mp);
    Ring& g = *ring_for(m, mp);
    static std::vector<std::uint8_t> tmp;
    Mpeg2Picture p;
    unsigned starved = 0;
    for (;;) {
        if (m.dec.next_picture(p)) {
            write_picture(m, p, out, mbs);
            ++m.pictures;
            b3host::store<std::int32_t>(mp + 0, p.display_w);
            b3host::store<std::int32_t>(mp + 4, p.display_h);
            b3host::store<std::int32_t>(mp + 8, static_cast<std::int32_t>(m.pictures));
            ret(r, 0);
            return;
        }
        if (m.dec.failed()) {
            static bool told = false;
            if (!told) std::fprintf(stderr, "movie3: %s (the movie ends here)\n", m.dec.error().c_str()), told = true;
            m.end = true;
            ret(r, -1);
            return;
        }
        if (m.dec.ended()) {   // the sequence end, every picture out
            if (movie_log())
                std::fprintf(stderr, "movie3: sceMpeg 0x%08X: end, %llu pictures, VBlank %llu\n", mp,
                             static_cast<unsigned long long>(m.pictures), static_cast<unsigned long long>(kernel().vblanks));
            m.end = true;
            ret(r, 0);
            return;
        }
        if (feed_from_ring(m, g, tmp)) { starved = 0; continue; }
        // the ring is dry: libmpeg's no-data callback (type 1), as the IPU's input running out would call it
        if (m.cb_fn[1]) {
            const std::uint32_t before = g.count;
            b3host::call_guest<int>(m.cb_fn[1], mp, 0u, m.cb_data[1]);
            // CGtVideoDecoder's callback at the file's end sets +0x4D and puts 64 KB that are not the movie: the stream
            // ends with what was decoded (the game closes or loops the movie after this call)
            if (m.cb_data[1] && b3host::load<std::uint8_t>(m.cb_data[1] + 0x4D) != 0) {
                g.read = (g.read + g.count) % g.size;
                g.count = 0;
                publish(m.ring_at, g);
                m.dec.finish();
                if (!m.dec.next_picture(p)) { m.end = true; ret(r, 0); return; }
                write_picture(m, p, out, mbs);
                ++m.pictures;
                ret(r, 0);
                return;
            }
            if (g.count != before) { starved = 0; continue; }
        }
        // a read in flight: the callback is called again, as libmpeg keeps calling it until data comes
        if (++starved > 100000) {
            std::fprintf(stderr, "movie3: no movie data after %u calls of the no-data callback; the movie ends\n", starved);
            m.dec.finish();
            if (m.dec.next_picture(p)) { write_picture(m, p, out, mbs); ret(r, 0); return; }
            m.end = true;
            ret(r, 0);
            return;
        }
    }
}

}  // namespace

// the entries (platform.h B3NATIVE_MOVIE)
void movie_vibuf_create(const CallArgs& a, CallResult& r) { vibuf_create(a, r); }
void movie_vibuf_reset(const CallArgs& a, CallResult& r) { vibuf_reset(a, r); }
void movie_vibuf_begin_put(const CallArgs& a, CallResult& r) { vibuf_begin_put(a, r); }
void movie_vibuf_end_put(const CallArgs& a, CallResult& r) { vibuf_end_put(a, r); }
void movie_vibuf_count(const CallArgs& a, CallResult& r) { vibuf_count(a, r); }
void movie_vibuf_add_dma(const CallArgs& a, CallResult& r) { vibuf_add_dma(a, r); }
void movie_vibuf_nop(const CallArgs& a, CallResult& r) { vibuf_nop(a, r); }
void movie_vibuf_delete(const CallArgs& a, CallResult& r) { vibuf_delete(a, r); }
void movie_mpeg_init(const CallArgs& a, CallResult& r) { mpeg_init(a, r); }
void movie_mpeg_create(const CallArgs& a, CallResult& r) { mpeg_create(a, r); }
void movie_mpeg_delete(const CallArgs& a, CallResult& r) { mpeg_delete(a, r); }
void movie_mpeg_reset(const CallArgs& a, CallResult& r) { mpeg_reset(a, r); }
void movie_mpeg_clear_ref(const CallArgs& a, CallResult& r) { mpeg_clear_ref(a, r); }
void movie_mpeg_add_callback(const CallArgs& a, CallResult& r) { mpeg_add_callback(a, r); }
void movie_mpeg_is_end(const CallArgs& a, CallResult& r) { mpeg_is_end(a, r); }
void movie_mpeg_get_picture(const CallArgs& a, CallResult& r) { mpeg_get_picture(a, r); }

}  // namespace b3native::platform
