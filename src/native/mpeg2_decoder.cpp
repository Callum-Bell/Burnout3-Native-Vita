// mpeg2_decoder.cpp -- see mpeg2_decoder.h. Section numbers are ISO 13818-2's [C].
#include "mpeg2_decoder.h"

#include "mpeg_dsp.h"   // the IEEE 1180 integer IDCT and the IPU's CSC (shared with the dev IPU model)
#include "ipu_vlc.h"
#include "b3host/movie_fill.h"   // the side fill made by the worker
#include "b3host/movie_csc.h"    // the reference conversion of the planes (B3NATIVE_MOVIE_GPUCSC=2's check)
#include "b3live/game_waits.h"   // the movie's waits in the game-thread meter (B3NATIVE_GAME_WAITS)
#include "b3live/core_mask.h"    // the prewarm thread's placement (B3NATIVE_MPEG_PREWARM_CORE)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>   // std::bad_alloc
#include <thread>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__ARM_FEATURE_SAT) && defined(__arm__)
#include <arm_acle.h>
#endif
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>   // the worker's thread CPU time (runClocks; B3NATIVE_MPEG_STAGES_CPU)
#else
#include <ctime>
#endif

namespace b3native {

namespace {

constexpr std::uint8_t kZigzag[64] = {   // scan position -> natural index [Figure 7-2]
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
constexpr std::uint8_t kAlternate[64] = {   // [Figure 7-3]
    0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3, 11, 4, 12, 19, 27, 34, 42, 50, 58, 35, 43,
    51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44, 52, 60, 37, 45, 53, 61, 22, 30, 7, 15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63};
constexpr std::uint8_t kDefaultIntra[64] = {   // natural order [6.3.11]
    8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83};
constexpr std::uint8_t kNonLinear[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 32, 36,
                                         40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};   // [Table 7-6]

template <class T, unsigned N> unsigned count(const T (&)[N]) { return N; }

// every movie thread body (the worker, FE-7's reconstruction thread, FE-10's pipeline thread, FE-11's B helpers, the
// prewarm thread) catches an allocation failure, names it here once a failure (the first 16, then every 64th)
std::atomic<std::uint64_t> g_movie_oom{0};
void movie_oom(const char* where) {
    const std::uint64_t k = g_movie_oom.fetch_add(1, std::memory_order_relaxed) + 1;
    if (k > 16 && k % 64 != 0) return;
#if defined(__vita__)
    const unsigned tid = unsigned(sceKernelGetThreadId());
#else
    const unsigned tid = 0;
#endif
    std::printf("[movie] %s: allocation failed (std::bad_alloc; thread 0x%08X; %llu so far): the movie is dropped\n", where, tid,
                static_cast<unsigned long long>(k));
    std::fflush(stdout);
}
// B3NATIVE_MOVIE_OOM_AT=<n>, default 0 = never: the FE-11 B helper's n-th job throws std::bad_alloc as an allocation
// failure there would (the A1 path then keeps the game alive with the movie dropped)
std::uint64_t movie_oom_at() {
    static const std::uint64_t n = [] { const char* e = std::getenv("B3NATIVE_MOVIE_OOM_AT"); return e && *e ? std::strtoull(e, nullptr, 10) : 0ull; }();
    return n;
}
std::atomic<std::uint64_t> g_bpar_jobs{0};

// B3NATIVE_MPEG_FE5 (default 1) -- the same bytes, less work a picture: pooled planes / strips buffers
bool fe5_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_FE5"); return !(e && *e == '0'); }();
    return on;
}
// B3NATIVE_MPEG_FE6 (default 1; 0: FE-5's decoder; needs B3NATIVE_MPEG_FE5) -- the same values, cheaper blocks on the
// A9
bool fe6_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_FE6"); return !(e && *e == '0'); }();
    return on;
}
// B3NATIVE_MPEG_SPLIT (default 1; 0: one thread as FE-6, not with STAGES=1) -- the worker's decoder hands each
// macroblock's reconstruction (prediction, IDCT, put / add) to a second thread through a ring
bool split_on() {
    static const bool on = [] {
        const char* e = std::getenv("B3NATIVE_MPEG_SPLIT");
#if defined(__vita__)
        return e && *e && *e != '0';
#else
        return !(e && *e == '0');
#endif
    }();
    return on;
}
// B3NATIVE_MPEG_FE7 (default 1) -- the worker's picture bytes copied into a buffer with 16 zero bytes after them
bool fe7_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_FE7"); return !(e && *e == '0'); }();
    return on;
}
// B3NATIVE_MPEG_CSC2 (default 1; 0: FE-7's csc_row16_neon + linear16 a row) -- the strips' colour conversion a luma row
// pair at a time
bool csc2_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_CSC2"); return !(e && *e == '0'); }();
    return on;
}
// B3NATIVE_JOIN_BOOST (default 0; 1: the platform's boost hook around the parse thread's waits for the reconstruction
// thread, Mpeg2Decoder::set_split_boost)
bool join_boost_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_JOIN_BOOST"); return e && *e && *e != '0'; }();
    return on;
}
// B3NATIVE_MOVIE_LINEAR (default 1; 0: none) -- the worker also writes each picture as one linear RGBA image (the
// feed's untile of the strips, alpha 0x80 -> 0xFF: Mpeg2Picture::linear)
bool linear_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MOVIE_LINEAR"); return !(e && *e == '0'); }();
    return on;
}
// L60 WP-8 C (the locked-60 plan: the menu movie at ~1.35 cores).
int csc_bench() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MPEG_CSC_BENCH"); return e && *e ? std::clamp(std::atoi(e), 0, 100000) : 0; }();
    return n;
}
struct CscBench {
    std::mutex m;
    std::uint64_t seen = 0, timed = 0, with_linear = 0, mapped = 0;
    double run_ms = 0, lin_ms = 0, bare_ms = 0;
    // with B3NATIVE_MPEG_STAGES_CPU=1: the two runs in the thread's CPU ms too
    std::uint64_t cpu_timed = 0;
    double lin_cpu_ms = 0, bare_cpu_ms = 0;
};
CscBench& csc_bench_stats() {
    static CscBench b;
    return b;
}
// B3NATIVE_MPEG_PIPE (default 1) -- a picture-level pipeline on the worker: once a picture is decoded
bool pipe_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_PIPE"); return !(e && *e == '0'); }();
    return on;
}
// B3NATIVE_FILL_REGS (default 1; 0: FE-8's band8 over the rows just written) -- with CSC2 on NEON
bool fill_regs_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_FILL_REGS"); return !(e && *e == '0'); }();
    return on;
}
// B3NATIVE_FILL_NEON -- 1: the side fill's four [1 2 1] passes through movie_fill::blur_fused
int fill_neon_mode() {
    static const int m = [] {
        const char* e = std::getenv("B3NATIVE_FILL_NEON");
        const int v = e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
        if (v == 0) return 0;
        const char* c = std::getenv("B3_FILL_CHECK");
        const int r = (v == 2 || (c && *c && *c != '0')) ? 2 : 1;
        std::printf("[mpeg2] MENU-30 P3: B3NATIVE_FILL_NEON=%d: the side fill's blur fused%s\n", v, r == 2 ? ", each picture compared with blur() (check)" : "");
        std::fflush(stdout);
        return r;
    }();
    return m;
}
// the side fill's bytes of the box sums s (ow x oh boxes) into out; returns the smallest alpha byte (blur()'s)
std::uint8_t fill_blur_sums(const std::uint16_t* s, int ow, int oh, std::uint8_t* out) {
    const int mode = fill_neon_mode();
    if (mode == 0) return b3host::movie_fill::blur(s, ow, oh, out);
    const std::uint8_t amin = b3host::movie_fill::blur_fused(s, ow, oh, out);
    if (mode == 2) {
        static std::atomic<std::uint64_t> n_checked{0}, n_differ{0};
        static thread_local std::vector<std::uint8_t> ref;   // (grows to the largest picture once)
        const std::size_t n = std::size_t(ow) * std::size_t(oh) * 4u;
        if (ref.size() < n) ref.resize(n);
        const std::uint8_t ramin = b3host::movie_fill::blur(s, ow, oh, ref.data());
        std::size_t first = n;
        for (std::size_t i = 0; i < n; ++i)
            if (ref[i] != out[i]) { first = i; break; }
        const bool same = first == n && ramin == amin;
        const std::uint64_t k = n_checked.fetch_add(1) + 1;
        const std::uint64_t d = same ? n_differ.load() : n_differ.fetch_add(1) + 1;
        if ((!same && d <= 20) || k % 300 == 0) {
            if (same)
                std::printf("[mpeg2] MENU-30 P3 fill check (B3NATIVE_FILL_NEON): %llu pictures compared with blur(), %llu differ\n",
                            (unsigned long long)k, (unsigned long long)d);
            else
                std::printf("[mpeg2] MENU-30 P3 fill check (B3NATIVE_FILL_NEON): %llu pictures compared with blur(), %llu differ (this one: %dx%d, first byte %lld: %u against %u, alpha %u against %u)\n",
                            (unsigned long long)k, (unsigned long long)d, ow, oh, first == n ? -1LL : (long long)first,
                            first == n ? 0u : unsigned(out[first]), first == n ? 0u : unsigned(ref[first]), unsigned(amin), unsigned(ramin));
            std::fflush(stdout);
        }
    }
    return amin;
}
// B3NATIVE_MPEG_BPAR (default 1; with the pipeline only) -- the worker hands a B picture to the B helper thread
// (Mpeg2Decoder::BPar) when the helper is idle and goes on with the next picture
int bpar_n() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MPEG_BPAR"); return e && *e ? std::clamp(std::atoi(e), 0, 3) : 1; }();
    return n;
}
// B3NATIVE_MPEG_STAGES=1: every 4th picture the worker decodes is timed by stage (coefficients, IDCT, prediction,
// reconstruction; the clock reads counted) for the movieahead line.
int stages_n() {
    static const int n = [] { const char* e = std::getenv("B3NATIVE_MPEG_STAGES"); return e && *e ? std::max(0, std::atoi(e)) : 0; }();
    return n;
}
bool stages_on() { return stages_n() == 1; }
// idct_dc63 (NEON on ARM) checked once against idct() for every DC value and blk[63] -1..1 (12288 blocks); a
// difference: DC-only blocks through the full IDCT, a line on stderr
bool dc63_checked() {
    static const bool ok = [] {
        const mpeg_dsp::Dc63& t = mpeg_dsp::dc63_table();
        for (int dc = -2048; dc <= 2047; ++dc)
            for (int s = -1; s <= 1; ++s) {
                std::int16_t a[64] = {}, b[64] = {};
                a[0] = b[0] = std::int16_t(dc);
                a[63] = b[63] = std::int16_t(s);
                mpeg_dsp::idct(a);
                mpeg_dsp::idct_dc63_apply(b, t);
                if (std::memcmp(a, b, sizeof a) != 0) {
                    std::fprintf(stderr, "mpeg2: FE-5 DC-only IDCT differs at dc %d, s %d (the full IDCT used)\n", dc, s);
                    return false;
                }
            }
        return true;
    }();
    return ok;
}
// idct_sparse checked once against idct() (random blocks: sparse, dense, extreme; every row set; the masks exact and
// supersets); a difference: the IDCT as FE-5's, a line on stderr
bool sparse_checked() {
    static const bool ok = [] {
        std::uint32_t x = 0x6B3Fu;
        auto rnd = [&x] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
        for (int it = 0; it < 8192; ++it) {
            alignas(16) std::int16_t a[64] = {}, c[64] = {}, o[64];
            const unsigned want = it < 256 ? unsigned(it) : rnd() & 0xFFu, kind = rnd() % 4;
            unsigned rows = 0, ac = 0;
            for (int n = 0; n < 64; ++n) {
                if (!((want >> (n >> 3)) & 1u)) continue;
                int v = 0;
                if (kind == 0) v = (rnd() % 6 == 0) ? int(rnd() % 4096) - 2048 : 0;
                else if (kind == 1) v = (rnd() % 3 == 0) ? int(rnd() % 64) - 32 : 0;
                else if (kind == 2) v = int(rnd() % 4096) - 2048;
                else v = (rnd() % 4 == 0) ? ((rnd() & 1) ? 2047 : -2048) : 0;
                if ((n & 7) && (rnd() & 1)) v = 0;   // (rows with column 0 only, too)
                a[n] = c[n] = std::int16_t(v);
                if (v) { rows |= 1u << (n >> 3); if (n & 7) ac |= 1u << (n >> 3); }
            }
            if (rnd() % 4 == 0) { rows |= rnd() & 0xFFu; ac |= rnd() & rows; }   // supersets
            mpeg_dsp::idct(a);
            mpeg_dsp::idct_sparse(c, rows, ac, o);
            if (std::memcmp(a, o, sizeof a) != 0) {
                std::fprintf(stderr, "mpeg2: FE-6 sparse IDCT differs (block %d, rows %02X; FE-5's IDCT used)\n", it, rows);
                return false;
            }
        }
        return true;
    }();
    return ok;
}
// B3NATIVE_MPEG_IDCT_NOZERO (default 0; needs FE-6's sparse IDCT) -- =1 the coded blocks' IDCT by
// mpeg_dsp::idct_sparse_nz
[[gnu::noinline]] void nz_dirty_stack(std::uint8_t v) {   // the stack below the caller's frame: v (not the zero fill)
    volatile std::uint8_t junk[1024];
    for (std::size_t i = 0; i < sizeof junk; ++i) junk[i] = std::uint8_t(v + i * 37u);
}
// (review: idct_sparse_nz out of line, so its scratch sits in the stack nz_dirty_stack just dirtied -- inlined into the
// caller, the scratch would be in the caller's own frame, above the dirtied bytes)
[[gnu::noinline]] void nz_idct_probe(const std::int16_t* c, unsigned rows, unsigned ac, std::int16_t* out) {
    mpeg_dsp::idct_sparse_nz(c, rows, ac, out);
}
bool nozero_checked() {
    static const bool ok = [] {
        std::uint32_t x = 0x2C4Du;
        auto rnd = [&x] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
        for (int it = 0; it < 8192; ++it) {
            alignas(16) std::int16_t a[64] = {}, c[64] = {}, o[64];
            const unsigned want = it < 256 ? unsigned(it) : rnd() & 0xFFu, kind = rnd() % 4;
            unsigned rows = 0, ac = 0;
            for (int n = 0; n < 64; ++n) {
                if (!((want >> (n >> 3)) & 1u)) continue;
                int v = 0;
                if (kind == 0) v = (rnd() % 6 == 0) ? int(rnd() % 4096) - 2048 : 0;
                else if (kind == 1) v = (rnd() % 3 == 0) ? int(rnd() % 64) - 32 : 0;
                else if (kind == 2) v = int(rnd() % 4096) - 2048;
                else v = (rnd() % 4 == 0) ? ((rnd() & 1) ? 2047 : -2048) : 0;
                if ((n & 7) && (rnd() & 1)) v = 0;
                a[n] = c[n] = std::int16_t(v);
                if (v) { rows |= 1u << (n >> 3); if (n & 7) ac |= 1u << (n >> 3); }
            }
            if (rnd() % 4 == 0) { rows |= rnd() & 0xFFu; ac |= rnd() & rows; }   // supersets
            mpeg_dsp::idct(a);
            nz_dirty_stack(std::uint8_t(rnd()));
            nz_idct_probe(c, rows, ac, o);
            if (std::memcmp(a, o, sizeof a) != 0) {
                std::printf("[mpeg2] IDCT_NOZERO: idct_sparse_nz differs from idct() (block %d, rows %02X): the switch off\n", it, rows);
                std::fflush(stdout);
                return false;
            }
        }
        return true;
    }();
    return ok;
}
int idct_nozero_mode() {
    static const int n = [] {
        const char* e = std::getenv("B3NATIVE_MPEG_IDCT_NOZERO");
        const int v = e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
        if (v && !nozero_checked()) return 0;
        if (v) {
            std::printf("[mpeg2] IDCT_NOZERO %d: the sparse IDCT's scratch without the zero fill%s\n", v,
                        v == 2 ? " (check: every block also through idct_sparse, the bytes compared)" : "");
            std::fflush(stdout);
        }
        return v;
    }();
    return n;
}
std::atomic<std::uint64_t> g_nz_blocks{0}, g_nz_differ{0};
// IDCT_NOZERO=2: out (idct_sparse_nz's) against idct_sparse's on the same coefficients; idct_sparse's bytes kept
[[gnu::noinline]] void nozero_check(const std::int16_t* cz, unsigned rows, unsigned ac, std::int16_t* out) {
    alignas(16) std::int16_t ref[64];
    mpeg_dsp::idct_sparse(cz, rows, ac, ref);
    const std::uint64_t n = g_nz_blocks.fetch_add(1, std::memory_order_relaxed) + 1;
    if (std::memcmp(ref, out, sizeof ref) != 0) {
        const std::uint64_t d = g_nz_differ.fetch_add(1, std::memory_order_relaxed) + 1;
        if (d <= 8) {
            int at = 0;
            while (at < 63 && ref[at] == out[at]) ++at;
            std::printf("[mpeg2] IDCT_NOZERO check: block %llu differs (rows %02X, ac %02X; first at %d: %d, not %d; "
                        "idct_sparse's bytes kept)\n", static_cast<unsigned long long>(n), rows, ac, at, int(out[at]), int(ref[at]));
            std::fflush(stdout);
        }
        std::memcpy(out, ref, sizeof ref);
    }
    if ((n & 0x7FFFFu) == 0) {
        std::printf("[mpeg2] IDCT_NOZERO check: %llu blocks compared, %llu differ\n", static_cast<unsigned long long>(n),
                    static_cast<unsigned long long>(g_nz_differ.load(std::memory_order_relaxed)));
        std::fflush(stdout);
    }
}
// MPEG_BENCH's IDCT replay (IDCT_NOZERO on): the sparse-IDCT blocks of the bench's untimed +store check pass, every 8th
// up to kCap (coefficients and row masks), on the bench's thread only (thread_local: null elsewhere)
struct NzCapture {
    static constexpr std::size_t kCap = 3072;   // (384 KB of coefficients)
    std::vector<std::int16_t> coef;
    std::vector<std::uint8_t> rows, ac;
    std::uint64_t seen = 0;
};
thread_local NzCapture* g_nz_capture = nullptr;
[[gnu::noinline]] void nozero_capture(const std::int16_t* cz, unsigned rows, unsigned ac) {
    NzCapture* c = g_nz_capture;
    if ((c->seen++ & 7u) != 0 || c->rows.size() >= NzCapture::kCap) return;
    c->coef.insert(c->coef.end(), cz, cz + 64);
    c->rows.push_back(std::uint8_t(rows));
    c->ac.push_back(std::uint8_t(ac));
}
// B3NATIVE_MPEG_IDCT4 (default 0; needs FE-6's sparse IDCT) -- =1 the coded blocks' sparse IDCT by
// mpeg_dsp::idct_sparse4
[[gnu::noinline]] void i4_idct_probe(const std::int16_t* c, unsigned rows, unsigned ac, std::int16_t* out, bool nz) {
    if (nz) mpeg_dsp::idct_sparse4_nz(c, rows, ac, out);
    else mpeg_dsp::idct_sparse4(c, rows, ac, out);
}
bool idct4_checked() {
    static const bool ok = [] {
        std::uint32_t x = 0x4D17u;
        auto rnd = [&x] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
        for (int it = 0; it < 8192; ++it) {
            alignas(16) std::int16_t a[64] = {}, c[64] = {}, o[64];
            const unsigned want = it < 256 ? unsigned(it) : rnd() & 0xFFu, kind = rnd() % 4;
            unsigned rows = 0, ac = 0;
            for (int n = 0; n < 64; ++n) {
                if (!((want >> (n >> 3)) & 1u)) continue;
                int v = 0;
                if (kind == 0) v = (rnd() % 6 == 0) ? int(rnd() % 4096) - 2048 : 0;
                else if (kind == 1) v = (rnd() % 3 == 0) ? int(rnd() % 64) - 32 : 0;
                else if (kind == 2) v = int(rnd() % 4096) - 2048;
                else v = (rnd() % 4 == 0) ? ((rnd() & 1) ? 2047 : -2048) : 0;
                if ((n & 7) && (rnd() & 1)) v = 0;   // (rows with column 0 only, too)
                a[n] = c[n] = std::int16_t(v);
                if (v) { rows |= 1u << (n >> 3); if (n & 7) ac |= 1u << (n >> 3); }
            }
            if (rnd() % 4 == 0) { rows |= rnd() & 0xFFu; ac |= rnd() & rows; }   // supersets
            mpeg_dsp::idct(a);
            for (int nz = 0; nz < 2; ++nz) {
                nz_dirty_stack(std::uint8_t(rnd()));
                i4_idct_probe(c, rows, ac, o, nz != 0);
                if (std::memcmp(a, o, sizeof a) != 0) {
                    std::printf("[mpeg2] IDCT4: idct_sparse4%s differs from idct() (block %d, rows %02X, ac %02X): the switch off\n",
                                nz ? "_nz" : "", it, rows, ac);
                    std::fflush(stdout);
                    return false;
                }
            }
        }
        return true;
    }();
    return ok;
}
int idct4_mode() {
    static const int n = [] {
        const char* e = std::getenv("B3NATIVE_MPEG_IDCT4");
        const int v = e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
        if (v && !idct4_checked()) return 0;
        if (v) {
            std::printf("[mpeg2] IDCT4 %d: the sparse IDCT's row pass four rows at once%s\n", v,
                        v == 2 ? " (check: every block also through idct_sparse, the bytes compared)" : "");
            std::fflush(stdout);
        }
        return v;
    }();
    return n;
}
std::atomic<std::uint64_t> g_i4_blocks{0}, g_i4_differ{0};
// IDCT4=2: out (idct_sparse4's) against idct_sparse's on the same coefficients; idct_sparse's bytes kept
[[gnu::noinline]] void idct4_check(const std::int16_t* cz, unsigned rows, unsigned ac, std::int16_t* out) {
    alignas(16) std::int16_t ref[64];
    mpeg_dsp::idct_sparse(cz, rows, ac, ref);
    const std::uint64_t n = g_i4_blocks.fetch_add(1, std::memory_order_relaxed) + 1;
    if (std::memcmp(ref, out, sizeof ref) != 0) {
        const std::uint64_t d = g_i4_differ.fetch_add(1, std::memory_order_relaxed) + 1;
        if (d <= 8) {
            int at = 0;
            while (at < 63 && ref[at] == out[at]) ++at;
            std::printf("[mpeg2] IDCT4 check: block %llu differs (rows %02X, ac %02X; first at %d: %d, not %d; "
                        "idct_sparse's bytes kept)\n", static_cast<unsigned long long>(n), rows, ac, at, int(out[at]), int(ref[at]));
            std::fflush(stdout);
        }
        std::memcpy(out, ref, sizeof ref);
    }
    if ((n & 0x7FFFFu) == 0) {
        std::printf("[mpeg2] IDCT4 check: %llu blocks compared, %llu differ\n", static_cast<unsigned long long>(n),
                    static_cast<unsigned long long>(g_i4_differ.load(std::memory_order_relaxed)));
        std::fflush(stdout);
    }
}
using Clock = std::chrono::steady_clock;
inline double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }
// B3NATIVE_MPEG_STAGES_CPU=1 (default 0) -- the worker's pictures (those it decodes itself, not the B helpers') also
// timed in its own thread CPU time
bool stages_cpu_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_STAGES_CPU"); return e && *e == '1'; }();
    return on;
}
// the calling thread's CPU time (ms): the Vita's runClocks (us), elsewhere CLOCK_THREAD_CPUTIME_ID (0: unknown); as
// View::hud_thread_cpu_ns
double thread_cpu_ms() {
#if defined(__vita__)
    SceKernelThreadInfo info{};
    info.size = sizeof info;
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0) return 0;
    return double(info.runClocks) / 1000.0;
#elif defined(CLOCK_THREAD_CPUTIME_ID)
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
    return double(ts.tv_sec) * 1000.0 + double(ts.tv_nsec) / 1e6;
#else
    return 0;
#endif
}

// each VLC table also in two levels -- the top byte of the 16 bits, then (only where the top byte does not decide the
// entry) the low byte in a 256-entry part, identical parts shared -- the same entry for every 16-bit index
bool vlc2_on() {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_MPEG_VLC2"); return !(e && *e == '0'); }();
    return on;
}
struct Vlc2 {
    using Entry = IpuVlcLookup::Entry;
    struct Slot { const Entry* p; std::uint32_t mask; };
    IpuVlcLookup flat;
    Slot top[256] = {};
    std::vector<Entry> store;
    bool on = true;
    static bool same(const Entry& a, const Entry& b) { return a.len == b.len && a.value == b.value && a.value2 == b.value2; }
    explicit Vlc2(IpuVlcLookup f) : flat(std::move(f)) {
        std::uint32_t at[256], mask[256];
        for (std::uint32_t hi = 0; hi < 256; ++hi) {
            const Entry* row = &flat.e[hi << 8];
            bool uniform = true;
            for (std::uint32_t lo = 1; lo < 256 && uniform; ++lo) uniform = same(row[lo], row[0]);
            const std::uint32_t n = uniform ? 1u : 256u;
            std::uint32_t found = ~0u;   // an identical part already stored
            for (std::uint32_t k = 0; k + n <= store.size() && found == ~0u; ++k) {
                bool eq = true;
                for (std::uint32_t j = 0; j < n && eq; ++j) eq = same(store[k + j], row[j]);
                if (eq) found = k;
            }
            if (found == ~0u) { found = std::uint32_t(store.size()); store.insert(store.end(), row, row + n); }
            at[hi] = found;
            mask[hi] = uniform ? 0u : 0xFFu;
        }
        for (std::uint32_t hi = 0; hi < 256; ++hi) top[hi] = Slot{store.data() + at[hi], mask[hi]};
        for (std::uint32_t x = 0; x < 65536; ++x)   // the build's own check: every index's entry as the flat table's
            if (!same(two(x), flat.e[x])) { std::fprintf(stderr, "mpeg2: VLC two-level table differs at %u (flat tables used)\n", x); on = false; break; }
        on = on && vlc2_on();
    }
    const Entry& two(std::uint32_t x) const { const Slot& s = top[(x >> 8) & 0xFFu]; return s.p[x & s.mask]; }
    const Entry& at(std::uint32_t next16) const { return on ? two(next16 & 0xFFFFu) : flat.at(next16); }
};
// a DCT table's codes of up to 9 bits with their sign bit, on the top 10 bits of the window: len = code + sign
struct DctFast {
    struct E {
        std::int16_t level; std::int8_t run; std::uint8_t len;
        std::int16_t li, ln;
    };
    E e[1024];
    bool ok = true;
    explicit DctFast(const Vlc2& t) {
        for (std::uint32_t i = 0; i < 1024; ++i) {
            const auto& v = t.at(i << 6);
            E x{0, 0, 0, 0, 0};
            if (v.len && v.len <= 10u && v.value == -1) x = E{0, -1, v.len, 0, 0};
            else if (v.len && v.value >= 0 && v.value < 64 && v.len + 1u <= 10u) {
                const bool neg = (i >> (10u - v.len - 1u)) & 1u;
                const int l = neg ? -v.value2 : v.value2;
                x = E{std::int16_t(l), std::int8_t(v.value), std::uint8_t(v.len + 1u), std::int16_t(2 * l), std::int16_t(2 * l + (l < 0 ? -1 : 1))};
            }
            e[i] = x;
        }
        for (std::uint32_t x16 = 0; x16 < 65536 && ok; ++x16) {
            const E& f = e[x16 >> 6];
            if (!f.len) continue;
            const auto& v = t.at(x16);
            const int l = ((x16 << v.len) & 0x8000u) ? -v.value2 : v.value2;
            const bool same = f.run < 0 ? (v.value == -1 && v.len == f.len)
                                        : (v.value == f.run && v.len + 1u == f.len && l == f.level && 2 * l == f.li &&
                                           2 * l + (l < 0 ? -1 : 1) == f.ln);
            if (!same) {
                std::fprintf(stderr, "mpeg2: FE-6 DCT table differs at %u (the two-level tables used)\n", x16);
                ok = false;
            }
        }
        if (!ok) for (E& x : e) x = E{0, 0, 0, 0, 0};
    }
};
std::vector<IpuVlcCode> joined(const IpuVlcCode* a, unsigned na, const IpuVlcCode* b, unsigned nb) {
    std::vector<IpuVlcCode> v(a, a + na);
    v.insert(v.end(), b, b + nb);
    return v;
}
struct Tables {
    Vlc2 mbai{ipu_vlc_build(kIpuMbai, count(kIpuMbai))};
    Vlc2 mbt_i{ipu_vlc_build(kIpuMbTypeI, count(kIpuMbTypeI))};
    Vlc2 mbt_p{ipu_vlc_build(kIpuMbTypeP, count(kIpuMbTypeP))};
    Vlc2 mbt_b{ipu_vlc_build(kIpuMbTypeB, count(kIpuMbTypeB))};
    Vlc2 motion{ipu_vlc_build(kIpuMotionMagnitude, count(kIpuMotionMagnitude))};
    Vlc2 cbp{ipu_vlc_build(kIpuCbp, count(kIpuCbp))};
    Vlc2 dc_luma{ipu_vlc_build(kIpuDcSizeLuma, count(kIpuDcSizeLuma))};
    Vlc2 dc_chroma{ipu_vlc_build(kIpuDcSizeChroma, count(kIpuDcSizeChroma))};
    Vlc2 dct_zero{[] { const auto z = joined(kIpuDctZero, count(kIpuDctZero), kIpuDctLong, count(kIpuDctLong));
                       return ipu_vlc_build(z.data(), static_cast<unsigned>(z.size())); }()};
    Vlc2 dct_one{[] { const auto o = joined(kIpuDctOne, count(kIpuDctOne), kIpuDctLong, count(kIpuDctLong));
                      return ipu_vlc_build(o.data(), static_cast<unsigned>(o.size())); }()};
    DctFast fast_zero{dct_zero}, fast_one{dct_one};
};
const Tables& tables() { static const Tables t; return t; }

// MSB-first bit reader over one picture's bytes (start code to start code), zero bits past the end
struct Bits {
    const std::uint8_t* p = nullptr;
    std::size_t n = 0, pos = 0;   // pos in bits
    // up to 25 bits from one 32-bit word (the bytes past the end read as 0, as peek_ref's bits do); more through
    // peek_ref, the original bit-by-bit loop (mpeg2_selftest compares the two)
    std::uint32_t peek(unsigned k) const {
        if (k == 0 || k > 25) return peek_ref(k);
        const std::size_t byte = pos >> 3;
        std::uint32_t w;
        if (byte + 4 <= n) {
            w = (std::uint32_t(p[byte]) << 24) | (std::uint32_t(p[byte + 1]) << 16) | (std::uint32_t(p[byte + 2]) << 8) | std::uint32_t(p[byte + 3]);
        } else {
            w = 0;
            for (std::size_t i = 0; i < 4; ++i) w = (w << 8) | (byte + i < n ? std::uint32_t(p[byte + i]) : 0u);
        }
        return (w << (pos & 7)) >> (32 - k);
    }
    std::uint32_t peek_ref(unsigned k) const {
        std::uint32_t v = 0;
        for (unsigned i = 0; i < k; ++i) {
            const std::size_t b = pos + i;
            v = (v << 1) | ((b >> 3) < n ? (p[b >> 3] >> (7 - (b & 7))) & 1u : 0u);
        }
        return v;
    }
    // peek32 without the end check: the bytes past n are zero and there are at least 16 of them (a padded copy)
    std::uint32_t peek32u() const {
        const std::size_t byte = pos >> 3;
        const unsigned sh = unsigned(pos & 7);
        std::uint32_t hi;
        std::memcpy(&hi, p + byte, 4);
        hi = __builtin_bswap32(hi);
        return sh ? (hi << sh) | (std::uint32_t(p[byte + 4]) >> (8 - sh)) : hi;
    }
    // the next 32 bits (zero past the end, as peek_ref): one unaligned big-endian word and a fifth byte
    std::uint32_t peek32() const {
        const std::size_t byte = pos >> 3;
        const unsigned sh = unsigned(pos & 7);
        if (byte + 5 <= n) {
            std::uint32_t hi;
            std::memcpy(&hi, p + byte, 4);
            hi = __builtin_bswap32(hi);
            return sh ? (hi << sh) | (std::uint32_t(p[byte + 4]) >> (8 - sh)) : hi;
        }
        std::uint64_t w = 0;
        for (std::size_t i = 0; i < 5; ++i) w = (w << 8) | (byte + i < n ? std::uint64_t(p[byte + i]) : 0u);
        return std::uint32_t(w >> (8 - sh));
    }
    std::uint32_t get(unsigned k) { const std::uint32_t v = peek(k); pos += k; return v; }
    void skip(unsigned k) { pos += k; }
    bool past_end() const { return (pos >> 3) > n; }
    void align() { pos = (pos + 7) & ~std::size_t(7); }
    // fast path for VLC lookups: 16 bits at once
    std::uint32_t peek16() const {
        const std::size_t byte = pos >> 3;
        std::uint32_t w = 0;
        for (int i = 0; i < 3; ++i) w = (w << 8) | (byte + std::size_t(i) < n ? p[byte + std::size_t(i)] : 0u);
        return (w >> (8 - (pos & 7))) & 0xFFFFu;
    }
};

// B3NATIVE_MPEG_VLC3 (default 0; the worker's, the B helpers', and with the switch on the other decoders' too, padbuf)
// -- the same values read with less work
struct R3 {
    std::uint32_t buf = 0;   // the next bits, left-aligned (the bits below the valid ones zero)
    int bits = 0;            // 16 - the valid bits in buf (after need(): <= 0, at least 16 valid)
    const std::uint8_t* ptr = nullptr;   // the next byte to load
    const std::uint8_t* base = nullptr;
    std::size_t n = 0;   // the picture's bytes (at least 16 zero bytes after them)
    static std::uint32_t be16(const std::uint8_t* p) {
        std::uint16_t h;
        std::memcpy(&h, p, 2);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        return h;
#else
        return __builtin_bswap16(h);   // (LDRH + REV16 on the A9)
#endif
    }
    static std::uint32_t be32(const std::uint8_t* p) {
        std::uint32_t w;
        std::memcpy(&w, p, 4);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        return w;
#else
        return __builtin_bswap32(w);
#endif
    }
    void load(const std::uint8_t* p, std::size_t nbytes, std::size_t pos) {
        base = p;
        n = nbytes;
        const std::size_t byte = pos >> 3;
        buf = be32(p + byte) << unsigned(pos & 7);
        bits = int(pos & 7) - 16;   // (32 - (pos & 7) valid)
        ptr = p + byte + 4;
    }
    std::size_t pos() const { return std::size_t(std::ptrdiff_t(ptr - base) * 8 + std::ptrdiff_t(bits) - 16); }
    void need() {
        if (bits > 0) {
            buf |= be16(ptr) << bits;
            ptr += 2;
            bits -= 16;
        }
    }
    std::uint32_t show(unsigned k) const { return buf >> (32u - k); }   // k 1..16, after need()
    void skip(unsigned k) { buf <<= k; bits += int(k); }                // k 0..16, after need()
};
// the first 00 00 01 at or after byte with byte + 3 < n (the byte loop's answer: a third byte above 1 rules out the
// three positions ending there, a third byte 1 not after 00 00 the same, a third byte 0 only this one)
inline std::size_t sc_fast(const std::uint8_t* p, std::size_t byte, std::size_t n) {
    while (byte + 3 < n) {
        const std::uint8_t c = p[byte + 2];
        if (c > 1) byte += 3;
        else if (c == 0) ++byte;
        else if (p[byte] == 0 && p[byte + 1] == 0) return byte;
        else byte += 3;
    }
    return byte;
}
inline std::size_t sc_slow(const std::uint8_t* p, std::size_t byte, std::size_t n) {
    while (byte + 3 < n && !(p[byte] == 0 && p[byte + 1] == 0 && p[byte + 2] == 1)) ++byte;
    return byte;
}
struct V3Tables {
    static constexpr unsigned kLongZ = 11;   // the long sub-tables: windows with 0..11 leading zeros (more: Vlc2)
    struct L { std::uint8_t len; std::int8_t run; std::int16_t level; };   // Vlc2's entry (run -1 end of block, -2 escape)
    struct Long {
        std::vector<L> e;
        std::uint32_t off[kLongZ + 1] = {};
        std::uint8_t sh[kLongZ + 1] = {};
        const L& at(std::uint32_t buf, unsigned z) const { return e[off[z] + ((buf << z) >> sh[z])]; }
    };
    std::uint32_t zero_i[1024], zero_n[1024], one_i[1024];   // len | (run + 1) << 5 | the signed 2 level (+ sign) << 16
    Long lzero, lone;
    std::uint16_t dc_luma[1024], dc_chroma[1024], mbai[2048], mbt[3][64], cbp[512], motion[2048];   // len | value << 5
    bool ok = true;
    const char* why = "";
    void bad(const char* w) { if (ok) why = w; ok = false; }
    void packed(const DctFast& f, bool intra, std::uint32_t* out) {
        for (std::uint32_t i = 0; i < 1024; ++i) {
            const DctFast::E& x = f.e[i];
            std::uint32_t w = 0;
            if (x.len && x.run < 0) w = x.len;
            else if (x.len) {
                if (x.run > 62) bad("dct run");
                w = std::uint32_t(x.len) | std::uint32_t(x.run + 1) << 5 | std::uint32_t(std::uint16_t(intra ? x.li : x.ln)) << 16;
            }
            out[i] = w;
            // unpacked again: DctFast's entry
            const unsigned len = w & 31u, r1 = (w >> 5) & 63u;
            const int l2 = std::int32_t(w) >> 16;
            const bool same = !x.len ? w == 0
                              : x.run < 0 ? (len == x.len && r1 == 0)
                                          : (len == x.len && int(r1) - 1 == x.run && l2 == (intra ? x.li : x.ln));
            if (!same) bad("dct packed");
        }
    }
    void longs(const Vlc2& t, Long& lg) {
        for (unsigned z = 0; z <= kLongZ; ++z) {
            const std::uint32_t lo = 1u << (15u - z), hi = 1u << (16u - z);   // the windows with z leading zeros
            unsigned lmax = z + 1;
            for (std::uint32_t x = lo; x < hi; ++x) lmax = std::max<unsigned>(lmax, t.at(x).len);
            const unsigned w = lmax - z;   // the sub-table's index: the top lmax bits past the zeros (the 1 included)
            lg.off[z] = std::uint32_t(lg.e.size());
            lg.sh[z] = std::uint8_t(32u - w);
            for (std::uint32_t idx = 0; idx < (1u << w); ++idx) {
                const auto& v = t.at(idx << (16u - lmax));
                if (v.value < -128 || v.value > 127) bad("long run");
                lg.e.push_back(L{v.len, std::int8_t(v.value), v.value2});
            }
        }
        for (std::uint32_t x = 1u << (15u - kLongZ); x < 65536u; ++x) {   // every window with at most kLongZ leading zeros
            const unsigned z = unsigned(__builtin_clz(x << 16));
            const L& a = lg.at(x << 16, z);
            const auto& v = t.at(x);
            if (a.len != v.len || a.run != v.value || a.level != v.value2) { bad("long codes"); return; }
        }
    }
    void flat(const Vlc2& t, unsigned w, std::uint16_t* out) {
        for (std::uint32_t i = 0; i < (1u << w); ++i) {
            const auto& v = t.at(i << (16u - w));
            if (v.len > w || (v.len && (v.value < 0 || v.value >= 2048))) bad("header code");
            out[i] = v.len ? std::uint16_t(v.len | unsigned(v.value) << 5) : std::uint16_t(0);
        }
        for (std::uint32_t x = 0; x < 65536u; ++x) {
            const std::uint16_t e = out[x >> (16u - w)];
            const auto& v = t.at(x);
            if ((e & 31u) != v.len || (v.len && int(e >> 5) != v.value)) { bad("header table"); return; }
        }
    }
    explicit V3Tables(const Tables& T) {
        packed(T.fast_zero, true, zero_i);
        packed(T.fast_zero, false, zero_n);
        packed(T.fast_one, true, one_i);
        longs(T.dct_zero, lzero);
        longs(T.dct_one, lone);
        flat(T.dc_luma, 10, dc_luma);
        flat(T.dc_chroma, 10, dc_chroma);
        flat(T.mbai, 11, mbai);
        flat(T.mbt_i, 6, mbt[0]);
        flat(T.mbt_p, 6, mbt[1]);
        flat(T.mbt_b, 6, mbt[2]);
        flat(T.cbp, 9, cbp);
        flat(T.motion, 11, motion);
    }
};
// (made on the heap at the first use: nothing in memory while the switch is off)
const V3Tables& v3_tables() {
    static const V3Tables* t = new V3Tables(tables());
    return *t;
}
int vlc3_mode() {
    static const int m = [] {
        const char* e = std::getenv("B3NATIVE_MPEG_VLC3");
        const int v = e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
        if (v == 0) return 0;
        const V3Tables& t = v3_tables();
        if (!t.ok) {
            std::printf("[mpeg2] VLC3: a table differs from the two-level tables (%s): the switch off\n", t.why);
            std::fflush(stdout);
            return 0;
        }
        std::printf("[mpeg2] VLC3 %d: the bit cache parse%s\n", v,
                    v == 2 ? " (check: every block, header read and start-code scan also the old way, compared)" : "");
        std::fflush(stdout);
        return v;
    }();
    return m;
}
std::atomic<std::uint64_t> g_v3_pics{0}, g_v3_blocks{0}, g_v3_bdiff{0}, g_v3_hdr{0}, g_v3_hdiff{0}, g_v3_sc{0}, g_v3_scdiff{0};
std::atomic<int> g_v3_lines{0};
[[gnu::noinline]] void v3_differ_line(const char* what, std::size_t pos, long long got, long long want) {
    if (g_v3_lines.fetch_add(1, std::memory_order_relaxed) >= 8) return;
    std::printf("[mpeg2] VLC3 check: %s differs at bit %zu (%lld, not %lld; the old result kept)\n", what, pos, got, want);
    std::fflush(stdout);
}
[[gnu::noinline]] void v3_check_summary() {
    const std::uint64_t p = g_v3_pics.fetch_add(1, std::memory_order_relaxed) + 1;
    if (p != 1 && p % 300 != 0) return;
    std::printf("[mpeg2] VLC3 check: %llu pictures, %llu blocks compared (%llu differ), %llu header reads (%llu differ), "
                "%llu start-code scans (%llu differ)\n",
                static_cast<unsigned long long>(p), static_cast<unsigned long long>(g_v3_blocks.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_v3_bdiff.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_v3_hdr.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_v3_hdiff.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_v3_sc.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_v3_scdiff.load(std::memory_order_relaxed)));
    std::fflush(stdout);
}

struct Frame {
    int w = 0, h = 0;     // coded (macroblock multiples)
    int dw = 0, dh = 0;   // display: the sequence's size when it was decoded (a later sequence header may change it)
    std::vector<std::uint8_t> y, cb, cr;
    int type = 0, tref = 0;
    std::uint64_t index = 0;
    // the worker's strips (mpeg2_strips at the display size sw x sh it had when decoded)
    std::shared_ptr<const std::vector<std::uint8_t>> strips;
    b3host::MovieImagePtr linear;   // B3NATIVE_MOVIE_LINEAR; FE-8: b3host::MovieImage
    int sw = 0, sh = 0;
    // B3NATIVE_MPEG_NOSTRIPS: converted into the linear image only; the strips made from these planes on first use
    // (NoStripsSource below; =2: strips holds the worker's own strips, the check's reference)
    bool nostrips = false;
    void alloc(int W, int H) {
        w = W; h = H;
        y.assign(std::size_t(W) * std::size_t(H), 0);
        cb.assign(std::size_t(W / 2) * std::size_t(H / 2), 128);
        cr.assign(std::size_t(W / 2) * std::size_t(H / 2), 128);
    }
};

// B3NATIVE_MPEG_MC2's kernels (Mpeg2Decoder::Impl d5_mb). One macroblock's prediction from one reference or two
struct Mc2Args {
    const std::uint8_t* s0 = nullptr;   // the first prediction's source: luma, or Cb (C)
    const std::uint8_t* t0 = nullptr;   // (C) its Cr
    const std::uint8_t* s1 = nullptr;   // the second prediction's (averaged in; unused when k1 is 4)
    const std::uint8_t* t1 = nullptr;
    int rw = 0;                         // the sources' stride (both references the same size)
    std::uint8_t* d = nullptr;          // out: luma 16 a row, or Cb 8 a row (C)
    std::uint8_t* e = nullptr;          // (C) Cr 8 a row
    int dw = 0;                         // out stride
};
#if defined(__ARM_NEON)
template <bool C, int K>
struct Mc2Src {
    static constexpr bool HX = (K & 1) != 0, HY = (K & 2) != 0;
    const std::uint8_t* p;
    const std::uint8_t* q;
    int rw;
    uint8x16_t a;        // HY, !HX: the previous row
    uint16x8_t lo, hi;   // HY, HX: the previous row's horizontal pair sums
    static uint8x16_t ld(const std::uint8_t* u, const std::uint8_t* w, int o) {
        if constexpr (C) return vcombine_u8(vld1_u8(u + o), vld1_u8(w + o));
        else return vld1q_u8(u + o);
    }
    void step() {
        p += rw;
        if constexpr (C) q += rw;
    }
    Mc2Src(const std::uint8_t* p_, const std::uint8_t* q_, int rw_)
        : p(p_), q(q_), rw(rw_), a(vdupq_n_u8(0)), lo(vdupq_n_u16(0)), hi(vdupq_n_u16(0)) {
        if constexpr (HY && !HX) a = ld(p, q, 0);
        if constexpr (HY && HX) {
            const uint8x16_t x = ld(p, q, 0), y = ld(p, q, 1);
            lo = vaddl_u8(vget_low_u8(x), vget_low_u8(y));
            hi = vaddl_u8(vget_high_u8(x), vget_high_u8(y));
        }
    }
    uint8x16_t next() {
        if constexpr (!HY) {
            uint8x16_t v = ld(p, q, 0);
            if constexpr (HX) v = vrhaddq_u8(v, ld(p, q, 1));
            step();
            return v;
        } else if constexpr (!HX) {
            step();
            const uint8x16_t b = ld(p, q, 0);
            const uint8x16_t v = vrhaddq_u8(a, b);
            a = b;
            return v;
        } else {
            step();
            const uint8x16_t x = ld(p, q, 0), y = ld(p, q, 1);
            const uint16x8_t nlo = vaddl_u8(vget_low_u8(x), vget_low_u8(y));
            const uint16x8_t nhi = vaddl_u8(vget_high_u8(x), vget_high_u8(y));
            const uint8x16_t v = vcombine_u8(vrshrn_n_u16(vaddq_u16(lo, nlo), 2), vrshrn_n_u16(vaddq_u16(hi, nhi), 2));
            lo = nlo;
            hi = nhi;
            return v;
        }
    }
};
template <bool C>
inline void mc2_st(std::uint8_t* d, std::uint8_t* e, uint8x16_t v) {
    if constexpr (C) {
        vst1_u8(d, vget_low_u8(v));
        vst1_u8(e, vget_high_u8(v));
    } else {
        vst1q_u8(d, v);
    }
}
template <bool C, int K0, int K1>
void mc2_k(const Mc2Args& a) {
    constexpr int H = C ? 8 : 16;
    Mc2Src<C, K0> x(a.s0, a.t0, a.rw);
    std::uint8_t* d = a.d;
    std::uint8_t* e = a.e;
    if constexpr (K1 == 4) {
        for (int j = 0; j < H; ++j) {
            mc2_st<C>(d, e, x.next());
            d += a.dw;
            if constexpr (C) e += a.dw;
        }
    } else {
        Mc2Src<C, K1> y(a.s1, a.t1, a.rw);
        for (int j = 0; j < H; ++j) {
            const uint8x16_t v0 = x.next();
            mc2_st<C>(d, e, vrhaddq_u8(v0, y.next()));
            d += a.dw;
            if constexpr (C) e += a.dw;
        }
    }
}
#else
inline int mc2_px(const std::uint8_t* r, int rw, int i, int k) {
    switch (k) {
    case 0: return r[i];
    case 1: return (r[i] + r[i + 1] + 1) >> 1;
    case 2: return (r[i] + r[rw + i] + 1) >> 1;
    default: return (r[i] + r[i + 1] + r[rw + i] + r[rw + i + 1] + 2) >> 2;
    }
}
template <bool C, int K0, int K1>
void mc2_k(const Mc2Args& a) {
    constexpr int W = C ? 8 : 16;
    for (int pl = 0; pl < (C ? 2 : 1); ++pl) {
        const std::uint8_t* s0 = pl ? a.t0 : a.s0;
        const std::uint8_t* s1 = pl ? a.t1 : a.s1;
        std::uint8_t* d = pl ? a.e : a.d;
        for (int j = 0; j < W; ++j)
            for (int i = 0; i < W; ++i) {
                int v = mc2_px(s0 + std::ptrdiff_t(j) * a.rw, a.rw, i, K0);
                if constexpr (K1 != 4) v = (v + mc2_px(s1 + std::ptrdiff_t(j) * a.rw, a.rw, i, K1) + 1) >> 1;
                d[std::ptrdiff_t(j) * a.dw + i] = std::uint8_t(v);
            }
    }
}
#endif
using Mc2Fn = void (*)(const Mc2Args&);
// [chroma][k0][k1] (k1 4: one prediction)
inline Mc2Fn mc2_fn(bool c, int k0, int k1) {
#define B3_MC2_ROW(C, K0) {&mc2_k<C, K0, 0>, &mc2_k<C, K0, 1>, &mc2_k<C, K0, 2>, &mc2_k<C, K0, 3>, &mc2_k<C, K0, 4>}
    static constexpr Mc2Fn tab[2][4][5] = {
        {B3_MC2_ROW(false, 0), B3_MC2_ROW(false, 1), B3_MC2_ROW(false, 2), B3_MC2_ROW(false, 3)},
        {B3_MC2_ROW(true, 0), B3_MC2_ROW(true, 1), B3_MC2_ROW(true, 2), B3_MC2_ROW(true, 3)}};
#undef B3_MC2_ROW
    return tab[c ? 1 : 0][k0][k1];
}
// a macroblock's prediction (py 16 a row; pc: Cb in bytes 0-7 and Cr in 8-15 of each 16-byte row) plus its coded
// blocks' residuals into the frame: 16 luma bytes a row, Cb and Cr in one register
inline void mc2_store(std::uint8_t* fy, int yw, std::uint8_t* fcb, std::uint8_t* fcr, int cw, const std::uint8_t* py,
                      const std::uint8_t* pc, std::int16_t (*blk)[64], int cbp) {
    alignas(16) static const std::int16_t kZero[64] = {};
    const std::int16_t* r[6];
    for (int k = 0; k < 6; ++k) r[k] = (cbp & (32 >> k)) ? blk[k] : kZero;
#if defined(__ARM_NEON)
    for (int h = 0; h < 2; ++h) {
        const std::int16_t* ra = r[2 * h];
        const std::int16_t* rb = r[2 * h + 1];
        for (int j = 0; j < 8; ++j) {
            const uint8x16_t p = vld1q_u8(py + (h * 8 + j) * 16);
            const int16x8_t lo = vaddq_s16(vld1q_s16(ra + 8 * j), vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(p))));
            const int16x8_t hi = vaddq_s16(vld1q_s16(rb + 8 * j), vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(p))));
            vst1q_u8(fy + std::size_t(h * 8 + j) * std::size_t(yw), vcombine_u8(vqmovun_s16(lo), vqmovun_s16(hi)));
        }
    }
    for (int j = 0; j < 8; ++j) {
        const uint8x16_t p = vld1q_u8(pc + j * 16);
        const int16x8_t lo = vaddq_s16(vld1q_s16(r[4] + 8 * j), vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(p))));
        const int16x8_t hi = vaddq_s16(vld1q_s16(r[5] + 8 * j), vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(p))));
        vst1_u8(fcb + std::size_t(j) * std::size_t(cw), vqmovun_s16(lo));
        vst1_u8(fcr + std::size_t(j) * std::size_t(cw), vqmovun_s16(hi));
    }
#else
    for (int j = 0; j < 16; ++j)
        for (int i = 0; i < 16; ++i) {
            const int v = py[j * 16 + i] + r[(j >> 3) * 2 + (i >> 3)][(j & 7) * 8 + (i & 7)];
            fy[std::size_t(j) * std::size_t(yw) + std::size_t(i)] = std::uint8_t(std::clamp(v, 0, 255));
        }
    for (int j = 0; j < 8; ++j)
        for (int i = 0; i < 8; ++i) {
            const int b = pc[j * 16 + i] + r[4][j * 8 + i], c = pc[j * 16 + 8 + i] + r[5][j * 8 + i];
            fcb[std::size_t(j) * std::size_t(cw) + std::size_t(i)] = std::uint8_t(std::clamp(b, 0, 255));
            fcr[std::size_t(j) * std::size_t(cw) + std::size_t(i)] = std::uint8_t(std::clamp(c, 0, 255));
        }
#endif
}
// B3NATIVE_MPEG_MC2=2's counts (Mpeg2Decoder::Impl mc2_check; every decoder thread)
std::atomic<std::uint64_t> g_mc2_mbs{0}, g_mc2_differ{0};
// B3NATIVE_MPEG_PLD: a prediction block's source rows (with the half-pixel row / column) prefetched; a block across the
// plane's edge not (the rare clamped path).
inline void d5_prefetch_block(const std::uint8_t* pl, int pw, int ph, int x, int y, int mvx, int mvy, int bw) {
    const int ix = x + (mvx >> 1), iy = y + (mvy >> 1), hx = mvx & 1, hy = mvy & 1;
    if (ix < 0 || iy < 0 || ix + bw + hx > pw || iy + bw + hy > ph) return;
    const std::uint8_t* s = pl + std::size_t(iy) * std::size_t(pw) + std::size_t(ix);
    const int last = bw + hx - 1;
    const bool two = (pw & 31) != 0 || (unsigned(reinterpret_cast<std::uintptr_t>(s)) & 31u) + unsigned(last) >= 32u;
    for (int j = 0; j < bw + hy; ++j) {
        const std::uint8_t* row = s + std::size_t(j) * std::size_t(pw);
#if defined(__GNUC__) || defined(__clang__)
        __builtin_prefetch(row);
        if (two) __builtin_prefetch(row + last);
#else
        (void)row;
        (void)two;
#endif
    }
}

// 16 strip pixels (64 bytes) as the feed's movie_pixels16 makes them (src/b3replay/hud.cpp: alpha a -> min(255, 2 a),
// the colour bytes copied; NEON: VLD4, VQADD.U8 a + a, VST4)
inline void linear16(std::uint8_t* dst, const std::uint8_t* src) {
#if defined(__ARM_NEON)
    uint8x16x4_t px = vld4q_u8(src);
    px.val[3] = vqaddq_u8(px.val[3], px.val[3]);
    vst4q_u8(dst, px);
#else
    std::memcpy(dst, src, 64);
    for (int x = 0; x < 16; ++x) dst[4 * x + 3] = std::uint8_t(std::min(255, 2 * int(src[4 * x + 3])));
#endif
}

// mpeg2_strips' macroblocks [k0, k1) (a half on each thread); linear (may be null): each strip row also into the linear
// image (16 mbw pixels a row)
template <bool kStrips>
std::uint32_t strips_range_t(const std::uint8_t* y, const std::uint8_t* cb, const std::uint8_t* cr, int width, int dw, int dh,
                             std::uint32_t n, std::uint32_t k0, std::uint32_t k1, std::uint8_t* out, std::uint8_t* linear,
                             std::uint16_t* sums, bool regs_only) {
    // (vita1's write_picture, moved here as it was: platform_movie.cpp and the decode-ahead worker both call it)
    alignas(16) std::uint8_t scratch[kStrips ? 16 : 1024];   // (the strip rows a macroblock that are not stored)
    (void)scratch;
    const int w = dw, h = dh, cw = width / 2;
    const int mbh = (h + 15) / 16;
    const std::size_t lrow = mbh > 0 ? std::size_t(n / std::uint32_t(mbh)) * 64u : 0u;   // the linear image's row bytes
    std::uint32_t regs = 0;
#if defined(__ARM_NEON)
    const bool csc2 = csc2_on();
    const bool sum_regs = csc2 && sums && (linear || regs_only) && fill_regs_on();
#endif
    for (std::uint32_t k = k0; k < k1; ++k) {
        const int c = int(k) / mbh, r0 = (int(k) % mbh) * 16;
        std::uint8_t* dst = kStrips ? out + std::size_t(k) * 1024u : scratch;
#if defined(__ARM_NEON)
        // B3NATIVE_FILL_REGS: a whole macroblock column inside the picture whose 16 rows make 8 row pairs each sharing
        // its chroma row (the CSC2 path below takes exactly these pairs)
        if (sum_regs && c * 16 + 16 <= w) {
            bool pairs = true;
            for (int yy = 0; yy < 16 && pairs; yy += 2) pairs = std::min(h - 1, r0 + yy) / 2 == std::min(h - 1, r0 + yy + 1) / 2;
            if (pairs) {
                const std::size_t ow = lrow / 32u;
                for (int half = 0; half < 2; ++half) {
                    uint16x8_t acc[3] = {vdupq_n_u16(0), vdupq_n_u16(0), vdupq_n_u16(0)};
                    for (int yy = half * 8; yy < half * 8 + 8; yy += 2) {
                        const int sy = std::min(h - 1, r0 + yy), sy1 = std::min(h - 1, r0 + yy + 1);
                        const std::uint8_t* yr = y + std::size_t(sy) * std::size_t(width);
                        const std::uint8_t* yr1 = y + std::size_t(sy1) * std::size_t(width);
                        const std::uint8_t* cbr = cb + std::size_t(sy / 2) * std::size_t(cw);
                        const std::uint8_t* crr = cr + std::size_t(sy / 2) * std::size_t(cw);
                        std::uint8_t* d = dst + yy * 64;
                        std::uint8_t* lin = linear ? linear + std::size_t(r0 + yy) * lrow + std::size_t(c) * 64u : nullptr;
                        mpeg_dsp::csc_rows32_neon_t<true, kStrips>(yr + c * 16, yr1 + c * 16, cbr + c * 8, crr + c * 8, d, d + 64, lin, lin ? lin + lrow : nullptr, acc);
                    }
                    std::uint16_t* o = sums + (std::size_t(r0 / 8 + half) * ow + std::size_t(2 * c)) * 4u;
                    for (int ch = 0; ch < 3; ++ch) {   // (band8's reduction: pixels 0-7, 8-15)
                        const uint32x4_t q = vpaddlq_u16(acc[ch]);
                        const uint32x2_t b = vpadd_u32(vget_low_u32(q), vget_high_u32(q));
                        o[ch] = std::uint16_t(vget_lane_u32(b, 0));
                        o[4 + ch] = std::uint16_t(vget_lane_u32(b, 1));
                    }
                    o[3] = o[7] = std::uint16_t(64u * 255u);
                }
                ++regs;
                continue;
            }
        }
#endif
        for (int yy = 0; yy < 16; ++yy) {
            const int sy = std::min(h - 1, r0 + yy);
            const std::uint8_t* yr = y + std::size_t(sy) * std::size_t(width);
            const std::uint8_t* cbr = cb + std::size_t(sy / 2) * std::size_t(cw);
            const std::uint8_t* crr = cr + std::size_t(sy / 2) * std::size_t(cw);
            std::uint8_t* d = dst + yy * 64;
            std::uint8_t* lin = linear ? linear + std::size_t(r0 + yy) * lrow + std::size_t(c) * 64u : nullptr;
#if defined(__ARM_NEON)
            if (csc2 && yy < 15 && c * 16 + 16 <= w) {   // a row pair sharing its chroma row, both rows at once
                const int sy1 = std::min(h - 1, r0 + yy + 1);
                if (sy1 / 2 == sy / 2) {
                    const std::uint8_t* yr1 = y + std::size_t(sy1) * std::size_t(width);
                    mpeg_dsp::csc_rows32_neon_t<false, kStrips>(yr + c * 16, yr1 + c * 16, cbr + c * 8, crr + c * 8, d, d + 64, lin, lin ? lin + lrow : nullptr, nullptr);
                    ++yy;   // (the pair's second row done)
                    continue;
                }
            }
            if (c * 16 + 16 <= w) {   // a whole macroblock column inside the picture: sixteen pixels at once
                mpeg_dsp::csc_row16_neon(yr + c * 16, cbr + c * 8, crr + c * 8, d);
                if (lin) linear16(lin, d);
                continue;
            }
#endif
            int last = -1;
            mpeg_dsp::CscChroma ch{};
            for (int x = 0; x < 16; ++x) {
                const int sx = std::min(w - 1, c * 16 + x);
                if (sx / 2 != last) { last = sx / 2; ch = mpeg_dsp::csc_chroma(cbr[last], crr[last]); }
                mpeg_dsp::csc_pixel(yr[sx], ch, 0, 0, d + x * 4);
            }
            if (lin) linear16(lin, d);
        }
        if (sums && linear) {   // this macroblock's boxes (2c, 2c + 1) x (r0 / 8, r0 / 8 + 1) of the side fill's sums
            const std::size_t ow = lrow / 32u;
            const std::uint8_t* lb = linear + std::size_t(r0) * lrow + std::size_t(c) * 64u;
            b3host::movie_fill::band8(lb, lrow, 16, sums + (std::size_t(r0 / 8) * ow + std::size_t(2 * c)) * 4u);
            b3host::movie_fill::band8(lb + 8u * lrow, lrow, 16, sums + (std::size_t(r0 / 8 + 1) * ow + std::size_t(2 * c)) * 4u);
        }
    }
    return regs;
}
std::uint32_t strips_range(const std::uint8_t* y, const std::uint8_t* cb, const std::uint8_t* cr, int width, int dw, int dh,
                           std::uint32_t n, std::uint32_t k0, std::uint32_t k1, std::uint8_t* out, std::uint8_t* linear,
                           std::uint16_t* sums = nullptr, bool regs_only = false) {
    return strips_range_t<true>(y, cb, cr, width, dw, dh, n, k0, k1, out, linear, sums, regs_only);
}
// the linear image (and the sums) without the strips (strips_range_t<false>)
std::uint32_t linear_range(const std::uint8_t* y, const std::uint8_t* cb, const std::uint8_t* cr, int width, int dw, int dh,
                           std::uint32_t n, std::uint32_t k0, std::uint32_t k1, std::uint8_t* linear, std::uint16_t* sums) {
    return strips_range_t<false>(y, cb, cr, width, dw, dh, n, k0, k1, nullptr, linear, sums, false);
}

// b3host/movie_strips.h, B3NATIVE_MPEG_NOSTRIPS: the mode the platform gave (Mpeg2Decoder::set_ahead), the counts for
// the lines
std::atomic<int> g_ns_mode{0};
std::atomic<std::uint64_t> g_ns_pictures{0}, g_ns_checked{0}, g_ns_check_differ{0};
std::atomic<std::uint64_t> g_ns_built{0}, g_ns_built_us{0}, g_ns_compared{0}, g_ns_differ{0};
// the strips of a picture made on first use from its frame's planes (held: the pool hands a frame out again only at
// use_count 1, and nothing writes a decoded frame's planes again), by the same strips_range as the worker's
struct NoStripsSource final : b3host::MovieStripsSource {
    NoStripsSource(std::shared_ptr<const Frame> fr, int w, int h, std::shared_ptr<const std::vector<std::uint8_t>> old)
        : f(std::move(fr)), sw(w), sh(h), n(std::uint32_t(std::max(0, ((w + 15) / 16) * ((h + 15) / 16)))), ref(std::move(old)) {}
    std::uint32_t bytes() const override { return n * 1024u; }
    bool made() const override {
        std::lock_guard<std::mutex> l(mu);
        return buf != nullptr;
    }
    std::shared_ptr<const std::vector<std::uint8_t>> get() const override {
        std::lock_guard<std::mutex> l(mu);
        if (buf) return buf;
        const Clock::time_point t0 = Clock::now();
        auto v = std::make_shared<std::vector<std::uint8_t>>(std::size_t(n) * 1024u);
        if (n && f) strips_range(f->y.data(), f->cb.data(), f->cr.data(), f->w, sw, sh, n, 0, n, v->data(), nullptr);
        const std::uint64_t us = std::uint64_t(ms_since(t0) * 1000.0);
        const std::uint64_t k = g_ns_built.fetch_add(1, std::memory_order_relaxed) + 1;
        g_ns_built_us.fetch_add(us, std::memory_order_relaxed);
        std::uint64_t differ = 0;
        std::size_t first = 0;
        if (ref) {   // =2: every byte against the worker's own strips
            g_ns_compared.fetch_add(1, std::memory_order_relaxed);
            if (ref->size() != v->size()) differ = 1;
            else if (std::memcmp(ref->data(), v->data(), v->size()) != 0) {
                first = v->size();
                for (std::size_t i = 0; i < v->size(); ++i)
                    if ((*ref)[i] != (*v)[i]) {
                        if (first == v->size()) first = i;
                        ++differ;
                    }
            }
        }
        if (differ) {
            g_ns_differ.fetch_add(1, std::memory_order_relaxed);
            buf = ref;
        } else {
            buf = std::move(v);
        }
        if (k == 1 || k % 10 == 0 || differ) {
            std::printf("[mpeg2] NOSTRIPS (B3NATIVE_MPEG_NOSTRIPS %d): %llu strips made from the kept planes (%.2f ms each; this "
                        "one %llu us), %llu compared with the worker's strips (%llu differ%s); %llu pictures converted without "
                        "strips, %llu checked (%llu differ)\n",
                        g_ns_mode.load(std::memory_order_relaxed), static_cast<unsigned long long>(k),
                        double(g_ns_built_us.load(std::memory_order_relaxed)) / 1000.0 / double(k), static_cast<unsigned long long>(us),
                        static_cast<unsigned long long>(g_ns_compared.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_ns_differ.load(std::memory_order_relaxed)),
                        differ ? "; THIS ONE DIFFERS: the worker's kept" : "",
                        static_cast<unsigned long long>(g_ns_pictures.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_ns_checked.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(g_ns_check_differ.load(std::memory_order_relaxed)));
            if (differ)
                std::printf("[mpeg2] NOSTRIPS check: strips made from the planes (%dx%d) differ from the worker's at +0x%zX: %llu "
                            "bytes\n", sw, sh, first, static_cast<unsigned long long>(differ));
            std::fflush(stdout);
        }
        f.reset();     // (the frame back to its pool once no one else holds it)
        ref.reset();
        return buf;
    }
    mutable std::mutex mu;
    mutable std::shared_ptr<const Frame> f;
    int sw = 0, sh = 0;
    std::uint32_t n = 0;
    mutable std::shared_ptr<const std::vector<std::uint8_t>> ref, buf;
};

// one unit of the reconstruction thread's work (Mpeg2Decoder::Split)
struct SplitJob {
    std::uint8_t kind = 0;      // 0 a macroblock, 1 colour conversion
    std::uint8_t np = 0;        // predictions: 0 none (intra), 1, 2 (the second averaged into the first)
    std::uint8_t cbp = 0;       // the coded blocks (32 >> k)
    std::uint8_t dc = 0;        // bit k: block k DC-only (idct_fe6's dc_only)
    std::int16_t mbx = 0, mby = 0;
    const Frame* ref[2] = {nullptr, nullptr};
    int mv[2][2] = {{0, 0}, {0, 0}};
    std::uint8_t rows[6] = {}, ac[6] = {};
    alignas(16) std::int16_t coef[6][64] = {};   // the coded blocks' coefficients (zero again after the IDCT)
    // kind 1: macroblocks [k0, k1) of the frame's strips (and linear image)
    std::uint8_t* strips = nullptr;
    std::uint8_t* linear = nullptr;
    std::uint16_t* sums = nullptr;   // the side fill's box sums (null: none)
    std::uint32_t n = 0, k0 = 0, k1 = 0;
    Frame* frame = nullptr;     // the picture being decoded (both kinds)
};

}  // namespace

// the decode-ahead worker and what it hands over (mpeg2_decoder.h set_ahead). One mutex; the worker decodes outside it.
// Stream offsets count the bytes since the decoder's reset.
struct Mpeg2Decoder::Ahead {
    struct Rec {   // a picture the worker decoded: its unit [s, e) (picture start code .. the next start code)
        std::uint64_t s = 0, e = 0;
        int pct = 0, tref = 0;
        std::shared_ptr<Frame> f;
    };
    struct Chunk { std::uint64_t at = 0; std::vector<std::uint8_t> bytes; };
    int lead = 0;
    bool planes = true;                   // the decoder in step wants the planes too (else a B picture's are dropped)
    int nostrips = 0;                     // B3NATIVE_MPEG_NOSTRIPS, from the platform: 0 off, 1 on, 2 the check
    std::mutex mu;
    std::condition_variable cv_w, cv_r;   // the worker's wake-up; the decoder's (a picture, a stop)
    std::deque<Chunk> store;              // the bytes put, from min(fed, cursor) on
    std::uint64_t put_end = 0, fed = 0, cursor = 0;   // bytes put; bytes fed (compared); bytes the worker took
    std::deque<Rec> recs;                 // decoded, not yet taken (at most `lead`)
    // the next picture to hand over (its decode order number in the worker's decoder) and the pictures done before an
    // earlier one (B3NATIVE_MPEG_BPAR: the B helper's), held until it is handed over (counted against `lead` too)
    std::uint64_t pub_next = 0;
    struct Held { Rec r; bool fail = false; };
    std::map<std::uint64_t, Held> pub_wait;
    std::uint64_t gen = 0;                // + 1 at each restart: the worker drops its decoder
    bool enabled = false, stopped = false, quit = false;
    std::atomic<bool> oom{false};         // a movie thread's allocation failed (the decoder in step ends the movie)
    AheadStats st;
    std::thread th;

    void start(int lead_pictures);
    void stop();
    void restart();                       // the decoder's reset: a new stream
    void put(const std::uint8_t* d, std::size_t n);
    void feed_check(const std::uint8_t* d, std::size_t n);   // the bytes fed: the same as put? (else off)
    void drop_unfed();
    void off(const char* why);            // not used again until restart() (the lock held by the caller)
    std::shared_ptr<Frame> take(std::uint64_t s, std::uint64_t e, int pct, int tref);
    bool gate(std::uint64_t g);           // worker: room for one more picture (false: drop this decoder)
    struct Times {   // one worker picture's
        double decode_ms = 0, strips_ms = 0, coef = 0, idct = 0, pred = 0, store = 0, clock = 0;
        bool split = false, linear = false;   // with the reconstruction thread (its busy ms, the parse thread's waits)
        double split_wait = 0, split_recon = 0;
        bool mapped = false;    // the linear image in a platform block (B3NATIVE_MOVIE_ZEROCOPY); its clean's ms
        double clean_ms = 0, fill_ms = 0;   // (the side fill's blur passes)
        bool fill = false;
        bool pipe = false, fill_regs = false;   // converted on the pipeline thread; the fill's sums from the registers
        bool bpar = false, b_self = false;      // decoded and converted on the B helper
        double pipe_wait_ms = 0, gate_ms = 0;   // the worker's waits for the pipeline thread / at the gate
        int period = 0;   // the sampling period (0: FE-5's timing)
        // B3NATIVE_MPEG_STAGES_CPU: the worker's thread CPU ms for the decode / its own conversion
        double cpu_decode_ms = -1, cpu_strips_ms = -1;
        // B3NATIVE_MPEG_STAGES_CPU: Pipe::convert's parts in the converting thread's CPU ms: strips_range, the planes
        // copy, the blur, set_fill, the clean; the B helper's decode
        double cpu_cv[5] = {-1, -1, -1, -1, -1};
        double cpu_bdecode_ms = -1;
        std::uint64_t reads = 0, pooled = 0, fresh = 0;
        bool staged = false;
    };
    void publish(std::uint64_t g, Rec&& r, const Times& t);
    void account(const Times& t);         // (lock held) the picture's times into st
    // a picture handed over in decode order (seq: its number in the worker's decoder); fail: the B helper could not
    // decode it (the worker is then not used for this stream: off(), the pictures decoded in step)
    void publish_seq(std::uint64_t g, std::uint64_t seq, Rec&& r, const Times& t, bool fail = false);
    void trim();                          // (lock held)
    void run();
};

// prediction blocks across a reference's edge (any thread; the movieahead line's count)
std::atomic<std::uint64_t> g_edge{0};

// the reconstruction thread. The worker's decoder (the parse thread) fills a ring slot per macroblock (next(), push())
// and per half of a colour conversion; this thread runs them in order (Impl::recon)
namespace {
void (*g_split_init)() = nullptr;
void (*g_split_tick)() = nullptr;
void (*g_split_boost)(int) = nullptr;
inline void split_boost(int on) {
    if (g_split_boost && join_boost_on()) g_split_boost(on);
}
}  // namespace
struct Mpeg2Decoder::Split {
    static constexpr std::uint32_t kRing = 128, kBatch = 32;
    std::vector<SplitJob> ring = std::vector<SplitJob>(kRing);
    std::atomic<std::uint32_t> head{0}, tail{0};       // pushed (parse thread); done (this thread)
    std::atomic<bool> push_waits{false}, work_waits{false};
    bool flush = false, quit = false;                  // (under mu)
    std::mutex mu;
    std::condition_variable cv;
    Impl* owner = nullptr;                             // the decoder whose jobs these are (set before its first push)
    // this thread's: busy time (each batch's, added before its last job's tail store), the sampled stages (Impl's
    // samp_n)
    std::atomic<std::uint64_t> busy_ns{0};
    double s_idct = 0, s_pred = 0, s_store = 0;
    std::uint64_t s_reads = 0;
    int c_blk = 0, c_pred = 0, c_store = 0;
    double wait_ms = 0;                                // the parse thread's waits (its own)
    std::atomic<bool> oom{false};                      // a job failed to allocate (the worker drops the stream)
    std::thread th;

    Split() { th = std::thread([this] { loop(); }); }
    ~Split() {
        {
            std::lock_guard<std::mutex> l(mu);
            quit = true;
        }
        cv.notify_all();
        th.join();
    }
    SplitJob& next() {   // the parse thread: the next free slot (waits while the ring is full)
        const std::uint32_t h = head.load(std::memory_order_relaxed);
        if (h - tail.load(std::memory_order_acquire) >= kRing) {
            const Clock::time_point t0 = Clock::now();
            split_boost(1);
            {
                std::unique_lock<std::mutex> l(mu);
                push_waits.store(true);
                cv.notify_all();   // (the worker may wait for a batch: everything pushed is due)
                cv.wait(l, [&] { return h - tail.load(std::memory_order_acquire) <= kRing - kBatch; });
                push_waits.store(false);
            }
            split_boost(0);
            wait_ms += ms_since(t0);
        }
        return ring[h % kRing];
    }
    void push(bool now = false) {   // now: wake the thread for this job (a colour conversion half)
        const std::uint32_t h = head.load(std::memory_order_relaxed) + 1u;
        head.store(h);   // (seq_cst with work_waits: either this sees the wait, or the waiter sees the job)
        if (now) {   // (always: the thread may be on its way into the wait; flush cleared by the next drain)
            std::lock_guard<std::mutex> l(mu);
            flush = true;
            cv.notify_all();
        } else if (work_waits.load() && h - tail.load(std::memory_order_acquire) >= kBatch) {
            std::lock_guard<std::mutex> l(mu);
            cv.notify_all();
        }
    }
    void drain() {   // the parse thread: every job pushed done
        const std::uint32_t h = head.load(std::memory_order_relaxed);
        if (tail.load(std::memory_order_acquire) == h) return;
        const Clock::time_point t0 = Clock::now();
        split_boost(1);
        {
            std::unique_lock<std::mutex> l(mu);
            flush = true;
            push_waits.store(true);
            cv.notify_all();
            cv.wait(l, [&] { return tail.load(std::memory_order_acquire) == h; });
            push_waits.store(false);
            flush = false;
        }
        split_boost(0);
        wait_ms += ms_since(t0);
    }
    void run_job(SplitJob& j);   // (after Impl)
    void loop() {
        if (g_split_init) g_split_init();
        std::uint32_t t = 0;
        for (;;) {
            if (head.load(std::memory_order_acquire) == t) {
                std::unique_lock<std::mutex> l(mu);
                work_waits.store(true);   // (seq_cst with push()'s head store)
                cv.wait(l, [&] {
                    const std::uint32_t pending = head.load(std::memory_order_acquire) - t;
                    return quit || (pending != 0u && (pending >= kBatch || flush || push_waits.load()));
                });
                work_waits.store(false);
                if (head.load(std::memory_order_acquire) == t && quit) return;
            }
            if (g_split_tick) g_split_tick();
            const Clock::time_point t0 = Clock::now();
            const std::uint32_t h = head.load(std::memory_order_acquire);
            for (; t != h; ++t) {
                try {
                    run_job(ring[t % kRing]);
                } catch (const std::bad_alloc&) {   // the job not done; the tail still moves (drain() waits on it)
                    oom.store(true);
                    movie_oom("FE-7 reconstruction thread");
                }
                if (t + 1u == h) busy_ns.fetch_add(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count()));
                tail.store(t + 1u);   // (seq_cst with push_waits)
                if (push_waits.load() && (h - (t + 1u) <= kRing - kBatch || t + 1u == h)) {
                    std::lock_guard<std::mutex> l(mu);
                    cv.notify_all();
                }
            }
        }
    }
};

// the pipeline thread. The worker's decoder hands each decoded picture over (submit(): its frame, the strips / linear
// image it took from its pools, the display size, the record and the decode's times) and goes on with the next
namespace {
void (*g_pipe_init)() = nullptr;
void (*g_pipe_tick)() = nullptr;
void (*g_bpar_init)() = nullptr;
}  // namespace
struct Mpeg2Decoder::Pipe {
    struct Job {
        std::shared_ptr<Frame> f;
        std::shared_ptr<std::vector<std::uint8_t>> strips;
        std::shared_ptr<b3host::MovieImage> lin;
        int hsize = 0, vsize = 0;
        bool drop_planes = false;   // a B picture's planes not kept (as the worker's own path: !planes && !fe5)
        int nostrips = 0;           // 1 no strips (strips null), 2 the check (Impl::nostrips_now)
        std::uint64_t gen = 0;
        std::uint64_t seq = 0;      // its decode order number (Ahead::publish_seq)
        Ahead::Rec rec;             // (rec.f: the frame, set when published)
        Ahead::Times tm;            // the decode's part
    };
    Ahead* spec = nullptr;
    std::mutex mu;
    std::condition_variable cv_job, cv_done;
    bool pending = false, busy = false, quit = false;   // a job given and not started; given and not yet published
    Job job;
    std::vector<std::uint16_t> sums;   // the side fill's box sums (this thread's)
    std::thread th;

    explicit Pipe(Ahead* a) : spec(a) { th = std::thread([this] { loop(); }); }
    ~Pipe() {
        {
            std::unique_lock<std::mutex> l(mu);
            cv_done.wait(l, [&] { return !busy; });
            quit = true;
        }
        cv_job.notify_all();
        if (th.joinable()) th.join();
    }
    void submit(Job&& j) {
        std::unique_lock<std::mutex> l(mu);
        if (busy) {
            const Clock::time_point t0 = Clock::now();
            cv_done.wait(l, [&] { return !busy; });
            j.tm.pipe_wait_ms = ms_since(t0);
        }
        job = std::move(j);
        pending = busy = true;
        l.unlock();
        cv_job.notify_one();
    }
    void drain() {
        std::unique_lock<std::mutex> l(mu);
        cv_done.wait(l, [&] { return !busy; });
    }
    void loop() {
        if (g_pipe_init) g_pipe_init();
        std::unique_lock<std::mutex> l(mu);
        for (;;) {
            cv_job.wait(l, [&] { return quit || pending; });
            if (!pending) return;   // (quit)
            pending = false;
            Job j = std::move(job);
            l.unlock();
            if (g_pipe_tick) g_pipe_tick();
            try {
                run(j);
            } catch (const std::bad_alloc&) {   // the picture published as failed (the stream dropped)
                movie_oom("FE-10 pipeline thread");
                fail(j);
            }
            j = Job{};   // (the references let go before the decoder may look for a free buffer again)
            l.lock();
            busy = false;
            cv_done.notify_all();
        }
    }
    // the worker's own path (Impl::pump, pipe off) for one picture, without the FE-7 split's halves (also the B
    // helper's): the strips, the linear image, the side fill, the clean; the frame's strips / image set
    static void convert(Frame& f, int hsize, int vsize, std::shared_ptr<std::vector<std::uint8_t>> strips, std::shared_ptr<b3host::MovieImage> lin,
                        bool drop_planes, std::vector<std::uint16_t>& sums, Ahead::Times& tm, int nostrips = 0) {
        const Clock::time_point t1 = Clock::now();
        // B3NATIVE_MPEG_STAGES_CPU=1: each part in this thread's CPU ms (a read at each part's end; the parts this
        // picture skips count 0; the L60 bench's extra runs not in any part)
        const bool ccpu = stages_cpu_on();
        double cmark = ccpu ? thread_cpu_ms() : 0.0;
        if (ccpu)
            for (double& c : tm.cpu_cv) c = 0;
        auto cpart = [&](int k) {
            if (!ccpu) return;
            const double c = thread_cpu_ms();
            tm.cpu_cv[k] += c - cmark;
            cmark = c;
        };
        const int dmbw = (hsize + 15) / 16, dmbh = (vsize + 15) / 16;
        const std::uint32_t n = std::uint32_t(std::max(0, dmbw * dmbh));
        std::uint16_t* s = nullptr;
        if (lin && b3host::movie_fill_on() && b3host::movie_fill::exact_int(16 * dmbw, 16 * dmbh)) {
            sums.resize(std::size_t(n) * 16u);
            s = sums.data();
        }
        // B3NATIVE_MOVIE_GPUCSC: a picture in a mapped block with every box sum from the registers
        std::uint32_t regs = 0;
        bool gpu = strips && lin && s && b3host::movie_gpucsc() > 0 && lin->mapped() && hsize % 16 == 0 && vsize % 16 == 0 && hsize <= f.w &&
                   vsize <= f.h && dmbw * 16 == hsize && dmbh * 16 == vsize && csc2_on() && fill_regs_on();
#if !defined(__ARM_NEON)
        gpu = false;   // (the box sums come from the registers only on NEON)
#endif
        if (gpu) {
            regs = strips_range(f.y.data(), f.cb.data(), f.cr.data(), f.w, hsize, vsize, n, 0, n, strips->data(), nullptr, s, true);
            if (regs != n) gpu = false;
        }
        if (!gpu && !strips && lin)   // =1: no strips
            regs = linear_range(f.y.data(), f.cb.data(), f.cr.data(), f.w, hsize, vsize, n, 0, n, lin->data(), s);
        else if (!gpu)
            regs = strips_range(f.y.data(), f.cb.data(), f.cr.data(), f.w, hsize, vsize, n, 0, n, strips->data(), lin ? lin->data() : nullptr, s);
        if (nostrips == 2 && strips && lin && !gpu && n > 0) {   // MPEG D2 =2: the conversion without the strips against this one
            thread_local std::vector<std::uint8_t> nl;
            thread_local std::vector<std::uint16_t> nsum;
            nl.resize(std::size_t(n) * 1024u);
            if (s) nsum.resize(std::size_t(n) * 16u);
            const std::uint32_t regs2 = linear_range(f.y.data(), f.cb.data(), f.cr.data(), f.w, hsize, vsize, n, 0, n, nl.data(), s ? nsum.data() : nullptr);
            const bool differ = regs2 != regs || std::memcmp(nl.data(), lin->data(), std::size_t(n) * 1024u) != 0 ||
                                (s && std::memcmp(nsum.data(), s, std::size_t(n) * 16u * sizeof(std::uint16_t)) != 0);
            const std::uint64_t k = g_ns_checked.fetch_add(1, std::memory_order_relaxed) + 1;
            const std::uint64_t d = differ ? g_ns_check_differ.fetch_add(1, std::memory_order_relaxed) + 1
                                           : g_ns_check_differ.load(std::memory_order_relaxed);
            if (k == 1 || k % 300 == 0 || (differ && d <= 10)) {
                std::printf("[mpeg2] NOSTRIPS check: %llu pictures' linear image and side fill sums made without the strips compared "
                            "with the conversion's, %llu differ%s\n", static_cast<unsigned long long>(k),
                            static_cast<unsigned long long>(d), differ ? " (this one: the conversion's kept)" : "");
                std::fflush(stdout);
            }
        }
        cpart(0);   // strips_range (the strips, the linear image, the box sums)
        if (lin && b3host::movie_gpucsc() > 0)
            (gpu ? b3host::movie_image_pool().planes : b3host::movie_image_pool().planes_cpu).fetch_add(1, std::memory_order_relaxed);
        if (gpu) {
            std::uint8_t* o = lin->data();
            const int cw = f.w / 2;
            for (int r = 0; r < vsize; ++r, o += hsize) std::memcpy(o, f.y.data() + std::size_t(r) * std::size_t(f.w), std::size_t(hsize));
            for (const std::vector<std::uint8_t>* pl : {&f.cb, &f.cr})
                for (int r = 0; r < vsize / 2; ++r, o += hsize / 2)
                    std::memcpy(o, pl->data() + std::size_t(r) * std::size_t(cw), std::size_t(hsize / 2));
            lin->set_planes(hsize, vsize);
            // =2: every 30th the reference conversion of the planes against the strips (the feed's untile, alpha 0xFF)
            b3host::MovieImagePool& ip = b3host::movie_image_pool();
            if (b3host::movie_gpucsc() == 2 && ip.planes.load(std::memory_order_relaxed) % 30 == 1) {
                thread_local std::vector<std::uint8_t> ref;
                ref.resize(std::size_t(hsize) * std::size_t(vsize) * 4u);
                b3host::movie_csc_ref(lin->data(), hsize, vsize, ref.data());
                std::uint64_t differ = 0;
                for (int c = 0; c < dmbw; ++c)
                    for (int r = 0; r < vsize; ++r) {
                        const std::uint8_t* sp = strips->data() + std::size_t(c) * std::size_t(vsize) * 64u + std::size_t(r) * 64u;
                        const std::uint8_t* rp = ref.data() + (std::size_t(r) * std::size_t(hsize) + std::size_t(c) * 16u) * 4u;
                        for (int k = 0; k < 64; ++k) differ += (k & 3) == 3 ? (rp[k] != std::min(255, 2 * int(sp[k]))) : rp[k] != sp[k];
                    }
                const std::uint64_t k = ip.ref_checked.fetch_add(1, std::memory_order_relaxed) + 1;
                const std::uint64_t d = ip.ref_differ.fetch_add(differ, std::memory_order_relaxed) + differ;
                if (differ || k % 10 == 1) {
                    std::printf("[mpeg2] MENU-60 planes check (B3NATIVE_MOVIE_GPUCSC 2): %llu pictures' reference conversion compared with their "
                                "strips, %llu bytes differ (this one %llu)\n", (unsigned long long)k, (unsigned long long)d, (unsigned long long)differ);
                    std::fflush(stdout);
                }
            }
        }
        cpart(1);   // the planes copy (0 off the GPUCSC path)
        if (const int every = csc_bench(); every > 0) {   // B3NATIVE_MPEG_CSC_BENCH: the conversion timed again
            const double run_ms = ms_since(t1);
            CscBench& b = csc_bench_stats();
            bool due = false;
            {
                std::lock_guard<std::mutex> lk(b.m);
                due = b.seen++ % std::uint64_t(every) == 0;
            }
            if (due && n > 0) {
                thread_local std::vector<std::uint8_t> ts, tl;
                thread_local std::vector<std::uint16_t> tsum;
                ts.resize(std::size_t(n) * 1024u);
                tl.resize(std::size_t(n) * 1024u);
                if (s) tsum.resize(std::size_t(n) * 16u);
                const double ca = ccpu ? thread_cpu_ms() : 0.0;
                const Clock::time_point a = Clock::now();
                strips_range(f.y.data(), f.cb.data(), f.cr.data(), f.w, hsize, vsize, n, 0, n, ts.data(), tl.data(), s ? tsum.data() : nullptr);
                const Clock::time_point c = Clock::now();
                const double cc = ccpu ? thread_cpu_ms() : 0.0;
                strips_range(f.y.data(), f.cb.data(), f.cr.data(), f.w, hsize, vsize, n, 0, n, ts.data(), nullptr, nullptr);
                const double lin_ms = std::chrono::duration<double, std::milli>(c - a).count(), bare_ms = ms_since(c);
                const double ce = ccpu ? thread_cpu_ms() : 0.0;
                std::lock_guard<std::mutex> lk(b.m);
                if (ccpu) {   // the linear image's own CPU = with it less without it
                    ++b.cpu_timed;
                    b.lin_cpu_ms += cc - ca;
                    b.bare_cpu_ms += ce - cc;
                    if (b.cpu_timed % 30 == 0) {
                        const double kc = 1.0 / double(b.cpu_timed);
                        std::printf("[mpeg2] MENU-30 M3 csc bench CPU (B3NATIVE_MPEG_CSC_BENCH %d, B3NATIVE_MPEG_STAGES_CPU 1): %llu pictures: "
                                    "strips_range with the linear image (and the side fill's sums) %.2f ms CPU, without them %.2f ms CPU a "
                                    "picture (the linear image's own share, the sums included: %.2f ms; scratch memory, cached)\n",
                                    every, (unsigned long long)b.cpu_timed, b.lin_cpu_ms * kc, b.bare_cpu_ms * kc,
                                    (b.lin_cpu_ms - b.bare_cpu_ms) * kc);
                        std::fflush(stdout);
                    }
                }
                ++b.timed;
                b.with_linear += lin ? 1 : 0;
                b.mapped += lin && lin->mapped() ? 1 : 0;
                b.run_ms += run_ms;
                b.lin_ms += lin_ms;
                b.bare_ms += bare_ms;
                if (b.timed % 30 == 0) {
                    const double k = 1.0 / double(b.timed);
                    std::printf("[mpeg2] L60 WP-8 csc bench (B3NATIVE_MPEG_CSC_BENCH %d): %llu pictures timed: the conversion as run %.2f ms (%llu with the "
                                "linear image, %llu of them mapped), again with the linear image in cached memory %.2f ms, without it %.2f ms a picture\n",
                                every, (unsigned long long)b.timed, b.run_ms * k, (unsigned long long)b.with_linear, (unsigned long long)b.mapped,
                                b.lin_ms * k, b.bare_ms * k);
                    std::fflush(stdout);
                }
            }
        }
        if (ccpu) cmark = thread_cpu_ms();   // (the bench's runs left out)
        double fill_ms = 0;
        if (s) {
            const Clock::time_point c0 = Clock::now();
            const std::uint8_t amin = fill_blur_sums(s, 2 * dmbw, 2 * dmbh, lin->fill_data());
            cpart(2);   // the blur
            lin->set_fill(2 * dmbw, 2 * dmbh, amin);
            cpart(3);   // set_fill
            fill_ms = ms_since(c0);
        }
        double clean_ms = 0;
        if (lin && lin->mapped()) {
            const Clock::time_point c0 = Clock::now();
            lin->clean();
            clean_ms = ms_since(c0);
            cpart(4);   // the clean
        }
        f.nostrips = nostrips != 0 && lin && !gpu && !drop_planes;   // MPEG D2
        if (f.nostrips && !strips) g_ns_pictures.fetch_add(1, std::memory_order_relaxed);
        f.strips = std::move(strips);
        f.linear = std::move(lin);
        f.sw = hsize;
        f.sh = vsize;
        if (drop_planes) {
            std::vector<std::uint8_t>().swap(f.y);
            std::vector<std::uint8_t>().swap(f.cb);
            std::vector<std::uint8_t>().swap(f.cr);
        }
        tm.strips_ms = ms_since(t1);
        tm.linear = f.linear != nullptr;
        tm.mapped = f.linear && f.linear->gpu_ready();
        tm.clean_ms = clean_ms;
        tm.fill = s != nullptr;
        tm.fill_ms = fill_ms;
        tm.fill_regs = s != nullptr && n > 0 && regs == n;
    }
    // a job that failed to allocate: the worker's stream dropped (Ahead::oom: the decoder in step ends the movie) and
    // the picture handed over as failed, so the pictures after it are not held for it
    void fail(Job& j) {
        spec->oom.store(true);
        try {
            spec->publish_seq(j.gen, j.seq, std::move(j.rec), j.tm, true);
        } catch (const std::bad_alloc&) {
            std::lock_guard<std::mutex> l(spec->mu);
            spec->off("OWN-A1: a movie thread's allocation failed");
        }
    }
    void run(Job& j) {
        convert(*j.f, j.hsize, j.vsize, std::move(j.strips), std::move(j.lin), j.drop_planes, sums, j.tm, j.nostrips);
        j.tm.pipe = true;
        j.rec.f = std::move(j.f);
        spec->publish_seq(j.gen, j.seq, std::move(j.rec), j.tm);
    }
};

// the B helper thread. The worker's decoder gives it a B picture when it is idle (idle(): no job given and not yet
// handed over) with everything the picture's decode reads
struct Mpeg2Decoder::BPar {
    struct Job {
        std::vector<std::uint8_t> bytes;   // the picture's bytes (from the worker's Bits) + 16 zero bytes
        std::size_t n = 0, pos = 0;        // (the Bits' size and bit position: at the first slice)
        int hsize = 0, vsize = 0, mbw = 0, mbh = 0, tref = 0, dc_prec = 0, qst = 0, ivf = 0, alt = 0;
        int f_code[2][2] = {{15, 15}, {15, 15}};
        std::uint8_t wi[64] = {}, wn[64] = {};
        std::uint64_t index = 0;
        std::shared_ptr<Frame> fwd, bwd;
        std::shared_ptr<std::vector<std::uint8_t>> strips;
        std::shared_ptr<b3host::MovieImage> lin;
        bool drop_planes = false;
        int nostrips = 0;   // MPEG D2 (Pipe::convert)
        std::uint64_t gen = 0, seq = 0;
        Ahead::Rec rec;
        Ahead::Times tm;
    };
    Ahead* spec = nullptr;
    std::mutex mu;
    std::condition_variable cv_job, cv_done;
    bool pending = false, busy = false, quit = false;
    Job job;
    std::unique_ptr<Impl> d;   // the helper's decoder (made on its thread: after Impl)
    std::string err;
    std::uint64_t decoded = 0;
    std::vector<std::uint16_t> sums;
    std::thread th;

    explicit BPar(Ahead* a) : spec(a) { th = std::thread([this] { loop(); }); }
    ~BPar();
    bool idle() {
        std::lock_guard<std::mutex> l(mu);
        return !busy;
    }
    void submit(Job&& j) {   // (only when idle())
        std::unique_lock<std::mutex> l(mu);
        job = std::move(j);
        pending = busy = true;
        l.unlock();
        cv_job.notify_one();
    }
    void drain() {
        std::unique_lock<std::mutex> l(mu);
        cv_done.wait(l, [&] { return !busy; });
    }
    void loop() {
        if (g_bpar_init) g_bpar_init();
        std::unique_lock<std::mutex> l(mu);
        for (;;) {
            cv_job.wait(l, [&] { return quit || pending; });
            if (!pending) return;   // (quit)
            pending = false;
            Job j = std::move(job);
            l.unlock();
            try {
                run(j);
            } catch (const std::bad_alloc&) {   // the picture published as failed, the helper's decoder made afresh
                movie_oom("FE-11 B helper");
                d.reset();
                spec->oom.store(true);
                try {
                    spec->publish_seq(j.gen, j.seq, std::move(j.rec), j.tm, true);
                } catch (const std::bad_alloc&) {
                    std::lock_guard<std::mutex> g(spec->mu);
                    spec->off("OWN-A1: a movie thread's allocation failed");
                }
            }
            j = Job{};   // (the references and buffers let go of before the worker may look for a free one again)
            l.lock();
            busy = false;
            cv_done.notify_all();
        }
    }
    void run(Job& j);   // (after Impl)
};

struct Mpeg2Decoder::Impl {
    std::vector<std::uint8_t> buf;   // unconsumed stream bytes
    // buf[0]'s stream offset; the worker this decoder takes pictures from (null: none); spec: this is the worker's
    // decoder (no output queue; strips made; gate / publish around each picture) for generation spec_gen
    std::uint64_t base = 0;
    Mpeg2Decoder::Ahead* ahead = nullptr;
    Mpeg2Decoder::Ahead* spec = nullptr;
    std::uint64_t spec_gen = 0;
    bool planes = true;   // emit the planes also when the frame has strips
    bool eos = false;
    bool ended = false;   // a sequence_end_code was met: later bytes (padding, a stale buffer) are ignored
    std::deque<Mpeg2Picture> out;
    std::string* err = nullptr;
    std::uint64_t* decoded = nullptr;

    // sequence
    bool have_seq = false, mpeg2 = false;
    int hsize = 0, vsize = 0, mbw = 0, mbh = 0;
    std::uint8_t wi[64], wn[64];   // natural order
    std::uint8_t wi_default[64], wn_default[64];
    // picture
    int pct = 0, tref = 0, f_code[2][2] = {{15, 15}, {15, 15}}, dc_prec = 0, pic_struct = 3, fpfd = 1, cmv = 0;
    int qst = 0, ivf = 0, alt = 0;
    // references
    std::shared_ptr<Frame> fwd, bwd, cur;   // fwd: older reference, bwd: newer (B pictures predict from both)
    std::shared_ptr<Frame> held;            // the newest I / P, output when the next I / P arrives
    std::uint64_t index = 0;
    const bool fe5 = fe5_on();
    const Tables& T = tables();
    const mpeg_dsp::Dc63& dc63 = mpeg_dsp::dc63_table();
    const bool dc63_on = fe5 && dc63_checked();
    std::vector<std::shared_ptr<Frame>> frame_pool;
    std::size_t frame_cap = 12;   // 16 with B3NATIVE_MPEG_NOSTRIPS (the platform's pending pictures hold frames)
    std::vector<std::shared_ptr<std::vector<std::uint8_t>>> strips_pool;
    std::vector<std::uint8_t> mb_done;   // the macroblocks this picture wrote
    std::uint64_t pooled = 0, fresh = 0;   // buffers reused / made
    // ms in each, clock reads
    bool timing = false, samp_started = false;
    double t_coef = 0, t_idct = 0, t_pred = 0, t_store = 0;
    std::uint64_t t_reads = 0;
    // mpeg2_bench, B3NATIVE_MPEG_BENCH: the work this decoder does, cumulative: 0 the parse only (the coefficients
    // decoded, no IDCT, prediction or store), 1 + the IDCT, 2 + the prediction
    int bench_stage = 3;
    bool bench = false;   // (a bench decoder, set_bench_stage: no b3host_phase -- not the game thread)
    std::uint32_t nx16(const Bits& b) const { return fe5 ? b.peek32() >> 16 : b.peek16(); }
    const bool fe6 = fe5 && fe6_on();
    const bool sparse_on = fe6 && sparse_checked();
    const int nz_mode = sparse_on ? idct_nozero_mode() : 0;   // B3NATIVE_MPEG_IDCT_NOZERO (0 off, 1 on, 2 the check)
    const int i4_mode = sparse_on ? idct4_mode() : 0;         // B3NATIVE_MPEG_IDCT4 (0 off, 1 on, 2 the check)
    const int idct_alt = nz_mode | (i4_mode << 2);            // (0: idct_sparse, the default path's one test)
    const int v3_mode = fe6 ? vlc3_mode() : 0;                 // B3NATIVE_MPEG_VLC3 (0 off, 1 on, 2 the check)
    const V3Tables* v3 = v3_mode ? &v3_tables() : nullptr;     // (padded pictures only: picture())
    const int mc2_mode = fe5 ? mc2_mode_init() : 0;            // B3NATIVE_MPEG_MC2 (0 off, 1 on, 2 the check; d5_mb)
    const int pld_mode = fe5 ? pld_mode_init() : 0;            // B3NATIVE_MPEG_PLD (0 off, 1 on)
    const bool d5_on = mc2_mode != 0 || pld_mode != 0;
    std::int16_t cz[64] = {};   // the coefficients of the block being decoded (zero between blocks)
    // the reconstruction thread (the worker's decoder only: Ahead::run sets it when split_on()); sp: this picture's
    // (null: reconstructed here); padded: the picture's bytes are padbuf's (16 zero bytes after them: Bits::peek32u)
    Mpeg2Decoder::Split* split = nullptr;
    Mpeg2Decoder::Split* sp = nullptr;
    bool padded = false;
    std::vector<std::uint8_t> padbuf;
    std::vector<std::shared_ptr<b3host::MovieImage>> linear_pool;
    std::vector<std::uint16_t> fill_sums;                            // the side fill's box sums (B3NATIVE_MOVIE_FILL)
    Mpeg2Decoder::Pipe* pipe = nullptr;   // the pipeline thread (the worker's decoder only: Ahead::run sets it)
    std::vector<Mpeg2Decoder::BPar*> bpars;   // the B helpers
    std::uint64_t pseq = 0;               // the worker's pictures handed over so far (their decode order numbers)
    // a scan position: m = w[n] * qs; w = n | its row bit << 8 | its row bit if n is past column 0 << 16 | (n is
    // neither 0 nor 63) << 24 (the masks OR-ed a coefficient)
    struct QP { std::int32_t m; std::uint32_t w; };
    struct QTab { int qs = -1, alt = -1; unsigned gen = ~0u; QP e[64]; };
    QTab qt[2];          // [intra]
    unsigned qgen = 0;   // + 1 at every quantiser matrix change
    const QP* qtab(bool intra, int qs) {
        QTab& q = qt[intra ? 1 : 0];
        if (q.qs != qs || q.alt != alt || q.gen != qgen) {
            const std::uint8_t* scan = alt ? kAlternate : kZigzag;
            const std::uint8_t* w = intra ? wi : wn;
            for (int p = 0; p < 64; ++p) {
                const int n = scan[p];
                const std::uint8_t rb = std::uint8_t(1u << (n >> 3));
                q.e[p] = QP{std::int32_t(w[n]) * qs, std::uint32_t(n) | std::uint32_t(rb) << 8 | std::uint32_t((n & 7) ? rb : 0) << 16 |
                                                     std::uint32_t(n != 0 && n != 63) << 24};
            }
            q.qs = qs; q.alt = alt; q.gen = qgen;
        }
        return q.e;
    }
    // FE-6 sampled stages (stages_n() >= 2: every Nth block / prediction / reconstruction of the worker's pictures)
    int samp_n = 0, samp_blk = 0, samp_pred = 0, samp_store = 0;
    double clk_ms = 0;   // one clock read's cost (calibrated)
    bool samp_now = false;
    Clock::time_point samp_t1, samp_t2;   // (FE-5's block: around its IDCT)
    void sampling_start() {
        samp_n = stages_n() >= 2 ? stages_n() : 0;
        if (!samp_n) return;
        Clock::time_point a = Clock::now();
        const Clock::time_point a0 = a;
        for (int i = 0; i < 256; ++i) a = Clock::now();
        clk_ms = std::chrono::duration<double, std::milli>(a - a0).count() / 256.0;
    }
    bool tick(int& c) { if (!samp_n || ++c < samp_n) return false; c = 0; return true; }
    double scaled(Clock::time_point a, Clock::time_point b) const {
        return (std::chrono::duration<double, std::milli>(b - a).count() - clk_ms) * double(samp_n);
    }

    // a buffer the pool alone holds (else a new one, pooled up to `cap`): the other holders (the decoder in step, the
    // platform, the capture) release theirs on other threads; the fence orders their last reads before our writes
    template <class P, class Make>
    P pooled_get(std::vector<P>& pool, std::size_t cap, Make make) {
        for (P& c : pool)
            if (c.use_count() == 1) {
                std::atomic_thread_fence(std::memory_order_acquire);
                ++pooled;
                return c;
            }
        ++fresh;
        P n = make();
        if (pool.size() < cap) pool.push_back(n);
        return n;
    }
    std::shared_ptr<Frame> new_frame(int W, int H) {
        if (!fe5) {
            auto f = std::make_shared<Frame>();
            f->alloc(W, H);
            return f;
        }
        std::shared_ptr<Frame> f = pooled_get(frame_pool, frame_cap, [&] { auto n = std::make_shared<Frame>(); n->alloc(W, H); return n; });
        if (f->w != W || f->h != H || f->y.size() != std::size_t(W) * std::size_t(H)) f->alloc(W, H);   // (planes dropped / resized)
        f->strips.reset();
        f->sw = f->sh = 0;
        f->nostrips = false;   // MPEG D2
        mb_done.assign(std::size_t(W / 16) * std::size_t(H / 16), 0);
        return f;
    }
    std::shared_ptr<std::vector<std::uint8_t>> new_strips(std::size_t bytes) {
        if (!fe5) return std::make_shared<std::vector<std::uint8_t>>(bytes);
        auto s = pooled_get(strips_pool, 8, [&] { return std::make_shared<std::vector<std::uint8_t>>(bytes); });
        if (s->size() != bytes) s->resize(bytes);   // (every byte written by mpeg2_strips)
        return s;
    }
    // B3NATIVE_MPEG_NOSTRIPS: the worker's pictures converted on the pipeline thread / a B helper (Pipe::convert)
    // without strips (1) or with the check (2)
    int nostrips_now() const {
        return spec && spec->nostrips && fe5 && linear_on() && b3host::movie_gpucsc() == 0 ? spec->nostrips : 0;
    }
    std::shared_ptr<b3host::MovieImage> new_linear(std::size_t bytes) {
        auto s = pooled_get(linear_pool, 12, [&] { return std::make_shared<b3host::MovieImage>(bytes); });
        s->resize(bytes);   // (every byte written by strips_range; not cleaned, no fill until made again)
        return s;
    }
    // the macroblocks a picture did not write, as the zeroed planes of Frame::alloc had them (Y 0, Cb / Cr 128)
    void fill_undone(Frame& f) {
        const int mw = f.w / 16, cw = f.w / 2;
        for (std::size_t a = 0; a < mb_done.size(); ++a) {
            if (mb_done[a]) continue;
            const int mx = int(a % std::size_t(mw)), my = int(a / std::size_t(mw));
            for (int j = 0; j < 16; ++j) std::memset(f.y.data() + std::size_t(my * 16 + j) * std::size_t(f.w) + std::size_t(mx * 16), 0, 16);
            for (int j = 0; j < 8; ++j) {
                std::memset(f.cb.data() + std::size_t(my * 8 + j) * std::size_t(cw) + std::size_t(mx * 8), 128, 8);
                std::memset(f.cr.data() + std::size_t(my * 8 + j) * std::size_t(cw) + std::size_t(mx * 8), 128, 8);
            }
        }
    }
    void put_mb(Frame& f, int mbx, int mby, const std::uint8_t* py, const std::uint8_t* pcb, const std::uint8_t* pcr,
                std::int16_t (*blk)[64], int cbp) {
        if (bench_stage < 3) [[unlikely]] return;   // the bench's parse / IDCT / prediction levels
        Clock::time_point t0;
        if (timing) { t0 = Clock::now(); t_reads += 2; }
        const bool s = tick(samp_store);
        if (s) t0 = Clock::now();
        if (fe5) mb_done[std::size_t(mby) * std::size_t(f.w / 16) + std::size_t(mbx)] = 1;
        store(f, mbx, mby, py, pcb, pcr, blk, cbp);
        if (timing) t_store += ms_since(t0);
        if (s) { t_store += scaled(t0, Clock::now()); t_reads += 2; }
    }
    void predict(const Frame& ref, int mbx, int mby, int mvx, int mvy, std::uint8_t* py, std::uint8_t* pcb, std::uint8_t* pcr, bool average) {
        if (bench_stage < 2) [[unlikely]] return;   // the bench's parse / IDCT levels (nothing stored after)
        Clock::time_point t0;
        if (timing) { t0 = Clock::now(); t_reads += 2; }
        const bool s = tick(samp_pred);
        if (s) t0 = Clock::now();
        predict_mb(ref, mbx, mby, mvx, mvy, py, pcb, pcr, average);
        if (timing) t_pred += ms_since(t0);
        if (s) { t_pred += scaled(t0, Clock::now()); t_reads += 2; }
    }
    void run_idct(std::int16_t* blk, bool dc_only) {
        if (bench_stage < 1) [[unlikely]] return;   // the bench's parse level (the block left as parsed)
        Clock::time_point t0;
        if (timing) { t0 = Clock::now(); t_reads += 2; }
        if (samp_now) samp_t1 = Clock::now();
        if (!(dc_only && dc63_on && blk[63] >= -1 && blk[63] <= 1 && (mpeg_dsp::idct_dc63_apply(blk, dc63), true))) {
#if defined(__ARM_NEON)
            mpeg_dsp::idct_neon(blk);   // the same results, four lanes at a time (mpeg_dsp.h, mpeg2_selftest)
#else
            mpeg_dsp::idct(blk);
#endif
        }
        if (samp_now) samp_t2 = Clock::now();
        if (timing) t_idct += ms_since(t0);
    }
    // the IDCT of cz into out (cz left zero): DC-only blocks in closed form, the others by idct_sparse
    void idct_fe6(unsigned rows, unsigned ac, bool dc_only, std::int16_t* out) { idct_fe6(cz, rows, ac, dc_only, out); }
    // (of any block kept zero: the ring's)
    void idct_fe6(std::int16_t* cz, unsigned rows, unsigned ac, bool dc_only, std::int16_t* out) const {
        if (dc_only && dc63_on && cz[63] >= -1 && cz[63] <= 1) {
            out[0] = cz[0];
            out[63] = cz[63];
            mpeg_dsp::idct_dc63_apply(out, dc63);
            cz[0] = cz[63] = 0;
            return;
        }
        if (sparse_on) {
            if (idct_alt == 0) mpeg_dsp::idct_sparse(cz, rows, ac, out);
            else {   // / D4 (idct4_mode)
                if (bench && g_nz_capture) [[unlikely]] nozero_capture(cz, rows, ac);   // (MPEG_BENCH's replay)
                if (i4_mode) {   // (IDCT4 2 or IDCT_NOZERO 2: idct4_check against idct_sparse covers both switches)
                    if (nz_mode) mpeg_dsp::idct_sparse4_nz(cz, rows, ac, out);
                    else mpeg_dsp::idct_sparse4(cz, rows, ac, out);
                    if (i4_mode == 2 || nz_mode == 2) [[unlikely]] idct4_check(cz, rows, ac, out);
                } else {
                    mpeg_dsp::idct_sparse_nz(cz, rows, ac, out);
                    if (nz_mode == 2) [[unlikely]] nozero_check(cz, rows, ac, out);
                }
            }
        } else {
            std::memcpy(out, cz, 64 * sizeof(std::int16_t));
#if defined(__ARM_NEON)
            mpeg_dsp::idct_neon(out);
#else
            mpeg_dsp::idct(out);
#endif
        }
        for (int r = 0; r < 8; ++r)
            if ((rows >> r) & 1u) std::memset(cz + 8 * r, 0, 8 * sizeof(std::int16_t));
    }

    bool fail(const std::string& m) { if (err->empty()) *err = m; return false; }

    // ---- headers ----
    void load_matrix(Bits& b, std::uint8_t* m) {
        for (int i = 0; i < 64; ++i) m[kZigzag[i]] = static_cast<std::uint8_t>(b.get(8));
    }
    bool sequence_header(Bits& b) {
        hsize = int(b.get(12)); vsize = int(b.get(12));
        b.skip(4 + 4 + 18 + 1 + 10 + 1);   // aspect, frame rate, bit rate, marker, vbv, constrained
        if (b.get(1)) load_matrix(b, wi_default); else std::memcpy(wi_default, kDefaultIntra, 64);
        if (b.get(1)) load_matrix(b, wn_default); else std::memset(wn_default, 16, 64);
        std::memcpy(wi, wi_default, 64); std::memcpy(wn, wn_default, 64);
        ++qgen;
        mbw = (hsize + 15) / 16; mbh = (vsize + 15) / 16;
        have_seq = true;
        return true;
    }
    bool extension(Bits& b) {
        const int id = int(b.get(4));
        if (id == 1) {   // sequence extension
            mpeg2 = true;
            b.skip(8);   // profile and level
            const int progressive = int(b.get(1)), chroma = int(b.get(2));
            hsize |= int(b.get(2)) << 12; vsize |= int(b.get(2)) << 12;
            mbw = (hsize + 15) / 16; mbh = (vsize + 15) / 16;
            (void)progressive;
            if (chroma != 1) return fail("mpeg2: chroma format " + std::to_string(chroma) + " (only 4:2:0)");
        } else if (id == 8) {   // picture coding extension
            f_code[0][0] = int(b.get(4)); f_code[0][1] = int(b.get(4));
            f_code[1][0] = int(b.get(4)); f_code[1][1] = int(b.get(4));
            // 1..9, or 15 for a direction not used; 0 and 10..14 are forbidden / reserved [6.3.10, Table 7-7]
            for (const auto& fs : f_code)
                for (const int fc : fs)
                    if (fc == 0 || (fc > 9 && fc != 15)) return fail("mpeg2: invalid f_code " + std::to_string(fc));
            dc_prec = int(b.get(2)); pic_struct = int(b.get(2));
            b.skip(1);   // top_field_first
            fpfd = int(b.get(1)); cmv = int(b.get(1)); qst = int(b.get(1)); ivf = int(b.get(1)); alt = int(b.get(1));
            if (pic_struct != 3) return fail("mpeg2: field pictures (picture_structure " + std::to_string(pic_struct) + ")");
            if (!fpfd) return fail("mpeg2: frame_pred_frame_dct 0 (field prediction / field DCT)");
            if (cmv) return fail("mpeg2: concealment motion vectors");
        } else if (id == 3) {   // quant matrix extension
            if (b.get(1)) load_matrix(b, wi);
            if (b.get(1)) load_matrix(b, wn);
            ++qgen;
        }
        return true;
    }

    // ---- motion ----
    int motion_delta(Bits& b, int fcode) {
        // a vector in a direction whose f_code is 15 ("not used"), or none came (the MPEG-1 default): the residual size
        // r = f_code - 1 would be out of range
        if (fcode < 1 || fcode > 9) { fail("mpeg2: motion vector with f_code " + std::to_string(fcode)); return 0; }
        const std::uint32_t nx = nx16(b);
        int code;
        if (nx & 0x8000u) { b.skip(1); code = 0; }
        else {
            const auto& e = T.motion.at(nx);
            if (!e.len) { fail("mpeg2: bad motion code"); return 0; }
            b.skip(e.len);
            code = b.get(1) ? -e.value : e.value;
        }
        const int r = fcode - 1;
        if (r == 0 || code == 0) return code;
        const int residual = int(b.get(unsigned(r)));
        const int mag = ((std::abs(code) - 1) << r) + residual + 1;
        return code < 0 ? -mag : mag;
    }
    static int wrap(int v, int fcode) {
        const int r = fcode - 1, f = 1 << r, low = -16 * f, high = 16 * f - 1, range = 32 * f;
        if (v < low) v += range;
        else if (v > high) v -= range;
        return v;
    }

    // ---- prediction ----
    // a block whose source (with its half-pixel neighbour) lies inside the reference -- nearly all of them -- from row
    // pointers
    template <int W>
    static void predict_rows(const std::uint8_t* s, int rw, int hx, int hy, int bh, std::uint8_t* dst, int dw, bool average) {
#if defined(__ARM_NEON)
        if constexpr (W == 16) {
            for (int j = 0; j < bh; ++j) {
                const std::uint8_t* r0 = s + std::size_t(j) * std::size_t(rw);
                uint8x16_t v;
                if (!hx && !hy) v = vld1q_u8(r0);
                else if (hx && !hy) v = vrhaddq_u8(vld1q_u8(r0), vld1q_u8(r0 + 1));
                else if (!hx) v = vrhaddq_u8(vld1q_u8(r0), vld1q_u8(r0 + rw));
                else {
                    const uint8x16_t a = vld1q_u8(r0), b = vld1q_u8(r0 + 1), c = vld1q_u8(r0 + rw), d = vld1q_u8(r0 + rw + 1);
                    const uint16x8_t lo = vaddq_u16(vaddl_u8(vget_low_u8(a), vget_low_u8(b)), vaddl_u8(vget_low_u8(c), vget_low_u8(d)));
                    const uint16x8_t hi = vaddq_u16(vaddl_u8(vget_high_u8(a), vget_high_u8(b)), vaddl_u8(vget_high_u8(c), vget_high_u8(d)));
                    v = vcombine_u8(vrshrn_n_u16(lo, 2), vrshrn_n_u16(hi, 2));
                }
                std::uint8_t* o = dst + j * dw;
                if (average) v = vrhaddq_u8(vld1q_u8(o), v);
                vst1q_u8(o, v);
            }
        } else {
            for (int j = 0; j < bh; ++j) {
                const std::uint8_t* r0 = s + std::size_t(j) * std::size_t(rw);
                uint8x8_t v;
                if (!hx && !hy) v = vld1_u8(r0);
                else if (hx && !hy) v = vrhadd_u8(vld1_u8(r0), vld1_u8(r0 + 1));
                else if (!hx) v = vrhadd_u8(vld1_u8(r0), vld1_u8(r0 + rw));
                else {
                    const uint16x8_t t = vaddq_u16(vaddl_u8(vld1_u8(r0), vld1_u8(r0 + 1)), vaddl_u8(vld1_u8(r0 + rw), vld1_u8(r0 + rw + 1)));
                    v = vrshrn_n_u16(t, 2);
                }
                std::uint8_t* o = dst + j * dw;
                if (average) v = vrhadd_u8(vld1_u8(o), v);
                vst1_u8(o, v);
            }
        }
#else
        for (int j = 0; j < bh; ++j) {
            const std::uint8_t* r0 = s + std::size_t(j) * std::size_t(rw);
            const std::uint8_t* r1 = r0 + rw;
            std::uint8_t* o = dst + j * dw;
            for (int i = 0; i < W; ++i) {
                int v;
                if (!hx && !hy) v = r0[i];
                else if (hx && !hy) v = (r0[i] + r0[i + 1] + 1) >> 1;
                else if (!hx) v = (r0[i] + r1[i] + 1) >> 1;
                else v = (r0[i] + r0[i + 1] + r1[i] + r1[i + 1] + 2) >> 2;
                o[i] = average ? std::uint8_t((int(o[i]) + v + 1) >> 1) : std::uint8_t(v);
            }
        }
#endif
    }
    static void predict_block(const std::uint8_t* ref, int rw, int rh, int x, int y, int mvx, int mvy, int bw, int bh,
                              std::uint8_t* dst, int dw, bool average) {
        const int ix = x + (mvx >> 1), iy = y + (mvy >> 1), hx = mvx & 1, hy = mvy & 1;
        if (ix >= 0 && iy >= 0 && ix + bw + hx <= rw && iy + bh + hy <= rh && (bw == 16 || bw == 8)) {
            const std::uint8_t* s = ref + std::size_t(iy) * std::size_t(rw) + std::size_t(ix);
            if (bw == 16) predict_rows<16>(s, rw, hx, hy, bh, dst, dw, average);
            else predict_rows<8>(s, rw, hx, hy, bh, dst, dw, average);
            return;
        }
        if ((bw == 16 || bw == 8) && bh <= 16 && fe7_on()) {
            // across the edge: the source block (with its half-pixel neighbour row / column) copied with
            // predict_block_ref's clamp, then the row code on the copy: the same pixels in the same formulas
            g_edge.fetch_add(1, std::memory_order_relaxed);
            alignas(16) std::uint8_t tmp[17 * 32];
            const int cw = bw + hx, ch = bh + hy;
            for (int j = 0; j < ch; ++j) {
                const std::uint8_t* row = ref + std::size_t(std::clamp(iy + j, 0, rh - 1)) * std::size_t(rw);
                for (int i = 0; i < cw; ++i) tmp[j * 32 + i] = row[std::clamp(ix + i, 0, rw - 1)];
            }
            if (bw == 16) predict_rows<16>(tmp, 32, hx, hy, bh, dst, dw, average);
            else predict_rows<8>(tmp, 32, hx, hy, bh, dst, dw, average);
            return;
        }
        predict_block_ref(ref, rw, rh, x, y, mvx, mvy, bw, bh, dst, dw, average);
    }
    static void predict_block_ref(const std::uint8_t* ref, int rw, int rh, int x, int y, int mvx, int mvy, int bw, int bh,
                                  std::uint8_t* dst, int dw, bool average) {
        const int ix = x + (mvx >> 1), iy = y + (mvy >> 1), hx = mvx & 1, hy = mvy & 1;
        for (int j = 0; j < bh; ++j)
            for (int i = 0; i < bw; ++i) {
                auto px = [&](int xx, int yy) {
                    xx = std::clamp(xx, 0, rw - 1); yy = std::clamp(yy, 0, rh - 1);
                    return int(ref[std::size_t(yy) * std::size_t(rw) + std::size_t(xx)]);
                };
                int v;
                if (!hx && !hy) v = px(ix + i, iy + j);
                else if (hx && !hy) v = (px(ix + i, iy + j) + px(ix + i + 1, iy + j) + 1) >> 1;
                else if (!hx && hy) v = (px(ix + i, iy + j) + px(ix + i, iy + j + 1) + 1) >> 1;
                else v = (px(ix + i, iy + j) + px(ix + i + 1, iy + j) + px(ix + i, iy + j + 1) + px(ix + i + 1, iy + j + 1) + 2) >> 2;
                std::uint8_t& d = dst[j * dw + i];
                d = average ? std::uint8_t((int(d) + v + 1) >> 1) : std::uint8_t(v);
            }
    }
    // the macroblock's prediction (16x16 luma, two 8x8 chroma) from one reference, or averaged into an existing one
    void predict_mb(const Frame& ref, int mbx, int mby, int mvx, int mvy, std::uint8_t* py, std::uint8_t* pcb, std::uint8_t* pcr, bool average) {
        predict_block(ref.y.data(), ref.w, ref.h, mbx * 16, mby * 16, mvx, mvy, 16, 16, py, 16, average);
        // chroma vectors: the luma vector / 2, truncated towards zero [7.6.3.7]
        const int cx = mvx / 2, cy = mvy / 2;
        predict_block(ref.cb.data(), ref.w / 2, ref.h / 2, mbx * 8, mby * 8, cx, cy, 8, 8, pcb, 8, average);
        predict_block(ref.cr.data(), ref.w / 2, ref.h / 2, mbx * 8, mby * 8, cx, cy, 8, 8, pcr, 8, average);
    }

    // B3NATIVE_MPEG_MC2 (default 0; not on the reconstruction thread's path, B3NATIVE_MPEG_SPLIT) -- =1 the inter
    // macroblocks (coded, uncoded and skipped; picture_mbs / picture_mbs3) predicted by mc2_pred
    static int mc2_mode_init() {
        static const int m = [] {
            const char* e = std::getenv("B3NATIVE_MPEG_MC2");
            const int v = e && *e ? std::clamp(std::atoi(e), 0, 2) : 0;
            if (v == 0) return 0;
            if (const int bad = mc2_selfcheck(0xD5C2u, 4096); bad != 0) {
                std::printf("[mpeg2] MC2: %d of 4096 random macroblocks differ from predict_block_ref + store_ref: the switch off\n", bad);
                std::fflush(stdout);
                return 0;
            }
            std::printf("[mpeg2] MC2 %d: inter macroblocks by case, B in one pass, Cb + Cr together, uncoded straight into the frame%s\n", v,
                        v == 2 ? " (check: every such macroblock also the old way, the 384 bytes compared)" : "");
            std::fflush(stdout);
            return v;
        }();
        return m;
    }
    static int pld_mode_init() {
        static const int m = [] {
            const char* e = std::getenv("B3NATIVE_MPEG_PLD");
            const int v = e && *e ? std::clamp(std::atoi(e), 0, 1) : 0;
            if (v) {
                std::printf("[mpeg2] PLD 1: a coded inter macroblock's reference rows prefetched after its vectors, its prediction after its blocks\n");
                std::fflush(stdout);
            }
            return v;
        }();
        return m;
    }
    // a macroblock's predictions: one or two (the second averaged into the first), in the old path's order
    struct D5Refs {
        const Frame* r[2] = {nullptr, nullptr};
        int mv[2][2] = {{0, 0}, {0, 0}};
        int n = 0;
        void add(const Frame* f, int x, int y) {
            r[n] = f;
            mv[n][0] = x;
            mv[n][1] = y;
            ++n;
        }
    };
    // MC2: the predictions into dy (luma, stride dyw), dcb / dcr (stride dcw; Cb and Cr may share a buffer: dcr = dcb +
    // 8, stride 16)
    static bool mc2_pred(const D5Refs& d, int mbx, int mby, std::uint8_t* dy, int dyw, std::uint8_t* dcb, std::uint8_t* dcr, int dcw) {
        const int w = d.r[0]->w, h = d.r[0]->h, cw = w / 2, ch = h / 2;
        if (d.n == 2 && (d.r[1]->w != w || d.r[1]->h != h)) return false;
        Mc2Args L, Cc;
        int kl[2] = {4, 4}, kc[2] = {4, 4};
        for (int n = 0; n < d.n; ++n) {
            const Frame& r = *d.r[n];
            const int mvx = d.mv[n][0], mvy = d.mv[n][1];
            const int ix = mbx * 16 + (mvx >> 1), iy = mby * 16 + (mvy >> 1), hx = mvx & 1, hy = mvy & 1;
            if (ix < 0 || iy < 0 || ix + 16 + hx > w || iy + 16 + hy > h) return false;
            const int cx = mvx / 2, cy = mvy / 2;   // [7.6.3.7] (predict_mb's)
            const int jx = mbx * 8 + (cx >> 1), jy = mby * 8 + (cy >> 1), gx = cx & 1, gy = cy & 1;
            if (jx < 0 || jy < 0 || jx + 8 + gx > cw || jy + 8 + gy > ch) return false;
            kl[n] = hx | hy << 1;
            kc[n] = gx | gy << 1;
            const std::uint8_t* ys = r.y.data() + std::size_t(iy) * std::size_t(w) + std::size_t(ix);
            const std::size_t co = std::size_t(jy) * std::size_t(cw) + std::size_t(jx);
            if (n == 0) { L.s0 = ys; Cc.s0 = r.cb.data() + co; Cc.t0 = r.cr.data() + co; }
            else { L.s1 = ys; Cc.s1 = r.cb.data() + co; Cc.t1 = r.cr.data() + co; }
        }
        L.rw = w; L.d = dy; L.dw = dyw;
        Cc.rw = cw; Cc.d = dcb; Cc.e = dcr; Cc.dw = dcw;
        mc2_fn(false, kl[0], kl[1])(L);
        mc2_fn(true, kc[0], kc[1])(Cc);
        return true;
    }
    // MC2: the inter macroblock into the frame (blk / cbp: its coded blocks; null / 0: none); false, nothing written:
    // the caller's old path (mc2_pred's)
    static bool mc2_mb(Frame& f, int mbx, int mby, const D5Refs& d, std::int16_t (*blk)[64], int cbp) {
        const int cw = f.w / 2;
        std::uint8_t* const fy = f.y.data() + std::size_t(mby * 16) * std::size_t(f.w) + std::size_t(mbx * 16);
        const std::size_t co = std::size_t(mby * 8) * std::size_t(cw) + std::size_t(mbx * 8);
        std::uint8_t* const fcb = f.cb.data() + co;
        std::uint8_t* const fcr = f.cr.data() + co;
        if (!blk || !cbp) return mc2_pred(d, mbx, mby, fy, f.w, fcb, fcr, cw);   // straight into the frame
        alignas(16) std::uint8_t py[256] B3_MPEG_NOINIT;
        alignas(16) std::uint8_t pc[128] B3_MPEG_NOINIT;
        if (!mc2_pred(d, mbx, mby, py, 16, pc, pc + 8, 16)) return false;
        mc2_store(fy, f.w, fcb, fcr, cw, py, pc, blk, cbp);
        return true;
    }
    // the old path's predictions (predict_mb: the first, the second averaged in)
    void d5_old_pred(const D5Refs& d, int mbx, int mby, std::uint8_t* py, std::uint8_t* pcb, std::uint8_t* pcr) {
        predict_mb(*d.r[0], mbx, mby, d.mv[0][0], d.mv[0][1], py, pcb, pcr, false);
        if (d.n == 2) predict_mb(*d.r[1], mbx, mby, d.mv[1][0], d.mv[1][1], py, pcb, pcr, true);
    }
    // PLD: the predictions' source rows prefetched (luma, Cb, Cr)
    void d5_prefetch(const D5Refs& d, int mbx, int mby) const {
        for (int n = 0; n < d.n; ++n) {
            const Frame& r = *d.r[n];
            const int mvx = d.mv[n][0], mvy = d.mv[n][1];
            d5_prefetch_block(r.y.data(), r.w, r.h, mbx * 16, mby * 16, mvx, mvy, 16);
            const int cx = mvx / 2, cy = mvy / 2;
            d5_prefetch_block(r.cb.data(), r.w / 2, r.h / 2, mbx * 8, mby * 8, cx, cy, 8);
            d5_prefetch_block(r.cr.data(), r.w / 2, r.h / 2, mbx * 8, mby * 8, cx, cy, 8);
        }
    }
    // an inter macroblock (d5_on): MC2 when on (not with the stage timing), else the old predict + put_mb (PLD alone)
    void d5_mb(Frame& f, int mbx, int mby, const D5Refs& d, std::int16_t (*blk)[64], int cbp, std::uint8_t* py,
               std::uint8_t* pcb, std::uint8_t* pcr) {
        if (bench_stage < 2) [[unlikely]] return;   // the bench's parse / IDCT levels
        if (!mc2_mode || timing || samp_n) {
            predict(*d.r[0], mbx, mby, d.mv[0][0], d.mv[0][1], py, pcb, pcr, false);
            if (d.n == 2) predict(*d.r[1], mbx, mby, d.mv[1][0], d.mv[1][1], py, pcb, pcr, true);
            put_mb(f, mbx, mby, py, pcb, pcr, blk, cbp);
            return;
        }
        if (bench_stage < 3) [[unlikely]] {   // the bench's +MC level (the predictions only, into buffers)
            alignas(16) std::uint8_t pc[128] B3_MPEG_NOINIT;
            if (!mc2_pred(d, mbx, mby, py, 16, pc, pc + 8, 16)) d5_old_pred(d, mbx, mby, py, pcb, pcr);
            return;
        }
        if (fe5) mb_done[std::size_t(mby) * std::size_t(f.w / 16) + std::size_t(mbx)] = 1;
        if (!mc2_mb(f, mbx, mby, d, blk, cbp)) {   // across a reference's edge: the old way
            d5_old_pred(d, mbx, mby, py, pcb, pcr);
            store(f, mbx, mby, py, pcb, pcr, blk, cbp);
        }
        if (mc2_mode == 2) [[unlikely]] mc2_check(f, mbx, mby, d, blk, cbp);
    }
    // MC2=2: the macroblock the old way (predict_mb) against the frame's bytes; the old bytes kept
    [[gnu::noinline]] void mc2_check(Frame& f, int mbx, int mby, const D5Refs& d, std::int16_t (*blk)[64], int cbp) {
        alignas(16) std::uint8_t py[256], pcb[64], pcr[64], oy[256], ocb[64], ocr[64];
        d5_old_pred(d, mbx, mby, py, pcb, pcr);
        for (int k = 0; k < 4; ++k) {
            const int o = (k >> 1) * 128 + (k & 1) * 8;
            put8(oy + o, 16, py + o, 16, blk && (cbp & (32 >> k)) ? blk[k] : nullptr);
        }
        put8(ocb, 8, pcb, 8, blk && (cbp & 2) ? blk[4] : nullptr);
        put8(ocr, 8, pcr, 8, blk && (cbp & 1) ? blk[5] : nullptr);
        const int cw = f.w / 2;
        std::uint8_t* const fy = f.y.data() + std::size_t(mby * 16) * std::size_t(f.w) + std::size_t(mbx * 16);
        const std::size_t co = std::size_t(mby * 8) * std::size_t(cw) + std::size_t(mbx * 8);
        std::uint8_t* const fcb = f.cb.data() + co;
        std::uint8_t* const fcr = f.cr.data() + co;
        int first = -1;   // the first differing byte: luma 0-255, Cb 256-319, Cr 320-383
        for (int j = 0; j < 16 && first < 0; ++j)
            for (int i = 0; i < 16; ++i)
                if (fy[std::size_t(j) * std::size_t(f.w) + std::size_t(i)] != oy[j * 16 + i]) { first = j * 16 + i; break; }
        for (int j = 0; j < 8 && first < 0; ++j)
            for (int i = 0; i < 8; ++i) {
                if (fcb[std::size_t(j) * std::size_t(cw) + std::size_t(i)] != ocb[j * 8 + i]) { first = 256 + j * 8 + i; break; }
                if (fcr[std::size_t(j) * std::size_t(cw) + std::size_t(i)] != ocr[j * 8 + i]) { first = 320 + j * 8 + i; break; }
            }
        const std::uint64_t n = g_mc2_mbs.fetch_add(1, std::memory_order_relaxed) + 1;
        if (first >= 0) {
            const std::uint64_t dn = g_mc2_differ.fetch_add(1, std::memory_order_relaxed) + 1;
            if (dn <= 8) {
                std::printf("[mpeg2] MC2 check: macroblock %llu (%d,%d; %d prediction(s), vectors %d,%d / %d,%d, cbp %02X) differs at "
                            "byte %d (the old bytes kept)\n", static_cast<unsigned long long>(n), mbx, mby, d.n, d.mv[0][0], d.mv[0][1],
                            d.mv[1][0], d.mv[1][1], blk ? cbp : 0, first);
                std::fflush(stdout);
            }
            for (int j = 0; j < 16; ++j) std::memcpy(fy + std::size_t(j) * std::size_t(f.w), oy + j * 16, 16);
            for (int j = 0; j < 8; ++j) {
                std::memcpy(fcb + std::size_t(j) * std::size_t(cw), ocb + j * 8, 8);
                std::memcpy(fcr + std::size_t(j) * std::size_t(cw), ocr + j * 8, 8);
            }
        }
        if ((n & 0xFFFFu) == 0) {
            std::printf("[mpeg2] MC2 check: %llu macroblocks compared, %llu differ\n", static_cast<unsigned long long>(n),
                        static_cast<unsigned long long>(g_mc2_differ.load(std::memory_order_relaxed)));
            std::fflush(stdout);
        }
    }
    // MC2's first-use check (and mpeg2_selftest's): iters random macroblocks in two 64 x 48 frames from one or two
    // random 64 x 48 references (vectors -40..40: edges included, those skipped as mc2_mb declines them)
    static int mc2_selfcheck(unsigned seed, int iters) {
        std::uint32_t x = seed | 1u;
        auto rnd = [&x] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
        constexpr int W = 64, H = 48;
        Frame r0, r1, base, f1, f2;
        r0.alloc(W, H);
        r1.alloc(W, H);
        base.alloc(W, H);
        f1.alloc(W, H);
        f2.alloc(W, H);
        int bad = 0;
        std::int16_t blk[6][64];
        std::uint8_t py[256], pcb[64], pcr[64];
        for (int it = 0; it < iters; ++it) {
            if ((it & 63) == 0)
                for (Frame* fr : {&r0, &r1, &base}) {
                    for (auto& v : fr->y) v = std::uint8_t(rnd());
                    for (auto& v : fr->cb) v = std::uint8_t(rnd());
                    for (auto& v : fr->cr) v = std::uint8_t(rnd());
                }
            D5Refs d;
            const int mbx = int(rnd() % unsigned(W / 16)), mby = int(rnd() % unsigned(H / 16));
            const unsigned kind = rnd() % 3;   // 0 r0, 1 r1, 2 both (r0 first)
            auto vec = [&] { return int(rnd() % 81) - 40; };
            if (kind != 1) d.add(&r0, vec(), vec());
            if (kind != 0) d.add(&r1, vec(), vec());
            if (rnd() % 4 == 0) for (int n = 0; n < d.n; ++n) { d.mv[n][0] &= ~7; d.mv[n][1] &= ~7; }   // (more inside)
            const int cbp = (rnd() & 1) ? int(rnd() & 63) : 0;
            for (auto& b : blk) for (auto& v : b) v = std::int16_t(int(rnd() % 512) - 256);
            f1.y = base.y; f1.cb = base.cb; f1.cr = base.cr;
            f2.y = base.y; f2.cb = base.cb; f2.cr = base.cr;
            if (!mc2_mb(f1, mbx, mby, d, cbp ? blk : nullptr, cbp)) continue;   // (across an edge: the old path's)
            for (int n = 0; n < d.n; ++n) {
                const Frame& r = *d.r[n];
                const int mvx = d.mv[n][0], mvy = d.mv[n][1], cx = mvx / 2, cy = mvy / 2;
                predict_block_ref(r.y.data(), W, H, mbx * 16, mby * 16, mvx, mvy, 16, 16, py, 16, n == 1);
                predict_block_ref(r.cb.data(), W / 2, H / 2, mbx * 8, mby * 8, cx, cy, 8, 8, pcb, 8, n == 1);
                predict_block_ref(r.cr.data(), W / 2, H / 2, mbx * 8, mby * 8, cx, cy, 8, 8, pcr, 8, n == 1);
            }
            store_ref(f2, mbx, mby, py, pcb, pcr, cbp ? blk : nullptr, cbp);
            if (f1.y != f2.y || f1.cb != f2.cb || f1.cr != f2.cr) ++bad;
        }
        return bad;
    }

    // ---- blocks ----
    bool block(Bits& b, int k, bool intra, int qs, int* dc_pred, std::int16_t* blk) {
        std::memset(blk, 0, 64 * sizeof(std::int16_t));
        const std::uint8_t* scan = alt ? kAlternate : kZigzag;
        const std::uint8_t* w = intra ? wi : wn;
        int sum = 0, pos = 0;
        if (intra) {
            const bool luma = k < 4;
            const auto& e = (luma ? tables().dc_luma : tables().dc_chroma).at(b.peek16());
            if (!e.len) return fail("mpeg2: bad dc size");
            b.skip(e.len);
            const int size = e.value;
            int diff = 0;
            if (size) {
                diff = int(b.get(unsigned(size)));
                if (!(diff >> (size - 1))) diff = diff - (1 << size) + 1;
            }
            int& pred = dc_pred[luma ? 0 : k - 3];
            pred += diff;
            const int f = pred * (8 >> dc_prec);
            blk[0] = std::int16_t(f);
            sum = f;
            pos = 1;
        }
        const Vlc2& t = (intra && ivf) ? tables().dct_one : tables().dct_zero;
        bool first = !intra;
        for (;;) {
            int run, level;
            const std::uint32_t nx = b.peek16();
            if (first && (nx & 0x8000u)) {   // non-intra first coefficient: "1s" = (0, +-1) [B-14 note]
                b.skip(1);
                run = 0; level = b.get(1) ? -1 : 1;
            } else {
                const auto& e = t.at(nx);
                if (!e.len) return fail("mpeg2: bad dct code");
                b.skip(e.len);
                if (e.value == -1) break;   // end of block
                if (e.value == -2) {        // escape: 6-bit run, 12-bit signed level [7.2.2.3]
                    run = int(b.get(6));
                    level = int(b.get(12));
                    if (level >= 2048) level -= 4096;
                    if (level == 0 || level == -2048) return fail("mpeg2: forbidden escape level");
                } else {
                    run = e.value;
                    level = b.get(1) ? -e.value2 : e.value2;
                }
            }
            first = false;
            pos += run;
            if (pos > 63) return fail("mpeg2: coefficient past 63");
            const int n = scan[pos];
            const int sgn = level < 0 ? -1 : 1;
            int f = intra ? (2 * level * int(w[n]) * qs) / 32 : ((2 * level + sgn) * int(w[n]) * qs) / 32;
            f = std::clamp(f, -2048, 2047);
            blk[n] = std::int16_t(f);
            sum += f;
            ++pos;
        }
        if ((sum & 1) == 0) blk[63] = std::int16_t(blk[63] ^ 1);   // mismatch control [7.4.4]
        run_idct(blk, false);
        return true;
    }
    // block() with the coefficients read from one 32-bit window each (the code, its sign bit or the escape's 6 + 12
    // bits are in it: codes are at most 16 bits) and DC-only blocks noted for idct_dc63; the same values as block()
    bool block_fast(Bits& b, int k, bool intra, int qs, int* dc_pred, std::int16_t* blk) {
        std::memset(blk, 0, 64 * sizeof(std::int16_t));
        const std::uint8_t* scan = alt ? kAlternate : kZigzag;
        const std::uint8_t* w = intra ? wi : wn;
        int sum = 0, pos = 0;
        bool dc_only = true;   // no coefficient but blk[0] (and blk[63]) set
        if (intra) {
            const bool luma = k < 4;
            const auto& e = (luma ? T.dc_luma : T.dc_chroma).at(b.peek32() >> 16);
            if (!e.len) return fail("mpeg2: bad dc size");
            b.skip(e.len);
            const int size = e.value;
            int diff = 0;
            if (size) {
                diff = int(b.get(unsigned(size)));
                if (!(diff >> (size - 1))) diff = diff - (1 << size) + 1;
            }
            int& pred = dc_pred[luma ? 0 : k - 3];
            pred += diff;
            const int f = pred * (8 >> dc_prec);
            blk[0] = std::int16_t(f);
            sum = f;
            pos = 1;
        }
        const Vlc2& t = (intra && ivf) ? T.dct_one : T.dct_zero;
        bool first = !intra;
        for (;;) {
            int run, level;
            const std::uint32_t x = b.peek32();
            if (first && (x & 0x80000000u)) {   // non-intra first coefficient: "1s" = (0, +-1) [B-14 note]
                b.skip(2);
                run = 0;
                level = (x & 0x40000000u) ? -1 : 1;
            } else {
                const auto& e = t.at(x >> 16);
                if (!e.len) return fail("mpeg2: bad dct code");
                if (e.value == -1) { b.skip(e.len); break; }   // end of block
                if (e.value == -2) {        // escape: 6-bit run, 12-bit signed level [7.2.2.3]
                    if (e.len + 18u <= 32u) {
                        const std::uint32_t r = x << e.len;
                        run = int(r >> 26);
                        level = int((r >> 14) & 0xFFFu);
                        b.skip(e.len + 18u);
                    } else {
                        b.skip(e.len);
                        run = int(b.get(6));
                        level = int(b.get(12));
                    }
                    if (level >= 2048) level -= 4096;
                    if (level == 0 || level == -2048) return fail("mpeg2: forbidden escape level");
                } else {
                    run = e.value;
                    level = ((x << e.len) & 0x80000000u) ? -e.value2 : e.value2;
                    b.skip(e.len + 1u);
                }
            }
            first = false;
            pos += run;
            if (pos > 63) return fail("mpeg2: coefficient past 63");
            const int n = scan[pos];
            const int sgn = level < 0 ? -1 : 1;
            int f = intra ? (2 * level * int(w[n]) * qs) / 32 : ((2 * level + sgn) * int(w[n]) * qs) / 32;
            f = std::clamp(f, -2048, 2047);
            blk[n] = std::int16_t(f);
            if (n != 0 && n != 63) dc_only = false;
            sum += f;
            ++pos;
        }
        if ((sum & 1) == 0) blk[63] = std::int16_t(blk[63] ^ 1);   // mismatch control [7.4.4]
        run_idct(blk, dc_only);
        return true;
    }
    // block_fast's coefficients into cz (zero before), with the row masks for idct_sparse and the DC-only flag; the
    // short DCT codes from one DctFast entry, the dequantisation from qtab's entry of the scan position
    template <bool Intra, bool Pad>
    bool parse_fe6(Bits& bits, int k, int qs, int* dc_pred, unsigned& rows_out, unsigned& ac_out, bool& dc_only_out, std::int16_t* const c) {
        Bits b = bits;   // (a local copy: its position stays in a register; the stores into cz may alias the caller's)
        int sum = 0, pos = 0;
        std::uint32_t acc = 0;   // the QP::w masks OR-ed
        if constexpr (Intra) {
            const bool luma = k < 4;
            const auto& e = (luma ? T.dc_luma : T.dc_chroma).at(b.peek32() >> 16);
            if (!e.len) return fail("mpeg2: bad dc size");
            b.skip(e.len);
            const int size = e.value;
            int diff = 0;
            if (size) {
                diff = int(b.get(unsigned(size)));
                if (!(diff >> (size - 1))) diff = diff - (1 << size) + 1;
            }
            int& pred = dc_pred[luma ? 0 : k - 3];
            pred += diff;
            const int f = pred * (8 >> dc_prec);
            c[0] = std::int16_t(f);
            sum = f;
            pos = 1;
            acc = 0x100u;   // (row 0)
        }
        const QP* const q = qtab(Intra, qs);
        const DctFast& tf = (Intra && ivf) ? T.fast_one : T.fast_zero;
        const Vlc2& t = (Intra && ivf) ? T.dct_one : T.dct_zero;
        bool first = !Intra;
        for (;;) {
            int run, l2;   // l2: 2 level (intra) or 2 level + sign (non-intra)
            const std::uint32_t x = Pad ? b.peek32u() : b.peek32();   // (a padded picture: no end check)
            if (!Intra && first && (x & 0x80000000u)) {   // non-intra first coefficient: "1s" = (0, +-1) [B-14 note]
                b.skip(2);
                run = 0;
                l2 = (x & 0x40000000u) ? -3 : 3;
            } else if (const DctFast::E& fe = tf.e[x >> 22]; fe.len) {
                b.skip(fe.len);
                if (fe.run < 0) break;   // end of block
                run = fe.run;
                l2 = Intra ? fe.li : fe.ln;
            } else {   // block_fast's way
                int level;
                const auto& e = t.at(x >> 16);
                if (!e.len) return fail("mpeg2: bad dct code");
                if (e.value == -1) { b.skip(e.len); break; }   // end of block
                if (e.value == -2) {        // escape: 6-bit run, 12-bit signed level [7.2.2.3]
                    if (e.len + 18u <= 32u) {
                        const std::uint32_t r = x << e.len;
                        run = int(r >> 26);
                        level = int((r >> 14) & 0xFFFu);
                        b.skip(e.len + 18u);
                    } else {
                        b.skip(e.len);
                        run = int(b.get(6));
                        level = int(b.get(12));
                    }
                    if (level >= 2048) level -= 4096;
                    if (level == 0 || level == -2048) return fail("mpeg2: forbidden escape level");
                } else {
                    run = e.value;
                    level = ((x << e.len) & 0x80000000u) ? -e.value2 : e.value2;
                    b.skip(e.len + 1u);
                }
                l2 = Intra ? 2 * level : 2 * level + (level < 0 ? -1 : 1);
            }
            first = false;
            pos += run;
            if (pos > 63) return fail("mpeg2: coefficient past 63");
            const QP p = q[pos];
            // (2 level w qs) / 32, ((2 level + sign) w qs) / 32 [7.4.2.3], saturated to -2048..2047 [7.4.3]
            const int f = sat12((l2 * p.m) / 32);
            c[p.w & 0xFFu] = std::int16_t(f);
            acc |= p.w;
            sum += f;
            ++pos;
        }
        if ((sum & 1) == 0) { c[63] = std::int16_t(c[63] ^ 1); acc |= 0x808000u; }   // mismatch control [7.4.4]
        rows_out = (acc >> 8) & 0xFFu;
        ac_out = (acc >> 16) & 0xFFu;
        dc_only_out = (acc >> 24) == 0;
        bits.pos = b.pos;
        return true;
    }
    static int sat12(int v) {
#if defined(__ARM_FEATURE_SAT) && defined(__arm__)
        return __ssat(v, 12);   // SSAT #12: -2048..2047
#else
        return std::clamp(v, -2048, 2047);
#endif
    }
    bool parse_any(Bits& b, int k, bool intra, int qs, int* dc_pred, unsigned& rows, unsigned& ac, bool& dc_only, std::int16_t* c) {
        if (padded) return intra ? parse_fe6<true, true>(b, k, qs, dc_pred, rows, ac, dc_only, c) : parse_fe6<false, true>(b, k, qs, dc_pred, rows, ac, dc_only, c);
        return intra ? parse_fe6<true, false>(b, k, qs, dc_pred, rows, ac, dc_only, c) : parse_fe6<false, false>(b, k, qs, dc_pred, rows, ac, dc_only, c);
    }
    // parse_fe6's coefficients, masks and dc predictors from the bit cache rd (a padded picture; q: qtab(Intra, qs));
    // the cache written back at the end (not on a failure: the picture fails)
    template <bool Intra>
    bool parse_v3(R3& rd, int k, const QP* const q, int* dc_pred, unsigned& rows_out, unsigned& ac_out, bool& dc_only_out,
                  std::int16_t* const c) {
#define B3V3_NEED() do { if (bits > 0) { buf |= R3::be16(ptr) << bits; ptr += 2; bits -= 16; } } while (0)
#define B3V3_SKIP(k_) do { const unsigned s_ = (k_); buf <<= s_; bits += int(s_); } while (0)
        const V3Tables& V = *v3;
        std::uint32_t buf = rd.buf;
        int bits = rd.bits;
        const std::uint8_t* ptr = rd.ptr;
        int sum = 0, pos = 0;
        std::uint32_t acc = 0;   // the QP::w masks OR-ed
        if constexpr (Intra) {
            const bool luma = k < 4;
            B3V3_NEED();
            const std::uint32_t e = (luma ? V.dc_luma : V.dc_chroma)[buf >> 22];
            if (!(e & 31u)) return fail("mpeg2: bad dc size");
            B3V3_SKIP(e & 31u);
            const int size = int(e >> 5);
            int diff = 0;
            if (size) {
                B3V3_NEED();
                diff = int(buf >> (32 - size));
                B3V3_SKIP(unsigned(size));
                if (!(diff >> (size - 1))) diff = diff - (1 << size) + 1;
            }
            int& pred = dc_pred[luma ? 0 : k - 3];
            pred += diff;
            const int f = pred * (8 >> dc_prec);
            c[0] = std::int16_t(f);
            sum = f;
            pos = 1;
            acc = 0x100u;   // (row 0)
        }
        const std::uint32_t* const tf = Intra ? (ivf ? V.one_i : V.zero_i) : V.zero_n;
        const V3Tables::Long& tl = (Intra && ivf) ? V.lone : V.lzero;
        if constexpr (!Intra) {   // the first coefficient: "1s" = (0, +-1) [B-14 note], out of the loop
            B3V3_NEED();
            if (std::int32_t(buf) < 0) {
                const int l2 = (buf & 0x40000000u) ? -3 : 3;
                B3V3_SKIP(2u);
                const QP p = q[0];
                const int f = sat12((l2 * p.m) / 32);
                c[p.w & 0xFFu] = std::int16_t(f);
                acc |= p.w;
                sum += f;
                pos = 1;
            }
        }
        for (;;) {
            int run, l2;   // l2: 2 level (intra) or 2 level + sign (non-intra)
            B3V3_NEED();
            const std::uint32_t e = tf[buf >> 22];
            if (e & 31u) [[likely]] {
                B3V3_SKIP(e & 31u);
                const unsigned r1 = (e >> 5) & 63u;
                if (r1 == 0) break;   // end of block
                run = int(r1) - 1;
                l2 = std::int32_t(e) >> 16;
            } else {   // the long codes (CLZ sub-tables; more than 11 leading zeros: the two-level table), escape, bad
                const unsigned z = unsigned(__builtin_clz(buf | 1u));
                V3Tables::L le;
                if (z <= V3Tables::kLongZ) le = tl.at(buf, z);
                else {
                    const auto& v = ((Intra && ivf) ? T.dct_one : T.dct_zero).at(buf >> 16);
                    le = V3Tables::L{v.len, std::int8_t(v.value), v.value2};
                }
                if (!le.len) return fail("mpeg2: bad dct code");
                B3V3_SKIP(le.len);
                if (le.run == -1) break;   // end of block
                int level;
                if (le.run == -2) {   // escape: 6-bit run, 12-bit signed level [7.2.2.3]
                    B3V3_NEED();
                    run = int(buf >> 26);
                    B3V3_SKIP(6u);
                    B3V3_NEED();
                    level = int(buf >> 20);
                    B3V3_SKIP(12u);
                    if (level >= 2048) level -= 4096;
                    if (level == 0 || level == -2048) return fail("mpeg2: forbidden escape level");
                } else {
                    run = le.run;
                    B3V3_NEED();
                    level = (buf & 0x80000000u) ? -int(le.level) : int(le.level);
                    B3V3_SKIP(1u);
                }
                l2 = Intra ? 2 * level : 2 * level + (level < 0 ? -1 : 1);
            }
            pos += run;
            if (pos > 63) return fail("mpeg2: coefficient past 63");
            const QP p = q[pos];
            // (2 level w qs) / 32, ((2 level + sign) w qs) / 32 [7.4.2.3], saturated to -2048..2047 [7.4.3]
            const int f = sat12((l2 * p.m) / 32);
            c[p.w & 0xFFu] = std::int16_t(f);
            acc |= p.w;
            sum += f;
            ++pos;
        }
#undef B3V3_NEED
#undef B3V3_SKIP
        if ((sum & 1) == 0) { c[63] = std::int16_t(c[63] ^ 1); acc |= 0x808000u; }   // mismatch control [7.4.4]
        rows_out = (acc >> 8) & 0xFFu;
        ac_out = (acc >> 16) & 0xFFu;
        dc_only_out = (acc >> 24) == 0;
        rd.buf = buf;
        rd.bits = bits;
        rd.ptr = ptr;
        return true;
    }
    // VLC3=2: parse_fe6 from the same position first (into a zeroed block, on copies of the predictors), then parse_v3;
    // a difference (or parse_v3 failing alone) keeps parse_fe6's coefficients, masks, predictors and end position
    [[gnu::noinline]] bool parse3_check(R3& r, int k, bool intra, int qs, const QP* q, int* dc_pred, unsigned& rows,
                                        unsigned& ac, bool& dc_only, std::int16_t* c) {
        alignas(16) std::int16_t ref[64] = {};
        int dpo[3] = {dc_pred[0], dc_pred[1], dc_pred[2]};
        const std::size_t p0 = r.pos();
        Bits bo{r.base, r.n, p0};
        unsigned ro = 0, ao = 0;
        bool dco = false;
        if (!parse_any(bo, k, intra, qs, dpo, ro, ao, dco, ref)) return false;
        const bool ok = intra ? parse_v3<true>(r, k, q, dc_pred, rows, ac, dc_only, c) : parse_v3<false>(r, k, q, dc_pred, rows, ac, dc_only, c);
        if (!ok) err->clear();   // (no error before this block: the decode stops at the first)
        g_v3_blocks.fetch_add(1, std::memory_order_relaxed);
        const bool same = ok && std::memcmp(c, ref, sizeof ref) == 0 && rows == ro && ac == ao && dc_only == dco &&
                          r.pos() == bo.pos && dc_pred[0] == dpo[0] && dc_pred[1] == dpo[1] && dc_pred[2] == dpo[2];
        if (!same) {
            g_v3_bdiff.fetch_add(1, std::memory_order_relaxed);
            v3_differ_line(ok ? "a block" : "a block (VLC3's parse failed)", p0, ok ? (long long)r.pos() : -1, (long long)bo.pos);
            std::memcpy(c, ref, sizeof ref);
            rows = ro;
            ac = ao;
            dc_only = dco;
            dc_pred[0] = dpo[0]; dc_pred[1] = dpo[1]; dc_pred[2] = dpo[2];
            r.load(r.base, r.n, bo.pos);
        }
        return true;
    }
    template <bool Chk>
    bool parse3(R3& r, int k, bool intra, int qs, const QP* q, int* dc_pred, unsigned& rows, unsigned& ac, bool& dc_only, std::int16_t* c) {
        if constexpr (Chk) return parse3_check(r, k, intra, qs, q, dc_pred, rows, ac, dc_only, c);
        else return intra ? parse_v3<true>(r, k, q, dc_pred, rows, ac, dc_only, c) : parse_v3<false>(r, k, q, dc_pred, rows, ac, dc_only, c);
    }
    // VLC3's header reads from the cache (Chk: against Bits::peek / the two-level table at the same position)
    struct H3 { unsigned len, val; };
    template <bool Chk> std::uint32_t p3(R3& r, unsigned k) {   // the next k bits (1..16), not consumed
        r.need();
        std::uint32_t v = r.show(k);
        if constexpr (Chk) {
            g_v3_hdr.fetch_add(1, std::memory_order_relaxed);
            const std::size_t at = r.pos();
            const Bits rb{r.base, r.n, at};
            const std::uint32_t w = rb.peek(k);
            if (w != v) {
                g_v3_hdiff.fetch_add(1, std::memory_order_relaxed);
                v3_differ_line("a header read", at, v, w);
                r.load(r.base, r.n, at);
                v = w;
            }
        }
        return v;
    }
    template <bool Chk> std::uint32_t g3(R3& r, unsigned k) {   // the next k bits (1..16)
        const std::uint32_t v = p3<Chk>(r, k);
        r.skip(k);
        return v;
    }
    template <bool Chk> H3 l3(R3& r, const std::uint16_t* tab, unsigned w, const Vlc2& ref) {   // a code (not consumed)
        r.need();
        const std::uint32_t e = tab[r.show(w)];
        H3 h{e & 31u, e >> 5};
        if constexpr (Chk) {
            g_v3_hdr.fetch_add(1, std::memory_order_relaxed);
            const std::size_t at = r.pos();
            const Bits rb{r.base, r.n, at};
            const auto& x = ref.at(rb.peek32() >> 16);
            if (x.len != h.len || (x.len && unsigned(x.value) != h.val)) {
                g_v3_hdiff.fetch_add(1, std::memory_order_relaxed);
                v3_differ_line("a header code", at, h.len, x.len);
                h = H3{x.len, x.len ? unsigned(x.value) : 0u};
            }
        }
        return h;
    }
    template <bool Chk> bool zero23(R3& r) {   // the end of a slice: the next 23 bits zero (Bits::peek(23) == 0)
        r.need();
        bool z;
        if ((r.buf >> 16) != 0) z = false;
        else if (r.bits <= -7) z = (r.buf >> 9) == 0;   // (23 bits or more in the cache)
        else z = Bits{r.base, r.n, r.pos()}.peek(23) == 0;
        if constexpr (Chk) {
            g_v3_hdr.fetch_add(1, std::memory_order_relaxed);
            const bool w = Bits{r.base, r.n, r.pos()}.peek(23) == 0;
            if (w != z) {
                g_v3_hdiff.fetch_add(1, std::memory_order_relaxed);
                v3_differ_line("the end-of-slice test", r.pos(), z, w);
                z = w;
            }
        }
        return z;
    }
    template <bool Chk> int motion_delta3(R3& r, int fcode) {   // motion_delta's
        if (fcode < 1 || fcode > 9) { fail("mpeg2: motion vector with f_code " + std::to_string(fcode)); return 0; }
        int code;
        if (p3<Chk>(r, 1)) { r.skip(1); code = 0; }
        else {
            const H3 e = l3<Chk>(r, v3->motion, 11, T.motion);
            if (!e.len) { fail("mpeg2: bad motion code"); return 0; }
            r.skip(e.len);
            code = g3<Chk>(r, 1) ? -int(e.val) : int(e.val);
        }
        const int rr = fcode - 1;
        if (rr == 0 || code == 0) return code;
        const int residual = int(g3<Chk>(r, unsigned(rr)));
        const int mag = ((std::abs(code) - 1) << rr) + residual + 1;
        return code < 0 ? -mag : mag;
    }
    // the slices' start codes (sc_fast; VLC3=2: against the byte loop)
    std::size_t sc_find(const std::uint8_t* p, std::size_t byte, std::size_t n) {
        const std::size_t k = sc_fast(p, byte, n);
        if (v3_mode == 2) [[unlikely]] {
            g_v3_sc.fetch_add(1, std::memory_order_relaxed);
            const std::size_t w = sc_slow(p, byte, n);
            const bool fk = k + 3 < n, fw = w + 3 < n;
            if (fk != fw || (fk && k != w)) {
                g_v3_scdiff.fetch_add(1, std::memory_order_relaxed);
                v3_differ_line("a start-code scan", byte * 8, fk ? (long long)k : -1, fw ? (long long)w : -1);
                return w;
            }
        }
        return k;
    }
    // a coded block's coefficients into the ring slot j (its IDCT on the reconstruction thread); the coefficients'
    // sampled time here (the IDCT's there)
    bool coded_block_split(Bits& b, int k, bool intra, int qs, int* dc_pred, SplitJob& j) {
        const bool s = tick(samp_blk);
        Clock::time_point t0;
        if (s) t0 = Clock::now();
        unsigned rows = 0, ac = 0;
        bool dc_only = false;
        if (!parse_any(b, k, intra, qs, dc_pred, rows, ac, dc_only, j.coef[k])) return false;
        if (s) { t_coef += scaled(t0, Clock::now()); t_reads += 2; }
        j.rows[k] = std::uint8_t(rows);
        j.ac[k] = std::uint8_t(ac);
        if (dc_only) j.dc = std::uint8_t(j.dc | (1u << k));
        return true;
    }
    // coded_block_split / coded_block's FE-6 path with the block parsed from the bit cache
    template <bool Chk>
    bool coded_block_split3(R3& r, int k, bool intra, int qs, const QP* q, int* dc_pred, SplitJob& j) {
        const bool s = tick(samp_blk);
        Clock::time_point t0;
        if (s) t0 = Clock::now();
        unsigned rows = 0, ac = 0;
        bool dc_only = false;
        if (!parse3<Chk>(r, k, intra, qs, q, dc_pred, rows, ac, dc_only, j.coef[k])) return false;
        if (s) { t_coef += scaled(t0, Clock::now()); t_reads += 2; }
        j.rows[k] = std::uint8_t(rows);
        j.ac[k] = std::uint8_t(ac);
        if (dc_only) j.dc = std::uint8_t(j.dc | (1u << k));
        return true;
    }
    template <bool Chk>
    bool coded_block3(R3& r, int k, bool intra, int qs, const QP* q, int* dc_pred, std::int16_t* blk) {
        const bool s = tick(samp_blk);
        Clock::time_point t0, t1;
        if (s || timing) t0 = Clock::now();
        if (timing) t_reads += 3;
        unsigned rows = 0, ac = 0;
        bool dc_only = false;
        const bool ok = parse3<Chk>(r, k, intra, qs, q, dc_pred, rows, ac, dc_only, cz);
        if (!ok) { std::memset(cz, 0, sizeof cz); return false; }
        if (bench_stage < 1) [[unlikely]] {   // the bench's parse level: cz zero again, as idct_fe6 leaves it
            for (int rr = 0; rr < 8; ++rr)
                if ((rows >> rr) & 1u) std::memset(cz + 8 * rr, 0, 8 * sizeof(std::int16_t));
            cz[0] = cz[63] = 0;
            return true;
        }
        if (s || timing) t1 = Clock::now();
        idct_fe6(rows, ac, dc_only, blk);
        if (s || timing) {
            const Clock::time_point t2 = Clock::now();
            if (s) { t_coef += scaled(t0, t1); t_idct += scaled(t1, t2); t_reads += 3; }
            else { t_coef += std::chrono::duration<double, std::milli>(t1 - t0).count(); t_idct += std::chrono::duration<double, std::milli>(t2 - t1).count(); }
        }
        return true;
    }
    // a macroblock's job (the slot's coefficients are zero: the reconstruction thread's IDCT left them so)
    SplitJob& mb_job(Frame& f, int mbx, int mby) {
        SplitJob& j = sp->next();
        j.kind = 0;
        j.np = 0;
        j.cbp = 0;
        j.dc = 0;
        j.mbx = std::int16_t(mbx);
        j.mby = std::int16_t(mby);
        j.frame = &f;
        return j;
    }
    void mb_pred(SplitJob& j, const Frame* ref, int mvx, int mvy) {
        j.ref[j.np] = ref;
        j.mv[j.np][0] = mvx;
        j.mv[j.np][1] = mvy;
        ++j.np;
    }
    void mb_push(Frame& f, SplitJob& j) {
        if (fe5) mb_done[std::size_t(j.mby) * std::size_t(f.w / 16) + std::size_t(j.mbx)] = 1;
        sp->push();
    }
    bool mb_fail(SplitJob& j) {   // a block failed: the slot's coefficients zero again (it is not pushed)
        std::memset(j.coef, 0, sizeof j.coef);
        return false;
    }
    // one job on the reconstruction thread (what predict / coded_block / put_mb do in the picture's order here)
    void recon(SplitJob& j, Mpeg2Decoder::Split& s);
    bool coded_block(Bits& b, int k, bool intra, int qs, int* dc_pred, std::int16_t* blk) {
        if (fe6) {
            const bool s = tick(samp_blk);
            Clock::time_point t0, t1;
            if (s || timing) t0 = Clock::now();
            if (timing) t_reads += 3;
            unsigned rows = 0, ac = 0;
            bool dc_only = false;
            const bool ok = parse_any(b, k, intra, qs, dc_pred, rows, ac, dc_only, cz);
            if (!ok) { std::memset(cz, 0, sizeof cz); return false; }
            if (bench_stage < 1) [[unlikely]] {   // the bench's parse level: cz zero again, as idct_fe6 leaves it
                for (int r = 0; r < 8; ++r)
                    if ((rows >> r) & 1u) std::memset(cz + 8 * r, 0, 8 * sizeof(std::int16_t));
                cz[0] = cz[63] = 0;
                return true;
            }
            if (s || timing) t1 = Clock::now();
            idct_fe6(rows, ac, dc_only, blk);
            if (s || timing) {
                const Clock::time_point t2 = Clock::now();
                if (s) { t_coef += scaled(t0, t1); t_idct += scaled(t1, t2); t_reads += 3; }
                else { t_coef += std::chrono::duration<double, std::milli>(t1 - t0).count(); t_idct += std::chrono::duration<double, std::milli>(t2 - t1).count(); }
            }
            return true;
        }
        if (tick(samp_blk)) {   // FE-6 sampled stages on FE-5's / the original block (run_idct: t1, t2)
            const Clock::time_point t0 = Clock::now();
            samp_now = true;
            const bool ok = fe5 ? block_fast(b, k, intra, qs, dc_pred, blk) : block(b, k, intra, qs, dc_pred, blk);
            samp_now = false;
            if (ok) { t_coef += scaled(t0, samp_t1); t_idct += scaled(samp_t1, samp_t2); t_reads += 3; }
            return ok;
        }
        if (!timing) return fe5 ? block_fast(b, k, intra, qs, dc_pred, blk) : block(b, k, intra, qs, dc_pred, blk);
        const Clock::time_point t0 = Clock::now();
        const double i0 = t_idct;
        t_reads += 2;
        const bool ok = fe5 ? block_fast(b, k, intra, qs, dc_pred, blk) : block(b, k, intra, qs, dc_pred, blk);
        t_coef += ms_since(t0) - (t_idct - i0);
        return ok;
    }

    // ---- one picture ----
    bool picture(Bits& b, std::shared_ptr<Frame>& f) {
        f = new_frame(mbw * 16, mbh * 16);
        f->dw = hsize; f->dh = vsize;
        bool ok;
        if (v3 && padded) {   // B3NATIVE_MPEG_VLC3
            ok = v3_mode == 2 ? picture_mbs3<true>(b, f) : picture_mbs3<false>(b, f);
            if (v3_mode == 2) v3_check_summary();
        } else {
            ok = picture_mbs(b, f);
        }
        if (sp) sp->drain();   // every macroblock pushed reconstructed (after a failure too: the frame is ours again)
        if (ok && fe5 && bench_stage >= 3) fill_undone(*f);   // (the bench's lower levels store nothing)
        return ok;
    }
    bool picture_mbs(Bits& b, std::shared_ptr<Frame>& f) {
        f->type = pct; f->tref = tref; f->index = index++;
        int pmv[2][2] = {{0, 0}, {0, 0}};
        int last_type = 0, last_mv[2][2] = {{0, 0}, {0, 0}};   // a skipped B macroblock repeats the previous one
        std::int16_t blk[6][64];
        std::uint8_t py[256], pcb[64], pcr[64];
        // slices: the caller positioned b at the first slice start code's payload; walk the start codes
        for (;;) {
            // find the next start code
            b.align();
            std::size_t byte = b.pos >> 3;
            while (byte + 3 < b.n && !(b.p[byte] == 0 && b.p[byte + 1] == 0 && b.p[byte + 2] == 1)) ++byte;
            if (byte + 3 >= b.n) break;
            const int code = b.p[byte + 3];
            if (code < 0x01 || code > 0xAF) break;   // not a slice: the picture ends
            b.pos = (byte + 4) * 8;
            const int mby = code - 1;
            if (mby >= mbh) return fail("mpeg2: slice row past the picture");
            const int qcode = int(b.get(5));
            int qs = qst ? kNonLinear[qcode] : qcode * 2;
            if (b.get(1)) {   // extra slice information
                b.skip(8);
                while (b.get(1)) b.skip(8);
            }
            int dc_pred[3];
            const int dc_reset = 1 << (7 + dc_prec);
            dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_reset;
            std::memset(pmv, 0, sizeof pmv);
            int mbaddr = mby * mbw - 1;
            bool first_mb = true;
            for (;;) {
                // end of slice: 23 zero bits (the next start code)
                if (b.peek(23) == 0 || b.past_end()) break;
                int inc = 0;
                for (;;) {
                    const auto& e = T.mbai.at(nx16(b));
                    if (!e.len) { if (b.peek(11) == 0x00F) { b.skip(11); continue; } return fail("mpeg2: bad macroblock address increment"); }
                    b.skip(e.len);
                    if (e.value == 0x23) {   // macroblock_escape
                        inc += 33;
                        if (inc > mbw * mbh) return fail("mpeg2: macroblock past the picture");
                        continue;
                    }
                    inc += e.value;
                    break;
                }
                // the new address (and every skipped one before it) must be in the picture before anything is stored
                if (mbaddr + inc >= mbw * mbh) return fail("mpeg2: macroblock past the picture");
                // skipped macroblocks between the previous one and this one (not before a slice's first)
                if (!first_mb && inc > 1) {
                    for (int s = 1; s < inc; ++s) {
                        const int a = mbaddr + s, sx = a % mbw, sy = a / mbw;
                        if (sp) {   // the same predictions as a job
                            if (pct == 2) {
                                if (!bwd) return fail("mpeg2: P picture without a reference");
                                SplitJob& j = mb_job(*f, sx, sy);
                                mb_pred(j, bwd.get(), 0, 0);
                                mb_push(*f, j);
                                std::memset(pmv, 0, sizeof pmv);
                            } else if (pct == 3) {
                                if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                                if (!(last_type & 12)) return fail("mpeg2: skipped B macroblock after an intra one");
                                SplitJob& j = mb_job(*f, sx, sy);
                                if (last_type & 8) mb_pred(j, fwd.get(), last_mv[0][0], last_mv[0][1]);
                                if (last_type & 4) mb_pred(j, bwd.get(), last_mv[1][0], last_mv[1][1]);
                                mb_push(*f, j);
                            } else return fail("mpeg2: skipped macroblock in an I picture");
                            dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_reset;
                            continue;
                        }
                        if (mc2_mode) {   // B3NATIVE_MPEG_MC2: the same predictions through d5_mb
                            D5Refs d;
                            if (pct == 2) {
                                if (!bwd) return fail("mpeg2: P picture without a reference");
                                d.add(bwd.get(), 0, 0);
                                std::memset(pmv, 0, sizeof pmv);
                            } else if (pct == 3) {
                                if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                                if (last_type & 8) d.add(fwd.get(), last_mv[0][0], last_mv[0][1]);
                                if (last_type & 4) d.add(bwd.get(), last_mv[1][0], last_mv[1][1]);
                                if (!d.n) return fail("mpeg2: skipped B macroblock after an intra one");
                            } else return fail("mpeg2: skipped macroblock in an I picture");
                            d5_mb(*f, sx, sy, d, nullptr, 0, py, pcb, pcr);
                            dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_reset;
                            continue;
                        }
                        if (pct == 2) {   // P: copied from the newest reference, vector 0; predictors reset [7.6.6]
                            if (!bwd) return fail("mpeg2: P picture without a reference");
                            predict(*bwd, sx, sy, 0, 0, py, pcb, pcr, false);
                            std::memset(pmv, 0, sizeof pmv);
                        } else if (pct == 3) {   // B: the previous macroblock's prediction, its vectors
                            if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                            bool have = false;
                            if (last_type & 8) { predict(*fwd, sx, sy, last_mv[0][0], last_mv[0][1], py, pcb, pcr, false); have = true; }
                            if (last_type & 4) { predict(*bwd, sx, sy, last_mv[1][0], last_mv[1][1], py, pcb, pcr, have); have = true; }
                            if (!have) return fail("mpeg2: skipped B macroblock after an intra one");
                        } else return fail("mpeg2: skipped macroblock in an I picture");
                        put_mb(*f, sx, sy, py, pcb, pcr, nullptr, 0);
                        dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_reset;
                    }
                }
                mbaddr += inc;
                first_mb = false;
                if (mbaddr >= mbw * mbh) return fail("mpeg2: macroblock past the picture");
                const int mbx = mbaddr % mbw, mbyy = mbaddr / mbw;
                const Vlc2& mt = pct == 1 ? T.mbt_i : pct == 2 ? T.mbt_p : T.mbt_b;
                const auto& e = mt.at(nx16(b));
                if (!e.len) return fail("mpeg2: bad macroblock type");
                b.skip(e.len);
                const int type = e.value;
                const bool intra = type & 1, pattern = type & 2, bwdmv = type & 4, fwdmv = type & 8, quant = type & 0x10;
                if (quant) { const int q = int(b.get(5)); qs = qst ? kNonLinear[q] : q * 2; }
                int mv[2][2] = {{0, 0}, {0, 0}};
                for (int s = 0; s < 2; ++s) {   // 0 forward, 1 backward
                    if (!(s == 0 ? fwdmv : bwdmv)) continue;
                    for (int t = 0; t < 2; ++t) {
                        const int fc = f_code[s][t];
                        const int d = motion_delta(b, fc);
                        if (failed()) return false;
                        const int v = wrap(pmv[s][t] + d, fc);
                        pmv[s][t] = v;
                        mv[s][t] = v;
                    }
                }
                if (intra && sp) {   // the coefficients into a job
                    std::memset(pmv, 0, sizeof pmv);
                    SplitJob& j = mb_job(*f, mbx, mbyy);
                    j.cbp = 0x3F;
                    for (int k = 0; k < 6; ++k) if (!coded_block_split(b, k, true, qs, dc_pred, j)) return mb_fail(j);
                    mb_push(*f, j);
                    last_type = type;
                    continue;
                }
                if (intra) {
                    std::memset(pmv, 0, sizeof pmv);
                    for (int k = 0; k < 6; ++k) if (!coded_block(b, k, true, qs, dc_pred, blk[k])) return false;
                    put_mb(*f, mbx, mbyy, nullptr, nullptr, nullptr, blk, 0x3F);
                    last_type = type;
                    continue;
                }
                dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_reset;
                if (pct == 2 && !fwdmv) std::memset(pmv, 0, sizeof pmv);   // P without motion: vector 0, reset [7.6.3.4]
                const int cbp = pattern ? [&] {
                    const auto& c = T.cbp.at(nx16(b));
                    if (!c.len) { fail("mpeg2: bad coded block pattern"); return 0; }
                    b.skip(c.len);
                    return int(c.value);
                }() : 0;
                if (failed()) return false;
                if (sp) {   // the predictions and the coefficients into a job
                    if (pct == 2) {
                        if (!bwd) return fail("mpeg2: P picture without a reference");
                    } else {
                        if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                        if (!fwdmv && !bwdmv) return fail("mpeg2: B macroblock without a direction");
                    }
                    SplitJob& j = mb_job(*f, mbx, mbyy);
                    if (pct == 2) mb_pred(j, bwd.get(), mv[0][0], mv[0][1]);
                    else {
                        if (fwdmv) mb_pred(j, fwd.get(), mv[0][0], mv[0][1]);
                        if (bwdmv) mb_pred(j, bwd.get(), mv[1][0], mv[1][1]);
                    }
                    j.cbp = std::uint8_t(cbp);
                    for (int k = 0; k < 6; ++k)
                        if (cbp & (32 >> k)) { if (!coded_block_split(b, k, false, qs, dc_pred, j)) return mb_fail(j); }
                    mb_push(*f, j);
                    last_type = type;
                    std::memcpy(last_mv, mv, sizeof mv);
                    continue;
                }
                if (d5_on) {   // B3NATIVE_MPEG_MC2 / B3NATIVE_MPEG_PLD
                    if (pct == 2) {
                        if (!bwd) return fail("mpeg2: P picture without a reference");
                    } else {
                        if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                        if (!fwdmv && !bwdmv) return fail("mpeg2: B macroblock without a direction");
                    }
                    D5Refs d;
                    if (pct == 2) d.add(bwd.get(), mv[0][0], mv[0][1]);
                    else {
                        if (fwdmv) d.add(fwd.get(), mv[0][0], mv[0][1]);
                        if (bwdmv) d.add(bwd.get(), mv[1][0], mv[1][1]);
                    }
                    if (pld_mode) d5_prefetch(d, mbx, mbyy);
                    for (int k = 0; k < 6; ++k)
                        if (cbp & (32 >> k)) { if (!coded_block(b, k, false, qs, dc_pred, blk[k])) return false; }
                    d5_mb(*f, mbx, mbyy, d, blk, cbp, py, pcb, pcr);
                    last_type = type;
                    std::memcpy(last_mv, mv, sizeof mv);
                    continue;
                }
                // prediction
                if (pct == 2) {   // P: from the newest I / P (bwd); B pictures use both (fwd older, bwd newer)
                    if (!bwd) return fail("mpeg2: P picture without a reference");
                    predict(*bwd, mbx, mbyy, mv[0][0], mv[0][1], py, pcb, pcr, false);
                } else {
                    if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                    bool have = false;
                    if (fwdmv) { predict(*fwd, mbx, mbyy, mv[0][0], mv[0][1], py, pcb, pcr, false); have = true; }
                    if (bwdmv) { predict(*bwd, mbx, mbyy, mv[1][0], mv[1][1], py, pcb, pcr, have); have = true; }
                    if (!have) return fail("mpeg2: B macroblock without a direction");
                }
                for (int k = 0; k < 6; ++k)
                    if (cbp & (32 >> k)) { if (!coded_block(b, k, false, qs, dc_pred, blk[k])) return false; }
                put_mb(*f, mbx, mbyy, py, pcb, pcr, blk, cbp);
                last_type = type;
                std::memcpy(last_mv, mv, sizeof mv);
            }
        }
        return true;
    }
    // picture_mbs with every read from the bit cache r (b.pos written back at each slice's end for the start-code scan)
    template <bool Chk>
    bool picture_mbs3(Bits& b, std::shared_ptr<Frame>& f) {
        f->type = pct; f->tref = tref; f->index = index++;
        int pmv[2][2] = {{0, 0}, {0, 0}};
        int last_type = 0, last_mv[2][2] = {{0, 0}, {0, 0}};   // a skipped B macroblock repeats the previous one
        std::int16_t blk[6][64];
        std::uint8_t py[256], pcb[64], pcr[64];
        const V3Tables& V = *v3;
        const std::uint16_t* const mt3 = V.mbt[pct == 1 ? 0 : pct == 2 ? 1 : 2];
        const Vlc2& mt = pct == 1 ? T.mbt_i : pct == 2 ? T.mbt_p : T.mbt_b;
        R3 r;
        // slices: the caller positioned b at the first slice start code's payload; walk the start codes
        for (;;) {
            b.align();
            const std::size_t byte = sc_find(b.p, b.pos >> 3, b.n);
            if (byte + 3 >= b.n) break;
            const int code = b.p[byte + 3];
            if (code < 0x01 || code > 0xAF) break;   // not a slice: the picture ends
            b.pos = (byte + 4) * 8;
            const int mby = code - 1;
            if (mby >= mbh) return fail("mpeg2: slice row past the picture");
            r.load(b.p, b.n, b.pos);
            const int qcode = int(g3<Chk>(r, 5));
            int qs = qst ? kNonLinear[qcode] : qcode * 2;
            if (g3<Chk>(r, 1)) {   // extra slice information
                g3<Chk>(r, 8);
                while (g3<Chk>(r, 1)) g3<Chk>(r, 8);
            }
            int dc_pred[3];
            const int dc_reset = 1 << (7 + dc_prec);
            dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_reset;
            std::memset(pmv, 0, sizeof pmv);
            int mbaddr = mby * mbw - 1;
            bool first_mb = true;
            for (;;) {
                // end of slice: 23 zero bits (the next start code)
                if (zero23<Chk>(r) || (r.pos() >> 3) > b.n) break;
                int inc = 0;
                for (;;) {
                    const H3 e = l3<Chk>(r, V.mbai, 11, T.mbai);
                    if (!e.len) { if (p3<Chk>(r, 11) == 0x00Fu) { r.skip(11); continue; } return fail("mpeg2: bad macroblock address increment"); }
                    r.skip(e.len);
                    if (e.val == 0x23) {   // macroblock_escape
                        inc += 33;
                        if (inc > mbw * mbh) return fail("mpeg2: macroblock past the picture");
                        continue;
                    }
                    inc += int(e.val);
                    break;
                }
                // the new address (and every skipped one before it) must be in the picture before anything is stored
                if (mbaddr + inc >= mbw * mbh) return fail("mpeg2: macroblock past the picture");
                // skipped macroblocks between the previous one and this one (not before a slice's first)
                if (!first_mb && inc > 1) {
                    for (int s = 1; s < inc; ++s) {
                        const int a = mbaddr + s, sx = a % mbw, sy = a / mbw;
                        if (sp) {   // the same predictions as a job
                            if (pct == 2) {
                                if (!bwd) return fail("mpeg2: P picture without a reference");
                                SplitJob& j = mb_job(*f, sx, sy);
                                mb_pred(j, bwd.get(), 0, 0);
                                mb_push(*f, j);
                                std::memset(pmv, 0, sizeof pmv);
                            } else if (pct == 3) {
                                if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                                if (!(last_type & 12)) return fail("mpeg2: skipped B macroblock after an intra one");
                                SplitJob& j = mb_job(*f, sx, sy);
                                if (last_type & 8) mb_pred(j, fwd.get(), last_mv[0][0], last_mv[0][1]);
                                if (last_type & 4) mb_pred(j, bwd.get(), last_mv[1][0], last_mv[1][1]);
                                mb_push(*f, j);
                            } else return fail("mpeg2: skipped macroblock in an I picture");
                            dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_reset;
                            continue;
                        }
                        if (mc2_mode) {   // B3NATIVE_MPEG_MC2: the same predictions through d5_mb
                            D5Refs d;
                            if (pct == 2) {
                                if (!bwd) return fail("mpeg2: P picture without a reference");
                                d.add(bwd.get(), 0, 0);
                                std::memset(pmv, 0, sizeof pmv);
                            } else if (pct == 3) {
                                if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                                if (last_type & 8) d.add(fwd.get(), last_mv[0][0], last_mv[0][1]);
                                if (last_type & 4) d.add(bwd.get(), last_mv[1][0], last_mv[1][1]);
                                if (!d.n) return fail("mpeg2: skipped B macroblock after an intra one");
                            } else return fail("mpeg2: skipped macroblock in an I picture");
                            d5_mb(*f, sx, sy, d, nullptr, 0, py, pcb, pcr);
                            dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_reset;
                            continue;
                        }
                        if (pct == 2) {   // P: copied from the newest reference, vector 0; predictors reset [7.6.6]
                            if (!bwd) return fail("mpeg2: P picture without a reference");
                            predict(*bwd, sx, sy, 0, 0, py, pcb, pcr, false);
                            std::memset(pmv, 0, sizeof pmv);
                        } else if (pct == 3) {   // B: the previous macroblock's prediction, its vectors
                            if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                            bool have = false;
                            if (last_type & 8) { predict(*fwd, sx, sy, last_mv[0][0], last_mv[0][1], py, pcb, pcr, false); have = true; }
                            if (last_type & 4) { predict(*bwd, sx, sy, last_mv[1][0], last_mv[1][1], py, pcb, pcr, have); have = true; }
                            if (!have) return fail("mpeg2: skipped B macroblock after an intra one");
                        } else return fail("mpeg2: skipped macroblock in an I picture");
                        put_mb(*f, sx, sy, py, pcb, pcr, nullptr, 0);
                        dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_reset;
                    }
                }
                mbaddr += inc;
                first_mb = false;
                if (mbaddr >= mbw * mbh) return fail("mpeg2: macroblock past the picture");
                const int mbx = mbaddr % mbw, mbyy = mbaddr / mbw;
                const H3 e = l3<Chk>(r, mt3, 6, mt);
                if (!e.len) return fail("mpeg2: bad macroblock type");
                r.skip(e.len);
                const int type = int(e.val);
                const bool intra = type & 1, pattern = type & 2, bwdmv = type & 4, fwdmv = type & 8, quant = type & 0x10;
                if (quant) { const int q = int(g3<Chk>(r, 5)); qs = qst ? kNonLinear[q] : q * 2; }
                int mv[2][2] = {{0, 0}, {0, 0}};
                for (int s = 0; s < 2; ++s) {   // 0 forward, 1 backward
                    if (!(s == 0 ? fwdmv : bwdmv)) continue;
                    for (int t = 0; t < 2; ++t) {
                        const int fc = f_code[s][t];
                        const int d = motion_delta3<Chk>(r, fc);
                        if (failed()) return false;
                        const int v = wrap(pmv[s][t] + d, fc);
                        pmv[s][t] = v;
                        mv[s][t] = v;
                    }
                }
                if (intra && sp) {   // the coefficients into a job
                    std::memset(pmv, 0, sizeof pmv);
                    SplitJob& j = mb_job(*f, mbx, mbyy);
                    j.cbp = 0x3F;
                    const QP* const q = qtab(true, qs);
                    for (int k = 0; k < 6; ++k) if (!coded_block_split3<Chk>(r, k, true, qs, q, dc_pred, j)) return mb_fail(j);
                    mb_push(*f, j);
                    last_type = type;
                    continue;
                }
                if (intra) {
                    std::memset(pmv, 0, sizeof pmv);
                    const QP* const q = qtab(true, qs);
                    for (int k = 0; k < 6; ++k) if (!coded_block3<Chk>(r, k, true, qs, q, dc_pred, blk[k])) return false;
                    put_mb(*f, mbx, mbyy, nullptr, nullptr, nullptr, blk, 0x3F);
                    last_type = type;
                    continue;
                }
                dc_pred[0] = dc_pred[1] = dc_pred[2] = dc_reset;
                if (pct == 2 && !fwdmv) std::memset(pmv, 0, sizeof pmv);   // P without motion: vector 0, reset [7.6.3.4]
                int cbp = 0;
                if (pattern) {
                    const H3 c = l3<Chk>(r, V.cbp, 9, T.cbp);
                    if (!c.len) return fail("mpeg2: bad coded block pattern");
                    r.skip(c.len);
                    cbp = int(c.val);
                }
                const QP* const q = cbp ? qtab(false, qs) : nullptr;
                if (sp) {   // the predictions and the coefficients into a job
                    if (pct == 2) {
                        if (!bwd) return fail("mpeg2: P picture without a reference");
                    } else {
                        if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                        if (!fwdmv && !bwdmv) return fail("mpeg2: B macroblock without a direction");
                    }
                    SplitJob& j = mb_job(*f, mbx, mbyy);
                    if (pct == 2) mb_pred(j, bwd.get(), mv[0][0], mv[0][1]);
                    else {
                        if (fwdmv) mb_pred(j, fwd.get(), mv[0][0], mv[0][1]);
                        if (bwdmv) mb_pred(j, bwd.get(), mv[1][0], mv[1][1]);
                    }
                    j.cbp = std::uint8_t(cbp);
                    for (int k = 0; k < 6; ++k)
                        if (cbp & (32 >> k)) { if (!coded_block_split3<Chk>(r, k, false, qs, q, dc_pred, j)) return mb_fail(j); }
                    mb_push(*f, j);
                    last_type = type;
                    std::memcpy(last_mv, mv, sizeof mv);
                    continue;
                }
                if (d5_on) {   // B3NATIVE_MPEG_MC2 / B3NATIVE_MPEG_PLD
                    if (pct == 2) {
                        if (!bwd) return fail("mpeg2: P picture without a reference");
                    } else {
                        if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                        if (!fwdmv && !bwdmv) return fail("mpeg2: B macroblock without a direction");
                    }
                    D5Refs d;
                    if (pct == 2) d.add(bwd.get(), mv[0][0], mv[0][1]);
                    else {
                        if (fwdmv) d.add(fwd.get(), mv[0][0], mv[0][1]);
                        if (bwdmv) d.add(bwd.get(), mv[1][0], mv[1][1]);
                    }
                    if (pld_mode) d5_prefetch(d, mbx, mbyy);
                    for (int k = 0; k < 6; ++k)
                        if (cbp & (32 >> k)) { if (!coded_block3<Chk>(r, k, false, qs, q, dc_pred, blk[k])) return false; }
                    d5_mb(*f, mbx, mbyy, d, blk, cbp, py, pcb, pcr);
                    last_type = type;
                    std::memcpy(last_mv, mv, sizeof mv);
                    continue;
                }
                // prediction
                if (pct == 2) {   // P: from the newest I / P (bwd); B pictures use both (fwd older, bwd newer)
                    if (!bwd) return fail("mpeg2: P picture without a reference");
                    predict(*bwd, mbx, mbyy, mv[0][0], mv[0][1], py, pcb, pcr, false);
                } else {
                    if (!fwd || !bwd) return fail("mpeg2: B picture without references");
                    bool have = false;
                    if (fwdmv) { predict(*fwd, mbx, mbyy, mv[0][0], mv[0][1], py, pcb, pcr, false); have = true; }
                    if (bwdmv) { predict(*bwd, mbx, mbyy, mv[1][0], mv[1][1], py, pcb, pcr, have); have = true; }
                    if (!have) return fail("mpeg2: B macroblock without a direction");
                }
                for (int k = 0; k < 6; ++k)
                    if (cbp & (32 >> k)) { if (!coded_block3<Chk>(r, k, false, qs, q, dc_pred, blk[k])) return false; }
                put_mb(*f, mbx, mbyy, py, pcb, pcr, blk, cbp);
                last_type = type;
                std::memcpy(last_mv, mv, sizeof mv);
            }
            b.pos = r.pos();   // (the slice's end: the start-code scan from here)
        }
        return true;
    }
    bool failed() const { return !err->empty(); }

    // a macroblock into the frame: prediction (or 0 for intra) plus the coded blocks' residuals, clamped vita1: one 8x8
    // block into a plane (row pointer, stride)
    static void put8(std::uint8_t* out, int stride, const std::uint8_t* pred, int pstride, const std::int16_t* res) {
        for (int j = 0; j < 8; ++j) {
            std::uint8_t* o = out + std::size_t(j) * std::size_t(stride);
            const std::uint8_t* p = pred ? pred + j * pstride : nullptr;
#if defined(__ARM_NEON)
            if (res) {
                int16x8_t r = vld1q_s16(res + 8 * j);
                if (p) r = vaddq_s16(r, vreinterpretq_s16_u16(vmovl_u8(vld1_u8(p))));
                vst1_u8(o, vqmovun_s16(r));
            } else {
                vst1_u8(o, p ? vld1_u8(p) : vdup_n_u8(0));
            }
#else
            for (int i = 0; i < 8; ++i) {
                int v = p ? p[i] : 0;
                if (res) v += res[8 * j + i];
                o[i] = std::uint8_t(std::clamp(v, 0, 255));
            }
#endif
        }
    }
    static void store(Frame& f, int mbx, int mby, const std::uint8_t* py, const std::uint8_t* pcb, const std::uint8_t* pcr,
                      std::int16_t (*blk)[64], int cbp) {
        for (int k = 0; k < 4; ++k) {
            const int bx = mbx * 16 + (k & 1) * 8, by = mby * 16 + (k >> 1) * 8;
            const bool coded = blk && (cbp & (32 >> k));
            put8(f.y.data() + std::size_t(by) * std::size_t(f.w) + std::size_t(bx), f.w, py ? py + ((k >> 1) * 8) * 16 + (k & 1) * 8 : nullptr, 16,
                 coded ? blk[k] : nullptr);
        }
        const int cw = f.w / 2;
        for (int k = 4; k < 6; ++k) {
            std::vector<std::uint8_t>& plane = k == 4 ? f.cb : f.cr;
            const std::uint8_t* pp = k == 4 ? pcb : pcr;
            const bool coded = blk && (cbp & (32 >> k));
            put8(plane.data() + std::size_t(mby * 8) * std::size_t(cw) + std::size_t(mbx * 8), cw, pp, 8, coded ? blk[k] : nullptr);
        }
    }
    static void store_ref(Frame& f, int mbx, int mby, const std::uint8_t* py, const std::uint8_t* pcb, const std::uint8_t* pcr,
                          std::int16_t (*blk)[64], int cbp) {
        for (int k = 0; k < 4; ++k) {
            const int bx = mbx * 16 + (k & 1) * 8, by = mby * 16 + (k >> 1) * 8;
            const bool coded = blk && (cbp & (32 >> k));
            for (int j = 0; j < 8; ++j)
                for (int i = 0; i < 8; ++i) {
                    int v = py ? py[((k >> 1) * 8 + j) * 16 + (k & 1) * 8 + i] : 0;
                    if (coded) v += blk[k][j * 8 + i];
                    f.y[std::size_t(by + j) * std::size_t(f.w) + std::size_t(bx + i)] = std::uint8_t(std::clamp(v, 0, 255));
                }
        }
        for (int k = 4; k < 6; ++k) {
            std::vector<std::uint8_t>& plane = k == 4 ? f.cb : f.cr;
            const std::uint8_t* pp = k == 4 ? pcb : pcr;
            const bool coded = blk && (cbp & (32 >> k));
            const int cw = f.w / 2;
            for (int j = 0; j < 8; ++j)
                for (int i = 0; i < 8; ++i) {
                    int v = pp ? pp[j * 8 + i] : 0;
                    if (coded) v += blk[k][j * 8 + i];
                    plane[std::size_t(mby * 8 + j) * std::size_t(cw) + std::size_t(mbx * 8 + i)] = std::uint8_t(std::clamp(v, 0, 255));
                }
        }
    }

    void emit(const std::shared_ptr<Frame>& fp) {
        if (spec) return;   // the worker's decoder has no output (the decoder in step takes its frames)
        const Frame& f = *fp;
        Mpeg2Picture p;
        p.width = f.w; p.height = f.h; p.display_w = f.dw; p.display_h = f.dh;
        p.type = f.type; p.temporal_reference = f.tref; p.decode_index = f.index;
        // B3NATIVE_MPEG_NOSTRIPS: a picture converted without strips: its linear image and the source of its strips
        // (the frame held; =2 with the worker's strips for the check)
        const bool lazy = f.nostrips && f.linear && f.sw == hsize && f.sh == vsize;
        const bool have_strips = !f.nostrips && f.strips && f.sw == hsize && f.sh == vsize;   // (made at the display size it has now)
        if (lazy) {
            p.strips_src = std::make_shared<NoStripsSource>(fp, f.sw, f.sh, f.strips);
            p.linear = f.linear;
        } else if (have_strips) {
            p.strips = f.strips; p.linear = f.linear;
        }
        if (planes || !(have_strips || lazy)) { p.y = f.y; p.cb = f.cb; p.cr = f.cr; }
        out.push_back(std::move(p));
    }

    // decode every complete picture in buf (a picture is complete once the next picture / sequence / GOP start code or
    // the stream's end follows it)
    void pump() {
        if (failed()) return;
        if (ended) { base += buf.size(); buf.clear(); return; }
        std::size_t i = 0;
        auto next_sc = [&](std::size_t from) {
            if (v3) {   // B3NATIVE_MPEG_VLC3: the skipping scan (=2: against the byte loop)
                const std::size_t k = sc_find(buf.data(), from, buf.size());
                return k + 3 < buf.size() ? k : std::size_t(-1);
            }
            for (std::size_t k = from; k + 3 < buf.size(); ++k)
                if (buf[k] == 0 && buf[k + 1] == 0 && buf[k + 2] == 1) return k;
            return std::size_t(-1);
        };
        for (;;) {
            const std::size_t s = next_sc(i);
            if (s == std::size_t(-1)) break;
            const int code = buf[s + 3];
            if (code == 0x00) {   // picture: needs everything up to the next non-slice start code
                std::size_t e = s + 4;
                for (;;) {
                    e = next_sc(e);
                    if (e == std::size_t(-1)) break;
                    const int c = buf[e + 3];
                    if (c == 0x00 || c == 0xB3 || c == 0xB8 || c == 0xB7) break;
                    e += 4;
                }
                if (e == std::size_t(-1) && !eos) break;   // wait for more data
                const std::size_t end = e == std::size_t(-1) ? buf.size() : e;
                Bits b{buf.data() + s + 4, end - s - 4, 0};
                tref = int(b.get(10)); pct = int(b.get(3));
                b.skip(16);   // vbv delay
                if (pct == 2 || pct == 3) { b.skip(4); if (pct == 3) b.skip(4); }   // MPEG-1 full_pel / f_code (unused in MPEG-2)
                while (b.get(1)) b.skip(8);   // extra information
                // the picture's extensions before the first slice
                for (;;) {
                    b.align();
                    std::size_t byte = b.pos >> 3;
                    while (byte + 3 < b.n && !(b.p[byte] == 0 && b.p[byte + 1] == 0 && b.p[byte + 2] == 1)) ++byte;
                    if (byte + 3 >= b.n) break;
                    const int c = b.p[byte + 3];
                    if (c == 0xB5) { b.pos = (byte + 4) * 8; if (!extension(b)) return; continue; }
                    if (c == 0xB2) { b.pos = (byte + 4) * 8; continue; }   // user data
                    b.pos = byte * 8;
                    break;
                }
                if (!have_seq) { fail("mpeg2: picture before a sequence header"); return; }
                if (!mpeg2) { fail("mpeg2: MPEG-1 stream (no sequence extension)"); return; }
                if (pct < 1 || pct > 3) { fail("mpeg2: picture coding type " + std::to_string(pct)); return; }
                // a new sequence header changed the coded size: the held picture goes out at its own size and the
                // references are dropped; a P / B picture before the next I one then fails or is dropped
                if (bwd && (bwd->w != mbw * 16 || bwd->h != mbh * 16)) {
                    if (held) emit(held);
                    held.reset(); fwd.reset(); bwd.reset();
                }
                std::shared_ptr<Frame> f;
                if (pct != 3 || (fwd && bwd)) {
                    // the worker's decoder decodes and hands the picture over; this one takes the worker's picture of
                    // the same unit, or decodes it here (a unit cut off at the stream's end: never taken)
                    const std::uint64_t s_abs = base + s, e_abs = base + end;
                    if (spec) {
                        const Clock::time_point tg = Clock::now();   // the worker's wait at the gate
                        if (!spec->gate(spec_gen)) return;   // a restart / stop: this decoder is dropped
                        const double gate_ms = ms_since(tg);
                        const std::uint64_t seq = pseq++;   // its place in decode order
                        Mpeg2Decoder::BPar* bpar = nullptr;   // an idle B helper for a B picture
                        if (pipe && pct == 3)
                            for (Mpeg2Decoder::BPar* h : bpars)
                                if (h->idle()) { bpar = h; break; }
                        if (bpar) {   // this B picture decoded and converted on the B helper
                            const int dmbw = (hsize + 15) / 16, dmbh = (vsize + 15) / 16;
                            const std::uint32_t n = std::uint32_t(std::max(0, dmbw * dmbh));
                            Mpeg2Decoder::BPar::Job j;
                            j.bytes.resize(b.n + 16, 0);
                            std::memcpy(j.bytes.data(), b.p, b.n);
                            j.n = b.n;
                            j.pos = b.pos;
                            j.hsize = hsize; j.vsize = vsize; j.mbw = mbw; j.mbh = mbh; j.tref = tref;
                            j.dc_prec = dc_prec; j.qst = qst; j.ivf = ivf; j.alt = alt;
                            std::memcpy(j.f_code, f_code, sizeof f_code);
                            std::memcpy(j.wi, wi, 64);
                            std::memcpy(j.wn, wn, 64);
                            j.index = index++;   // (the decode-order count picture() keeps)
                            j.fwd = fwd;
                            j.bwd = bwd;
                            j.nostrips = nostrips_now();   // 1 no strips buffer
                            if (j.nostrips != 1) j.strips = new_strips(std::size_t(n) * 1024u);
                            j.lin = linear_on() ? new_linear(std::size_t(n) * 1024u) : nullptr;
                            j.drop_planes = !spec->planes && !fe5;
                            j.gen = spec_gen;
                            j.seq = seq;
                            j.rec = Mpeg2Decoder::Ahead::Rec{s_abs, e_abs, pct, tref, nullptr};
                            j.tm.gate_ms = gate_ms;
                            j.tm.pooled = pooled; j.tm.fresh = fresh;   // (the worker's pools: the FE-5 line)
                            bpar->submit(std::move(j));
                            ++*decoded;
                            i = end;   // (a B picture: no reference to update, nothing emitted by the worker's decoder)
                            continue;
                        }
                        // the worker's time a picture (decode, strips) and, with B3NATIVE_MPEG_STAGES, every 4th
                        // picture's stages
                        const Clock::time_point t0 = Clock::now();
                        const bool cpu_on = stages_cpu_on();   // the worker's thread CPU time too
                        const double cpu0 = cpu_on ? thread_cpu_ms() : 0.0;
                        timing = stages_on() && (index & 3) == 0;
                        if (!samp_started) { samp_started = true; sampling_start(); }
                        t_coef = t_idct = t_pred = t_store = 0;
                        t_reads = 0;
                        // the reconstruction thread (not with FE-5's every-block timing); the padded bytes
                        sp = split && fe6 && !timing ? split : nullptr;
                        std::uint64_t busy0 = 0;
                        if (sp) {
                            sp->owner = this;
                            sp->wait_ms = 0;
                            sp->s_idct = sp->s_pred = sp->s_store = 0;
                            sp->s_reads = 0;
                            busy0 = sp->busy_ns.load();
                        }
                        if (fe7_on() && fe6) {
                            padbuf.resize(b.n + 16);
                            std::memcpy(padbuf.data(), b.p, b.n);
                            std::memset(padbuf.data() + b.n, 0, 16);
                            b.p = padbuf.data();
                            padded = true;
                        }
                        const bool ok = picture(b, f);
                        timing = false;
                        padded = false;
                        double split_wait = 0;
                        if (sp) {   // (drained by picture())
                            t_idct += sp->s_idct; t_pred += sp->s_pred; t_store += sp->s_store; t_reads += sp->s_reads;
                            split_wait = sp->wait_ms;
                            sp->wait_ms = 0;
                        }
                        if (!ok) { sp = nullptr; return; }
                        const Clock::time_point t1 = Clock::now();
                        const double cpu1 = cpu_on ? thread_cpu_ms() : 0.0;
                        const int dmbw = (hsize + 15) / 16, dmbh = (vsize + 15) / 16;
                        const std::uint32_t n = std::uint32_t(std::max(0, dmbw * dmbh));
                        const int ns = pipe ? nostrips_now() : 0;   // 1 no strips buffer
                        auto strips = ns == 1 ? std::shared_ptr<std::vector<std::uint8_t>>() : new_strips(std::size_t(n) * 1024u);
                        std::shared_ptr<b3host::MovieImage> lin = linear_on() ? new_linear(std::size_t(n) * 1024u) : nullptr;
                        if (pipe) {   // converted and handed over by the pipeline thread; the next picture meanwhile
                            Mpeg2Decoder::Pipe::Job j;
                            j.nostrips = ns;
                            j.f = f;
                            j.strips = std::move(strips);
                            j.lin = std::move(lin);
                            j.hsize = hsize;
                            j.vsize = vsize;
                            j.drop_planes = pct == 3 && !spec->planes && !fe5;
                            j.gen = spec_gen;
                            j.seq = seq;
                            j.rec = Mpeg2Decoder::Ahead::Rec{s_abs, e_abs, pct, tref, nullptr};
                            Mpeg2Decoder::Ahead::Times& tm = j.tm;
                            tm.b_self = !bpars.empty() && pct == 3;   // the helpers were busy
                            tm.decode_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                            if (cpu_on) tm.cpu_decode_ms = cpu1 - cpu0;
                            if (t_reads) { tm.staged = true; tm.coef = t_coef; tm.idct = t_idct; tm.pred = t_pred; tm.store = t_store; tm.reads = t_reads; }
                            if (samp_n) { tm.staged = true; tm.period = samp_n; tm.clock = double(t_reads) * clk_ms; }
                            if (sp) {
                                tm.split = true;
                                tm.split_wait = split_wait;
                                tm.split_recon = double(sp->busy_ns.load() - busy0) / 1e6;
                                sp = nullptr;
                            }
                            tm.gate_ms = gate_ms;
                            tm.pooled = pooled; tm.fresh = fresh;
                            pipe->submit(std::move(j));
                        } else {
                        // the side fill's box sums made with the colour conversion (the picture 16 dmbw x 16 dmbh)
                        std::uint16_t* sums = nullptr;
                        if (lin && b3host::movie_fill_on() && b3host::movie_fill::exact_int(16 * dmbw, 16 * dmbh)) {
                            fill_sums.resize(std::size_t(n) * 16u);   // (2 dmbw x 2 dmbh boxes, 4 channels)
                            sums = fill_sums.data();
                        }
                        std::uint32_t regs = 0;   // (B3NATIVE_FILL_REGS; the split's halves count as band8's)
                        if (sp && n >= 2) {   // the first half on the reconstruction thread, the second here
                            SplitJob& j = sp->next();
                            j.kind = 1;
                            j.frame = f.get();
                            j.strips = strips->data();
                            j.linear = lin ? lin->data() : nullptr;
                            j.sums = sums;
                            j.n = n;
                            j.k0 = 0;
                            j.k1 = n / 2;
                            sp->push(true);
                            strips_range(f->y.data(), f->cb.data(), f->cr.data(), f->w, hsize, vsize, n, n / 2, n, strips->data(), lin ? lin->data() : nullptr, sums);
                            sp->drain();
                        } else {
                            regs = strips_range(f->y.data(), f->cb.data(), f->cr.data(), f->w, hsize, vsize, n, 0, n, strips->data(), lin ? lin->data() : nullptr, sums);
                        }
                        // the side fill (fill_blur's bytes, exact: b3host/movie_fill.h) after the image
                        double fill_ms = 0;
                        if (sums) {
                            const Clock::time_point c0 = Clock::now();
                            const std::uint8_t amin = fill_blur_sums(sums, 2 * dmbw, 2 * dmbh, lin->fill_data());
                            lin->set_fill(2 * dmbw, 2 * dmbh, amin);
                            fill_ms = ms_since(c0);
                        }
                        // an image in the platform's GPU-mapped cached memory put in memory before it is published (the
                        // renderer's texture references it; not cleaned: the renderer copies it)
                        double clean_ms = 0;
                        if (lin && lin->mapped()) {
                            const Clock::time_point c0 = Clock::now();
                            lin->clean();
                            clean_ms = ms_since(c0);
                        }
                        f->strips = std::move(strips);
                        f->linear = std::move(lin);
                        f->sw = hsize;
                        f->sh = vsize;
                        // a B picture is no reference: with strips only wanted, its planes are not kept (memory; kept
                        // in the pool for the next picture instead)
                        if (pct == 3 && !spec->planes && !fe5) {
                            std::vector<std::uint8_t>().swap(f->y);
                            std::vector<std::uint8_t>().swap(f->cb);
                            std::vector<std::uint8_t>().swap(f->cr);
                        }
                        Mpeg2Decoder::Ahead::Times tm;
                        tm.decode_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                        tm.strips_ms = ms_since(t1);
                        if (cpu_on) {   // the decode and the worker's own conversion (with the fill and the clean)
                            tm.cpu_decode_ms = cpu1 - cpu0;
                            tm.cpu_strips_ms = thread_cpu_ms() - cpu1;
                        }
                        if (t_reads) { tm.staged = true; tm.coef = t_coef; tm.idct = t_idct; tm.pred = t_pred; tm.store = t_store; tm.reads = t_reads; }
                        if (samp_n) { tm.staged = true; tm.period = samp_n; tm.clock = double(t_reads) * clk_ms; }
                        if (sp) {
                            tm.split = true;
                            tm.split_wait = split_wait;
                            tm.split_recon = double(sp->busy_ns.load() - busy0) / 1e6;
                            sp = nullptr;
                        }
                        tm.linear = f->linear != nullptr;
                        tm.mapped = f->linear && f->linear->gpu_ready();
                        tm.clean_ms = clean_ms;
                        tm.fill = sums != nullptr;
                        tm.fill_ms = fill_ms;
                        tm.fill_regs = sums != nullptr && n > 0 && regs == n;
                        tm.gate_ms = gate_ms;
                        tm.pooled = pooled; tm.fresh = fresh;
                        spec->publish(spec_gen, Mpeg2Decoder::Ahead::Rec{s_abs, e_abs, pct, tref, f}, tm);
                        }
                    } else if (ahead && e != std::size_t(-1) && (f = ahead->take(s_abs, e_abs, pct, tref)) != nullptr) {
                        ++index;   // (the decode-order count picture() keeps)
                    } else if (v3) {   // the bytes padded (as the worker's) so the bit cache reads past them without checks
                        padbuf.resize(b.n + 16);   // (grows to the largest picture once)
                        std::memcpy(padbuf.data(), b.p, b.n);
                        std::memset(padbuf.data() + b.n, 0, 16);
                        b.p = padbuf.data();
                        padded = true;
                        const bool ok = picture(b, f);
                        padded = false;
                        if (!ok) return;
                    } else {
                        if (!picture(b, f)) return;
                    }
                    ++*decoded;
                    if (pct == 3) emit(f);   // B: out at once
                    else {                    // I / P: the previous reference goes out; this one is held
                        if (held) emit(held);
                        held = f;
                        fwd = bwd; bwd = f;
                        if (!fwd) fwd = f;
                    }
                }   // else: a B picture before two references exist (an open GOP's leading B): dropped, as players do
                i = end;
                continue;
            }
            if (code == 0xB7) {   // sequence end: no payload, so it needs no following start code
                if (held) { emit(held); held.reset(); }
                ended = true;
                base += buf.size();
                buf.clear();
                return;
            }
            if (code == 0xB3 || code == 0xB5 || code == 0xB8 || code == 0xB2) {
                // sequence header / extension / GOP / end / user data: parse the ones that matter
                std::size_t e = next_sc(s + 4);
                if (e == std::size_t(-1) && !eos) break;
                const std::size_t end = e == std::size_t(-1) ? buf.size() : e;
                Bits b{buf.data() + s + 4, end - s - 4, 0};
                if (code == 0xB3) { if (!sequence_header(b)) return; }
                else if (code == 0xB5) { if (!extension(b)) return; }
                i = end;
                continue;
            }
            i = s + 4;   // anything else (stray slices): skip
        }
        if (i) {
            const std::size_t k = std::min(i, buf.size());
            buf.erase(buf.begin(), buf.begin() + std::ptrdiff_t(k));
            base += k;
        }
    }
};

// the B helper's picture: its decoder given the worker's state for it, decoded, converted, handed over in order
Mpeg2Decoder::BPar::~BPar() {
    {
        std::unique_lock<std::mutex> l(mu);
        cv_done.wait(l, [&] { return !busy; });
        quit = true;
    }
    cv_job.notify_all();
    if (th.joinable()) th.join();
}
void Mpeg2Decoder::BPar::run(Job& j) {
    if (const std::uint64_t at = movie_oom_at(); at && g_bpar_jobs.fetch_add(1, std::memory_order_relaxed) + 1 == at) {
        std::printf("[movie] OWN-A1 fault injection (B3NATIVE_MOVIE_OOM_AT %llu): the B helper's job throws std::bad_alloc\n",
                    static_cast<unsigned long long>(at));
        std::fflush(stdout);
        throw std::bad_alloc();
    }
    if (!d) {
        d = std::make_unique<Impl>();
        d->err = &err;
        d->decoded = &decoded;
        if (spec->nostrips) d->frame_cap = 16;   // MPEG D2
    }
    Impl& h = *d;
    err.clear();
    h.have_seq = true;
    h.mpeg2 = true;
    h.hsize = j.hsize; h.vsize = j.vsize; h.mbw = j.mbw; h.mbh = j.mbh;
    h.pct = 3; h.tref = j.tref;
    std::memcpy(h.f_code, j.f_code, sizeof h.f_code);
    h.dc_prec = j.dc_prec; h.qst = j.qst; h.ivf = j.ivf; h.alt = j.alt;
    std::memcpy(h.wi, j.wi, 64);
    std::memcpy(h.wn, j.wn, 64);
    ++h.qgen;   // (the quantiser tables made again from these matrices)
    h.index = j.index;
    h.fwd = std::move(j.fwd);
    h.bwd = std::move(j.bwd);
    h.padded = fe7_on() && h.fe6;   // (as the worker's: the bytes are padded)
    const Clock::time_point t0 = Clock::now();
    const double bc0 = stages_cpu_on() ? thread_cpu_ms() : 0.0;   // the B helper's decode in its CPU time
    Bits b{j.bytes.data(), j.n, j.pos};
    std::shared_ptr<Frame> f;
    const bool ok = h.picture(b, f);
    h.padded = false;
    h.fwd.reset();
    h.bwd.reset();
    if (!ok) {
        spec->publish_seq(j.gen, j.seq, std::move(j.rec), j.tm, true);
        return;
    }
    j.tm.decode_ms = ms_since(t0);
    if (stages_cpu_on()) j.tm.cpu_bdecode_ms = thread_cpu_ms() - bc0;
    Pipe::convert(*f, j.hsize, j.vsize, std::move(j.strips), std::move(j.lin), j.drop_planes, sums, j.tm, j.nostrips);
    j.tm.bpar = true;
    j.rec.f = std::move(f);
    spec->publish_seq(j.gen, j.seq, std::move(j.rec), j.tm);
}

// a job on the reconstruction thread: a macroblock as predict / coded_block / put_mb make it (the predictions in the
// same order, the IDCT of each coded block, the store), or a colour conversion half
void Mpeg2Decoder::Impl::recon(SplitJob& j, Mpeg2Decoder::Split& s) {
    Frame& f = *j.frame;
    if (j.kind == 1) {
        strips_range(f.y.data(), f.cb.data(), f.cr.data(), f.w, f.dw, f.dh, j.n, j.k0, j.k1, j.strips, j.linear, j.sums);
        return;
    }
    auto tick_s = [&](int& c) { if (!samp_n || ++c < samp_n) return false; c = 0; return true; };
    alignas(16) std::uint8_t py[256], pcb[64], pcr[64];
    alignas(16) std::int16_t blk[6][64];
    if (j.np) {
        const bool t = tick_s(s.c_pred);
        Clock::time_point t0;
        if (t) t0 = Clock::now();
        predict_mb(*j.ref[0], j.mbx, j.mby, j.mv[0][0], j.mv[0][1], py, pcb, pcr, false);
        if (j.np == 2) predict_mb(*j.ref[1], j.mbx, j.mby, j.mv[1][0], j.mv[1][1], py, pcb, pcr, true);
        if (t) { s.s_pred += scaled(t0, Clock::now()); s.s_reads += 2; }
    }
    for (int k = 0; k < 6; ++k) {
        if (!(j.cbp & (32 >> k))) continue;
        const bool t = tick_s(s.c_blk);
        Clock::time_point t0;
        if (t) t0 = Clock::now();
        idct_fe6(j.coef[k], j.rows[k], j.ac[k], (j.dc >> k) & 1u, blk[k]);
        if (t) { s.s_idct += scaled(t0, Clock::now()); s.s_reads += 2; }
    }
    const bool t = tick_s(s.c_store);
    Clock::time_point t0;
    if (t) t0 = Clock::now();
    store(f, j.mbx, j.mby, j.np ? py : nullptr, j.np ? pcb : nullptr, j.np ? pcr : nullptr, j.cbp ? blk : nullptr, j.cbp);
    if (t) { s.s_store += scaled(t0, Clock::now()); s.s_reads += 2; }
}
void Mpeg2Decoder::Split::run_job(SplitJob& j) { owner->recon(j, *this); }

// the host phase for the Vita's sampler (src/b3host/hw.cpp): 3 while decoding (the Vita build only: other programs link
// the decoder without hw.cpp)
#if defined(__vita__)
extern "C" volatile int b3host_phase;
namespace {
struct DecodePhase {
    // not for the bench's decoders (B3NATIVE_MPEG_BENCH_AT V runs on its own thread: its save / restore of the game
    // thread's phase would race the game thread's own and mark its samples as decode)
    int saved;
    bool on;
    explicit DecodePhase(bool bench) : saved(0), on(!bench) { if (on) { saved = b3host_phase; b3host_phase = 3; } }
    ~DecodePhase() { if (on) b3host_phase = saved; }
};
}  // namespace
#else
namespace {
struct DecodePhase {
    explicit DecodePhase(bool) {}
};
}  // namespace
#endif

// the decoder's fast paths against the original code (predict_block_ref, store_ref) on random references, vectors
// (edges included), residuals and predictions; the number of differing blocks (0 = the same bytes).
int mpeg2_selftest(unsigned seed, int iters) {
    std::uint32_t x = seed | 1u;
    auto rnd = [&x] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
    int bad = 0;
    const int rw = 64, rh = 48;
    std::vector<std::uint8_t> ref(std::size_t(rw) * rh);
    for (int it = 0; it < iters; ++it) {
        {   // the bit reader: a random buffer, position and width (the end and past it included)
            std::uint8_t buf[12];
            for (auto& v : buf) v = std::uint8_t(rnd());
            Bits bb;
            bb.p = buf;
            bb.n = 1 + rnd() % 12;
            bb.pos = rnd() % (8 * 13);
            const unsigned k = rnd() % 33;
            if (bb.peek(k) != bb.peek_ref(k)) ++bad;
        }
        if ((it & 63) == 0) for (auto& v : ref) v = std::uint8_t(rnd());   // (a new reference every 64 blocks: the A9)
        const int bw = (rnd() & 1) ? 16 : 8, bh = bw;
        const int bx = int(rnd() % unsigned(rw / bw)) * bw, by = int(rnd() % unsigned(rh / bh)) * bh;
        const int mvx = int(rnd() % 61) - 30, mvy = int(rnd() % 61) - 30;
        const bool average = rnd() & 1;
        std::uint8_t a[256], b[256];
        for (int k = 0; k < 256; ++k) a[k] = b[k] = std::uint8_t(rnd());
        Mpeg2Decoder::Impl::predict_block(ref.data(), rw, rh, bx, by, mvx, mvy, bw, bh, a, bw, average);
        Mpeg2Decoder::Impl::predict_block_ref(ref.data(), rw, rh, bx, by, mvx, mvy, bw, bh, b, bw, average);
        if (std::memcmp(a, b, std::size_t(bw) * std::size_t(bh)) != 0) ++bad;
        // store: one macroblock into two frames, from random predictions / residuals / cbp
        Frame f1, f2;
        f1.alloc(32, 32);
        f2.alloc(32, 32);
        std::uint8_t py[256], pcb[64], pcr[64];
        for (auto& v : py) v = std::uint8_t(rnd());
        for (auto& v : pcb) v = std::uint8_t(rnd());
        for (auto& v : pcr) v = std::uint8_t(rnd());
        std::int16_t blk[6][64];
        for (auto& r : blk) for (auto& v : r) v = std::int16_t(int(rnd() % 512) - 256);
        const int cbp = int(rnd() & 63), mbx = int(rnd() & 1), mby = int(rnd() & 1);
        const bool pred = rnd() & 1, coded = rnd() % 4 != 0;
        Mpeg2Decoder::Impl::store(f1, mbx, mby, pred ? py : nullptr, pred ? pcb : nullptr, pred ? pcr : nullptr, coded ? blk : nullptr, cbp);
        Mpeg2Decoder::Impl::store_ref(f2, mbx, mby, pred ? py : nullptr, pred ? pcb : nullptr, pred ? pcr : nullptr, coded ? blk : nullptr, cbp);
        if (f1.y != f2.y || f1.cb != f2.cb || f1.cr != f2.cr) ++bad;
        {   // a DC-only block (blk[63] -1..1) through idct_dc63 against idct()
            std::int16_t d1[64] = {}, d2[64] = {};
            d1[0] = d2[0] = std::int16_t(int(rnd() % 4096) - 2048);
            d1[63] = d2[63] = std::int16_t(int(rnd() % 3) - 1);
            mpeg_dsp::idct(d1);
            if (!mpeg_dsp::idct_dc63(d2, true) || std::memcmp(d1, d2, sizeof d1) != 0) ++bad;
        }
        {   // the 32-bit window against the bit-by-bit reader
            std::uint8_t buf[12];
            for (auto& v : buf) v = std::uint8_t(rnd());
            Bits bb;
            bb.p = buf;
            bb.n = 1 + rnd() % 12;
            bb.pos = rnd() % (8 * 13);
            if (bb.peek32() != bb.peek_ref(32)) ++bad;
        }
        {   // idct_sparse (exact row masks) against idct() on a block of random rows
            std::int16_t s1[64] = {}, s2[64] = {}, so[64];
            const unsigned want = rnd() & 0xFFu, kind = rnd() % 3;
            unsigned rows = 0, ac = 0;
            for (int n = 0; n < 64; ++n) {
                if (!((want >> (n >> 3)) & 1u) || rnd() % 3 == 0) continue;
                const int v = kind == 0 ? int(rnd() % 4096) - 2048 : kind == 1 ? int(rnd() % 32) - 16 : ((rnd() & 1) ? 2047 : -2048);
                s1[n] = s2[n] = std::int16_t(v);
                if (v) { rows |= 1u << (n >> 3); if (n & 7) ac |= 1u << (n >> 3); }
            }
            mpeg_dsp::idct(s1);
            mpeg_dsp::idct_sparse(s2, rows, ac, so);
            if (std::memcmp(s1, so, sizeof s1) != 0) ++bad;
            std::int16_t sn[64];   // idct_sparse_nz (the scratch not zero-filled) the same
            nz_dirty_stack(std::uint8_t(rnd()));
            nz_idct_probe(s2, rows, ac, sn);
            if (std::memcmp(s1, sn, sizeof s1) != 0) ++bad;
            for (int nz = 0; nz < 2; ++nz) {   // idct_sparse4 / idct_sparse4_nz the same
                std::int16_t s4[64];
                nz_dirty_stack(std::uint8_t(rnd()));
                i4_idct_probe(s2, rows, ac, s4, nz != 0);
                if (std::memcmp(s1, s4, sizeof s1) != 0) ++bad;
            }
        }
#if defined(__ARM_NEON)
        // the IDCT: random coefficients (sparse, dense, or at the extremes -2048 / 2047)
        std::int16_t c1[64], c2[64];
        const unsigned kind = rnd() % 3;
        for (int k = 0; k < 64; ++k) {
            int v = 0;
            if (kind == 0) v = (rnd() % 8 == 0) ? int(rnd() % 4096) - 2048 : 0;
            else if (kind == 1) v = int(rnd() % 4096) - 2048;
            else v = (rnd() & 1) ? 2047 : -2048;
            c1[k] = c2[k] = std::int16_t(v);
        }
        mpeg_dsp::idct(c1);
        mpeg_dsp::idct_neon(c2);
        if (std::memcmp(c1, c2, sizeof c1) != 0) ++bad;
        // the colour conversion of a 16-pixel row
        std::uint8_t yy[16], cbb[8], crr[8], o1[64], o2[64];
        for (auto& v : yy) v = std::uint8_t(rnd());
        for (auto& v : cbb) v = std::uint8_t(rnd());
        for (auto& v : crr) v = std::uint8_t(rnd());
        mpeg_dsp::csc_row16_ref(yy, cbb, crr, o1);
        mpeg_dsp::csc_row16_neon(yy, cbb, crr, o2);
        if (std::memcmp(o1, o2, sizeof o1) != 0) ++bad;
        {   // a row pair (a second random luma row), strips and linear image against the loop + linear16
            std::uint8_t y2[16], p1[64], l1[64], m1[64], q1[64], q2[64], l2[64], m2[64];
            for (auto& v : y2) v = std::uint8_t(rnd());
            mpeg_dsp::csc_row16_ref(y2, cbb, crr, p1);
            linear16(l1, o1);
            linear16(m1, p1);
            mpeg_dsp::csc_rows32_neon(yy, y2, cbb, crr, q1, q2, l2, m2);
            if (std::memcmp(o1, q1, 64) != 0 || std::memcmp(p1, q2, 64) != 0 || std::memcmp(l1, l2, 64) != 0 || std::memcmp(m1, m2, 64) != 0) ++bad;
        }
#endif
        if ((it & 255) == 0) {   // a small picture (edge columns, odd height) without strips against with them
            const int pw = 48, ph = 48, dw = 40 + int(rnd() % 9), dh = 33 + int(rnd() % 16);
            const int dmbw = (dw + 15) / 16, dmbh = (dh + 15) / 16;
            const std::uint32_t n = std::uint32_t(dmbw * dmbh);
            std::vector<std::uint8_t> py(std::size_t(pw) * ph), pcb(std::size_t(pw / 2) * (ph / 2)), pcr(pcb.size());
            for (auto& v : py) v = std::uint8_t(rnd());
            for (auto& v : pcb) v = std::uint8_t(rnd());
            for (auto& v : pcr) v = std::uint8_t(rnd());
            std::vector<std::uint8_t> st(std::size_t(n) * 1024u), l1(st.size()), l2(st.size());
            std::vector<std::uint16_t> s1(std::size_t(n) * 16u), s2(s1.size());
            const std::uint32_t r1 = strips_range(py.data(), pcb.data(), pcr.data(), pw, dw, dh, n, 0, n, st.data(), l1.data(), s1.data());
            const std::uint32_t r2 = linear_range(py.data(), pcb.data(), pcr.data(), pw, dw, dh, n, 0, n, l2.data(), s2.data());
            if (r1 != r2 || l1 != l2 || s1 != s2) ++bad;
        }
    }
    {   // B3NATIVE_MPEG_VLC3: the bit cache against Bits, the skipping start-code scan against the byte loop
        const V3Tables& vt = v3_tables();
        if (!vt.ok) ++bad;
        else {
            Mpeg2Decoder::Impl d;
            std::string e1, e2;
            d.err = &e1;
            d.v3 = &vt;
            d.padded = true;
            for (int it = 0; it < iters; ++it) {
                {   // the reader: random gets of 1..16 bits from a random position (the end and past it included)
                    std::uint8_t rb[64] = {};
                    for (int i = 0; i < 24; ++i) rb[i] = std::uint8_t(rnd());
                    Bits bb{rb, 24, rnd() % 160};
                    R3 r3;
                    r3.load(rb, 24, bb.pos);
                    for (int s = 0; s < 12; ++s) {
                        const unsigned kk = 1 + rnd() % 16;
                        r3.need();
                        if (r3.show(kk) != bb.peek(kk) || r3.pos() != bb.pos) ++bad;
                        r3.skip(kk);
                        bb.skip(kk);
                    }
                }
                {   // the start-code scan: bytes mostly 0 / 1
                    std::uint8_t sc[48];
                    for (auto& v : sc) {
                        const unsigned t = rnd() % 4;
                        v = t == 0 || t == 2 ? 0 : t == 1 ? 1 : std::uint8_t(rnd());
                    }
                    const std::size_t from = rnd() % 48, nn = rnd() % 49;
                    const std::size_t a = sc_fast(sc, from, nn), w = sc_slow(sc, from, nn);
                    const bool fa = a + 3 < nn, fw = w + 3 < nn;
                    if (fa != fw || (fa && a != w)) ++bad;
                }
                std::uint8_t sb[112] = {};   // 64 bytes of bits, zero after them
                unsigned bp = 0;
                auto put = [&](std::uint32_t v, unsigned k) {
                    for (unsigned i = k; i-- > 0;) {
                        if (bp < 512 && ((v >> i) & 1u)) sb[bp >> 3] = std::uint8_t(sb[bp >> 3] | (0x80u >> (bp & 7)));
                        ++bp;
                    }
                };
                auto put_code = [&](const IpuVlcCode& c) { for (const char* s = c.bits; *s; ++s) put(std::uint32_t(*s - '0'), 1); };
                const bool intra = rnd() & 1;
                d.ivf = intra && (rnd() & 1) ? 1 : 0;
                d.alt = int(rnd() & 1);
                d.dc_prec = int(rnd() % 4);
                for (int i = 0; i < 64; ++i) {
                    d.wi[i] = (it & 1) ? kDefaultIntra[i] : std::uint8_t(1 + rnd() % 255);
                    d.wn[i] = (it & 2) ? std::uint8_t(16) : std::uint8_t(1 + rnd() % 255);
                }
                ++d.qgen;   // (the quantiser tables made again)
                const int qs = (rnd() & 1) ? int(kNonLinear[1 + rnd() % 31]) : int(2 * (1 + rnd() % 31));
                const int k = int(rnd() % 6);
                const unsigned lead = rnd() % 8;
                put(rnd(), lead);
                if (intra) {
                    const IpuVlcCode* const dl = k < 4 ? kIpuDcSizeLuma : kIpuDcSizeChroma;
                    const IpuVlcCode& c = dl[rnd() % 12];
                    put_code(c);
                    if (c.value > 0) put(rnd(), unsigned(c.value));
                }
                const IpuVlcCode* tab = d.ivf ? kIpuDctOne : kIpuDctZero;
                const unsigned ntab = d.ivf ? count(kIpuDctOne) : count(kIpuDctZero);
                const int ncoef = int(rnd() % 14);
                for (int i = 0; i < ncoef; ++i) {
                    if (!intra && i == 0 && (rnd() & 1)) { put(1, 1); put(rnd(), 1); continue; }   // "1s"
                    const IpuVlcCode& c = rnd() % 4 == 0 ? kIpuDctLong[rnd() % count(kIpuDctLong)] : tab[rnd() % ntab];
                    if (c.value == -1) continue;   // (the end of block below)
                    put_code(c);
                    if (c.value == -2) {   // escape: run, level (sometimes 0 or -2048: forbidden)
                        put(rnd() % 64, 6);
                        put(rnd() % 8 == 0 ? ((rnd() & 1) ? 0u : 0x800u) : rnd(), 12);
                    } else {
                        put(rnd(), 1);   // the sign
                    }
                }
                for (unsigned i = 0; i < ntab; ++i)
                    if (tab[i].value == -1) { if (rnd() % 16) put_code(tab[i]); break; }
                put(rnd(), 32);
                put(rnd(), 32);
                if (rnd() % 8 == 0) {
                    const unsigned at = rnd() % std::min(bp, 512u);
                    sb[at >> 3] = std::uint8_t(sb[at >> 3] ^ (0x80u >> (at & 7)));
                }
                int dp1[3], dp2[3];
                for (int i = 0; i < 3; ++i) dp1[i] = dp2[i] = int(rnd() % 2048);
                alignas(16) std::int16_t c1[64] = {}, c2[64] = {};
                unsigned r1 = 0, a1 = 0, r2 = 0, a2 = 0;
                bool o1 = false, o2 = false;
                Bits b1{sb, 64, lead};
                e1.clear();
                d.err = &e1;
                const bool ok1 = d.parse_any(b1, k, intra, qs, dp1, r1, a1, o1, c1);
                R3 rr;
                rr.load(sb, 64, lead);
                e2.clear();
                d.err = &e2;
                const auto* q = d.qtab(intra, qs);
                const bool ok2 = intra ? d.parse_v3<true>(rr, k, q, dp2, r2, a2, o2, c2) : d.parse_v3<false>(rr, k, q, dp2, r2, a2, o2, c2);
                if (ok1 != ok2 || (ok1 && (std::memcmp(c1, c2, sizeof c1) != 0 || r1 != r2 || a1 != a2 || o1 != o2 || b1.pos != rr.pos() ||
                                           dp1[0] != dp2[0] || dp1[1] != dp2[1] || dp1[2] != dp2[2])))
                    ++bad;
            }
            d.err = nullptr;
        }
    }
    // B3NATIVE_MPEG_MC2: mc2_mb against predict_block_ref + store_ref on random macroblocks
    bad += Mpeg2Decoder::Impl::mc2_selfcheck(seed ^ 0xD5D5u, std::max(64, iters / 8));
    return bad;
}

// mpeg2_decoder.h: what the first Impl's member initialisers run once, in their order and under their own conditions
void mpeg2_prewarm_work() {
    const auto t0 = std::chrono::steady_clock::now();
    (void)tables();
    (void)mpeg_dsp::dc63_table();   // (Impl's T and dc63: made whatever the switches)
    const bool fe5 = fe5_on();
    if (fe5) (void)dc63_checked();
    if (fe5 && fe6_on()) {
        if (sparse_checked()) {
            (void)idct_nozero_mode();
            (void)idct4_mode();
        }
        (void)vlc3_mode();
    }
    if (fe5) {
        (void)Mpeg2Decoder::Impl::mc2_mode_init();
        (void)Mpeg2Decoder::Impl::pld_mode_init();
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[mpeg2] AUDIO D1 MPEG_PREWARM: the decoder's first-use checks and tables done in %.1f ms (FE-5 %d, FE-6 %d)\n", ms,
                fe5 ? 1 : 0, fe5 && fe6_on() ? 1 : 0);
    std::fflush(stdout);
}

void mpeg2_prewarm_start() {
    static std::atomic<bool> started{false};
    const char* e = std::getenv("B3NATIVE_MPEG_PREWARM");
    if (!(e && *e == '1') || started.exchange(true)) return;
    std::thread([] {
#if defined(__vita__)
        const b3live::CoreSpec spec = b3live::core_spec(std::getenv("B3NATIVE_MPEG_PREWARM_CORE"), "3");
        unsigned mask = spec.mask;
        if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) {
            // refused with core 3 in it: cores 1 + 3, then core 1 (as the loudness worker, custom_music.cpp P1-c)
            const unsigned want = mask;
            mask = 0;
            if (want & 0x80000u) {
                const unsigned both = want | 0x20000u, one = (want & ~0x80000u) | 0x20000u;
                if (both != want && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(both)) >= 0) mask = both;
                else if (sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(one)) >= 0) mask = one;
            }
        }
        int prio = 160;
        if (const char* p = std::getenv("B3NATIVE_MPEG_PREWARM_PRIO"); p && *p) prio = std::atoi(p);
        if (prio < 64 || prio > 191 || sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio) < 0) prio = -1;
        b3live::thread_label("mpegwarm");
        char ctext[16];
        std::printf("[mpeg2] AUDIO D1 MPEG_PREWARM (B3NATIVE_MPEG_PREWARM 1): the first-use checks on their own thread: core %s, priority %d\n",
                    b3live::core_text(mask, ctext), prio);
#else
        std::printf("[mpeg2] AUDIO D1 MPEG_PREWARM (B3NATIVE_MPEG_PREWARM 1): the first-use checks on their own thread\n");
#endif
        std::fflush(stdout);
        try {
            mpeg2_prewarm_work();
        } catch (const std::bad_alloc&) {   // the checks are made again on first use
            movie_oom("AUDIO D1 prewarm thread");
        }
    }).detach();
}

// ---- the decode-ahead worker
namespace {
void (*g_worker_init)() = nullptr;
}  // namespace

void Mpeg2Decoder::Ahead::start(int lead_pictures) {
    lead = lead_pictures;
    enabled = true;
    th = std::thread([this] { run(); });
}
void Mpeg2Decoder::Ahead::stop() {
    {
        std::lock_guard<std::mutex> l(mu);
        quit = true;
    }
    cv_w.notify_all();
    cv_r.notify_all();
    if (th.joinable()) th.join();
}
void Mpeg2Decoder::Ahead::off(const char* why) {
    if (enabled) { ++st.off; st.why = why; }
    enabled = false;
    recs.clear();
    pub_wait.clear();
    store.clear();
    cv_w.notify_all();
}
void Mpeg2Decoder::Ahead::restart() {
    std::lock_guard<std::mutex> l(mu);
    ++gen;
    recs.clear();
    pub_wait.clear();
    store.clear();
    put_end = fed = cursor = 0;
    stopped = false;
    enabled = lead > 0;
    oom.store(false);   // the next movie tries again
    cv_w.notify_all();
}
void Mpeg2Decoder::Ahead::trim() {
    const std::uint64_t keep = enabled ? std::min(fed, cursor) : put_end;
    while (!store.empty() && store.front().at + store.front().bytes.size() <= keep) store.pop_front();
}
void Mpeg2Decoder::Ahead::put(const std::uint8_t* d, std::size_t n) {
    std::lock_guard<std::mutex> l(mu);
    if (enabled && !stopped && n) store.push_back(Chunk{put_end, std::vector<std::uint8_t>(d, d + n)});
    put_end += n;
    trim();
    cv_w.notify_all();
}
void Mpeg2Decoder::Ahead::feed_check(const std::uint8_t* d, std::size_t n) {
    std::lock_guard<std::mutex> l(mu);
    const std::uint64_t from = fed;
    fed += n;
    if (!enabled) return;
    // the bytes the worker's pictures may come from: all of them while it runs; once it stopped, those it took
    const std::uint64_t to = stopped ? std::min(fed, cursor) : fed;
    if (!stopped && fed > put_end) { ++st.mismatch; off("bytes fed that were never put"); return; }
    std::uint64_t at = from;
    for (const Chunk& c : store) {
        if (at >= to) break;
        const std::uint64_t c_end = c.at + c.bytes.size();
        if (c_end <= at) continue;
        if (c.at > at) break;   // a gap (cannot happen: the chunks are contiguous)
        const std::uint64_t k = std::min(to, c_end) - at;
        if (std::memcmp(c.bytes.data() + (at - c.at), d + (at - from), std::size_t(k)) != 0) {
            ++st.mismatch;
            off("the bytes fed differ from the bytes put");
            return;
        }
        at += k;
    }
    if (at < to) { ++st.mismatch; off("bytes fed no longer held"); return; }
    trim();
}
void Mpeg2Decoder::Ahead::drop_unfed() {
    std::lock_guard<std::mutex> l(mu);
    if (put_end == fed) return;
    if (fed == 0) {   // nothing of this stream decoded yet: the worker starts again on what comes next
        ++gen;
        recs.clear();
        pub_wait.clear();
        store.clear();
        put_end = cursor = 0;
        stopped = false;
        cv_w.notify_all();
        return;
    }
    if (!enabled || stopped) { put_end = fed; return; }
    if (cursor > fed) { off("a ring reset dropped bytes the worker had taken"); put_end = fed; return; }
    while (!store.empty() && store.back().at >= fed) store.pop_back();
    if (!store.empty() && store.back().at + store.back().bytes.size() > fed) store.back().bytes.resize(std::size_t(fed - store.back().at));
    put_end = fed;
}
std::shared_ptr<Frame> Mpeg2Decoder::Ahead::take(std::uint64_t s, std::uint64_t e, int pct, int tref) {
    std::unique_lock<std::mutex> l(mu);
    if (!enabled) { ++st.in_place; return nullptr; }
    const auto t0 = std::chrono::steady_clock::now();
    const bool ready = !recs.empty();
    const bool got = cv_r.wait_for(l, std::chrono::seconds(5), [&] { return !recs.empty() || stopped || !enabled || quit; });
    if (!ready) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++st.waits;
        st.wait_ms += ms;
        st.wait_max_ms = std::max(st.wait_max_ms, ms);
        if (b3live::game_waits::on()) b3live::game_waits::add_movie(std::uint64_t(ms * 1e6));   // MENU-30 M2 (wall only)
    }
    if (!got) { off("the worker gave no picture for 5 s"); ++st.in_place; return nullptr; }
    if (recs.empty()) { ++st.in_place; return nullptr; }   // the worker stopped (a failure, the stream's end) or off
    Rec& r = recs.front();
    if (r.s != s || r.e != e || r.pct != pct || r.tref != tref) {
        ++st.mismatch;
        off("the worker's picture was another unit");
        ++st.in_place;
        return nullptr;
    }
    std::shared_ptr<Frame> f = std::move(r.f);
    recs.pop_front();
    ++st.taken;
    cv_w.notify_all();   // room for one more
    return f;
}
bool Mpeg2Decoder::Ahead::gate(std::uint64_t g) {
    std::unique_lock<std::mutex> l(mu);
    cv_w.wait(l, [&] { return quit || g != gen || !enabled || recs.size() + pub_wait.size() < std::size_t(lead); });
    return !(quit || g != gen || !enabled);
}
void Mpeg2Decoder::Ahead::publish(std::uint64_t g, Rec&& r, const Times& t) {
    std::lock_guard<std::mutex> l(mu);
    account(t);
    if (g != gen || !enabled) return;
    recs.push_back(std::move(r));
    cv_r.notify_all();
}
void Mpeg2Decoder::Ahead::publish_seq(std::uint64_t g, std::uint64_t seq, Rec&& r, const Times& t, bool fail) {
    std::lock_guard<std::mutex> l(mu);
    if (!fail) account(t);
    if (g != gen || !enabled) return;
    if (seq != pub_next) {   // an earlier picture still on its way: this one waits for it
        pub_wait[seq] = Held{std::move(r), fail};
        st.w_bpar_held_max = std::max<std::uint64_t>(st.w_bpar_held_max, pub_wait.size());
        return;
    }
    if (fail) { off("FE-11: the B helper could not decode a picture"); return; }
    recs.push_back(std::move(r));
    ++pub_next;
    for (auto it = pub_wait.find(pub_next); it != pub_wait.end(); it = pub_wait.find(pub_next)) {
        if (it->second.fail) { off("FE-11: the B helper could not decode a picture"); return; }
        recs.push_back(std::move(it->second.r));
        pub_wait.erase(it);
        ++pub_next;
    }
    cv_r.notify_all();
}
void Mpeg2Decoder::Ahead::account(const Times& t) {
    ++st.w_pictures;
    st.w_decode_ms += t.decode_ms;
    st.w_strips_ms += t.strips_ms;
    st.w_pooled = t.pooled;
    st.w_fresh = t.fresh;
    if (t.split) {
        ++st.w_split;
        st.w_split_decode_ms += t.decode_ms;
        st.w_split_wait_ms += t.split_wait;
        st.w_split_recon_ms += t.split_recon;
        st.w_split_strips_ms += t.strips_ms;
    }
    if (t.linear) ++st.w_linear;
    if (t.mapped) {
        ++st.w_mapped;
        st.w_clean_ms += t.clean_ms;
    }
    if (t.fill) {
        ++st.w_fill;
        st.w_fill_ms += t.fill_ms;
    }
    if (t.pipe) {
        ++st.w_pipe;
        st.w_pipe_wait_ms += t.pipe_wait_ms;
        st.w_pipe_strips_ms += t.strips_ms;
    }
    if (t.fill_regs) ++st.w_fill_regs;
    if (t.bpar) {
        ++st.w_bpar;
        st.w_bpar_decode_ms += t.decode_ms;
        st.w_bpar_conv_ms += t.strips_ms;
    }
    if (t.b_self) ++st.w_bpar_self;
    st.w_gate_ms += t.gate_ms;
    if (t.cpu_decode_ms >= 0) {   // B3NATIVE_MPEG_STAGES_CPU
        ++st.w_cpu_pictures;
        st.w_cpu_decode_ms += t.cpu_decode_ms;
        st.w_cpu_wall_decode_ms += t.decode_ms;
    }
    if (t.cpu_strips_ms >= 0) {
        st.w_cpu_strips_ms += t.cpu_strips_ms;
        st.w_cpu_wall_strips_ms += t.strips_ms;
    }
    if (t.cpu_cv[0] >= 0 && (t.pipe || t.bpar)) {   // B3NATIVE_MPEG_STAGES_CPU: Pipe::convert's parts
        const int k = t.bpar ? 1 : 0;
        ++st.w_cv_pictures[k];
        for (int p = 0; p < 5; ++p) st.w_cv_cpu_ms[k][p] += t.cpu_cv[p];
        st.w_cv_wall_ms[k] += t.strips_ms;
    }
    if (t.cpu_bdecode_ms >= 0) st.w_bpar_cpu_decode_ms += t.cpu_bdecode_ms;
    st.w_edge = g_edge.load(std::memory_order_relaxed);
    if (t.staged) {
        ++st.s_pictures;
        st.s_decode_ms += t.decode_ms;
        st.s_coef_ms += t.coef;
        st.s_idct_ms += t.idct;
        st.s_pred_ms += t.pred;
        st.s_store_ms += t.store;
        st.s_reads += t.reads;
        st.s_clock_ms += t.clock;
        st.s_period = std::uint64_t(t.period);
    }
}
void Mpeg2Decoder::Ahead::run() {
    if (g_worker_init) g_worker_init();
    // made with the first decoder (B3NATIVE_MPEG_PIPE), stopped when this returns (after the decoder: declared first)
    std::vector<std::unique_ptr<BPar>> bpar;   // made with the first decoder (B3NATIVE_MPEG_BPAR, with the pipeline)
    std::unique_ptr<Pipe> pipe;
    std::unique_ptr<Split> split;   // made with the first decoder (B3NATIVE_MPEG_SPLIT), stopped when this returns
    std::unique_ptr<Impl> d;
    std::string err;
    std::uint64_t decoded = 0, mine = ~std::uint64_t{0};
    std::vector<std::uint8_t> tmp;
    std::unique_lock<std::mutex> l(mu);
    for (;;) {
        // the worker's waits for input bytes (running, its stream not stopped, every byte put already taken: the game's
        // feed is behind, not the decode), counted and timed beside the gate's (lead full)
        if (!quit && mine == gen && enabled && !stopped && cursor >= put_end) {
            const Clock::time_point tw = Clock::now();
            cv_w.wait(l, [&] { return quit || mine != gen || (enabled && !stopped && cursor < put_end); });
            if (!quit && mine == gen) {   // only a wait that ended with more bytes of the same stream
                ++st.w_input_waits;
                st.w_input_wait_ms += ms_since(tw);
            }
        }
        cv_w.wait(l, [&] { return quit || mine != gen || (enabled && !stopped && cursor < put_end); });
        if (quit) return;
        // an allocation failure here (a new decoder, the bytes taken, the decode) drops the stream
        try {
            if (mine != gen) {   // a new stream: a new decoder
                mine = gen;
                l.unlock();
                for (auto& h : bpar) h->drain();   // the old stream's B pictures on the helpers done
                if (pipe) pipe->drain();   // the old stream's last picture handed over (its generation: dropped)
                d.reset();
                err.clear();
                d = std::make_unique<Impl>();
                d->err = &err;
                d->decoded = &decoded;
                d->spec = this;
                d->spec_gen = mine;
                if (nostrips) d->frame_cap = 16;   // MPEG D2
                if (d->fe6 && split_on()) {
                    if (!split) split = std::make_unique<Split>();
                    d->split = split.get();
                }
                if (pipe_on()) {
                    if (!pipe) pipe = std::make_unique<Pipe>(this);
                    d->pipe = pipe.get();
                    while (int(bpar.size()) < bpar_n()) bpar.push_back(std::make_unique<BPar>(this));
                    for (auto& h : bpar) d->bpars.push_back(h.get());
                }
                l.lock();
                pub_next = 0;   // the new decoder's pictures from 0
                pub_wait.clear();
                continue;
            }
            const Chunk* c = nullptr;
            for (const Chunk& k : store)
                if (k.at <= cursor && cursor < k.at + k.bytes.size()) { c = &k; break; }
            if (!c) { off("the worker's next bytes no longer held"); continue; }
            tmp.assign(c->bytes.begin() + std::ptrdiff_t(cursor - c->at), c->bytes.end());
            cursor = c->at + c->bytes.size();
            trim();
            l.unlock();
            d->buf.insert(d->buf.end(), tmp.begin(), tmp.end());
            d->pump();
            const bool split_oom = split && split->oom.exchange(false);   // a reconstruction job failed to allocate
            const bool done = d->failed() || d->ended || split_oom;
            if (done) for (auto& h : bpar) h->drain();   // the helpers' B pictures too
            if (done && pipe) pipe->drain();   // every picture decoded handed over before the worker counts as stopped
            l.lock();
            if (split_oom) {
                oom.store(true);
                off("OWN-A1: a movie thread's allocation failed");
            }
            if (done && mine == gen) { stopped = true; cv_r.notify_all(); }
        } catch (const std::bad_alloc&) {
            if (l.owns_lock()) l.unlock();
            movie_oom("FE-1 worker");
            if (split) split->drain();
            for (auto& h : bpar) h->drain();
            if (pipe) pipe->drain();
            d.reset();
            l.lock();
            oom.store(true);
            off("OWN-A1: the worker's allocation failed");
            stopped = true;
            cv_r.notify_all();
        }
    }
}

void mpeg2_strips(const std::uint8_t* y, const std::uint8_t* cb, const std::uint8_t* cr, int width, int dw, int dh,
                  std::uint32_t n, std::uint8_t* out) {
    strips_range(y, cb, cr, width, dw, dh, n, 0, n, out, nullptr);
}

Mpeg2Decoder::Mpeg2Decoder() : m_(std::make_unique<Impl>()) { m_->err = &error_; m_->decoded = &decoded_; }
Mpeg2Decoder::~Mpeg2Decoder() {
    if (ahead_) ahead_->stop();
}

void Mpeg2Decoder::set_ahead(int lead, bool planes, int nostrips) {
    m_->planes = planes;
    if (lead <= 0 || ahead_) return;
    ahead_ = std::make_unique<Ahead>();
    ahead_->planes = planes;
    ahead_->nostrips = std::clamp(nostrips, 0, 2);   // MPEG D2
    if (ahead_->nostrips) g_ns_mode.store(ahead_->nostrips, std::memory_order_relaxed);
    ahead_->start(lead);
    m_->ahead = ahead_.get();
}
void Mpeg2Decoder::put(const std::uint8_t* data, std::size_t n) {
    if (ahead_) ahead_->put(data, n);
}
void Mpeg2Decoder::drop_unfed() {
    if (ahead_) ahead_->drop_unfed();
}
Mpeg2Decoder::AheadStats Mpeg2Decoder::ahead_stats() const {
    if (!ahead_) return AheadStats{};
    std::lock_guard<std::mutex> l(ahead_->mu);
    return ahead_->st;
}
void Mpeg2Decoder::set_worker_init(void (*fn)()) { g_worker_init = fn; }
void Mpeg2Decoder::set_split_init(void (*init)(), void (*tick)()) { g_split_init = init; g_split_tick = tick; }
void Mpeg2Decoder::set_split_boost(void (*boost)(int)) { g_split_boost = boost; }
void Mpeg2Decoder::set_pipe_init(void (*init)(), void (*tick)()) { g_pipe_init = init; g_pipe_tick = tick; }
void Mpeg2Decoder::set_bpar_init(void (*init)()) { g_bpar_init = init; }
void Mpeg2Decoder::set_bench_stage(int stage) { m_->bench_stage = std::clamp(stage, 0, 3); m_->bench = true; }

// ---- the stage bench (mpeg2_decoder.h mpeg2_bench; B3NATIVE_MPEG_BENCH)
std::size_t mpeg2_bench_cut(const std::uint8_t* es, std::size_t bytes, int pictures) {
    int seen = 0;
    for (std::size_t k = 0; k + 3 < bytes; ++k)
        if (es[k] == 0 && es[k + 1] == 0 && es[k + 2] == 1 && es[k + 3] == 0x00) {   // a picture start code
            if (seen == pictures) return k;
            ++seen;
        }
    return 0;
}

namespace {
constexpr int kBenchLevels = 6;
constexpr const char* kBenchName[kBenchLevels] = {"parse", "+IDCT", "+MC", "+store", "+strips", "+linear"};
struct BenchOut {
    int pictures = 0, w = 0, h = 0;
    std::uint64_t decoded = 0;
    std::uint64_t h_planes = 0, h_strips = 0, h_linear = 0;
    bool failed = false;
    double wall_ms = 0, cpu_ms = 0;
};
inline std::uint64_t bench_fnv(std::uint64_t h, const std::uint8_t* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}
// one level over the stream: a new decoder fed in 64 KB pieces (as feed_from_ring), each picture taken as it comes out
BenchOut bench_level(const std::uint8_t* es, std::size_t bytes, int level, bool hash, std::vector<std::uint8_t>& strips,
                     std::vector<std::uint8_t>& linear) {
    BenchOut o;
    o.h_planes = o.h_strips = o.h_linear = 0xCBF29CE484222325ull;
    const Clock::time_point t0 = Clock::now();
    const double c0 = thread_cpu_ms();
    {
        Mpeg2Decoder dec;
        dec.set_bench_stage(std::min(level, 3));
        Mpeg2Picture p;
        auto drain = [&] {
            while (dec.next_picture(p)) {
                ++o.pictures;
                o.w = p.display_w;
                o.h = p.display_h;
                if (level >= 4) {
                    const int mbw = (p.display_w + 15) / 16, mbh = (p.display_h + 15) / 16;
                    const std::uint32_t n = std::uint32_t(std::max(0, mbw * mbh));
                    const std::size_t csz = std::size_t(std::max(p.width / 2, 0)) * std::size_t(std::max(p.height / 2, 0));
                    if (n == 0 || p.display_w > p.width || p.display_h > p.height ||
                        p.y.size() < std::size_t(p.width) * std::size_t(p.height) || p.cb.size() < csz || p.cr.size() < csz)
                        continue;
                    if (strips.size() < std::size_t(n) * 1024u) strips.resize(std::size_t(n) * 1024u);   // (the first picture)
                    std::uint8_t* lin = nullptr;
                    if (level >= 5) {
                        if (linear.size() < std::size_t(n) * 1024u) linear.resize(std::size_t(n) * 1024u);
                        lin = linear.data();
                    }
                    if (level == 6) {   // no strips
                        linear_range(p.y.data(), p.cb.data(), p.cr.data(), p.width, p.display_w, p.display_h, n, 0, n, lin, nullptr);
                        if (hash) o.h_linear = bench_fnv(o.h_linear, lin, std::size_t(n) * 1024u);
                        continue;
                    }
                    strips_range(p.y.data(), p.cb.data(), p.cr.data(), p.width, p.display_w, p.display_h, n, 0, n, strips.data(), lin);
                    if (hash) {
                        o.h_strips = bench_fnv(o.h_strips, strips.data(), std::size_t(n) * 1024u);
                        if (lin) o.h_linear = bench_fnv(o.h_linear, lin, std::size_t(n) * 1024u);
                    }
                } else if (hash && level == 3) {
                    o.h_planes = bench_fnv(o.h_planes, p.y.data(), p.y.size());
                    o.h_planes = bench_fnv(o.h_planes, p.cb.data(), p.cb.size());
                    o.h_planes = bench_fnv(o.h_planes, p.cr.data(), p.cr.size());
                }
            }
        };
        for (std::size_t off = 0; off < bytes && !dec.failed(); off += 0x10000u) {
            dec.feed(es + off, std::min<std::size_t>(0x10000u, bytes - off));
            drain();
        }
        if (!dec.failed()) {
            dec.finish();
            drain();
        }
        o.failed = dec.failed();
        o.decoded = dec.pictures_decoded();
    }   // (the decoder's pools freed inside the timing: every level the same)
    o.cpu_ms = thread_cpu_ms() - c0;
    o.wall_ms = ms_since(t0);
    return o;
}
// the IDCT replay (IDCT_NOZERO on): the captured blocks through idct_sparse (the scratch zero-filled under the Vita's
// GEN_FLAGS) and idct_sparse_nz, alternating rounds, thread CPU and wall ns a block
inline void replay_idct(int bv, const std::int16_t* c, unsigned rows, unsigned ac, std::int16_t* o) {
    if (bv == 1) mpeg_dsp::idct_sparse_nz(c, rows, ac, o);
    else if (bv == 2) mpeg_dsp::idct_sparse4(c, rows, ac, o);
    else mpeg_dsp::idct_sparse4_nz(c, rows, ac, o);
}
void nozero_replay(const NzCapture& cap, int pictures, const char* what, int bv) {
    const char* const bname = bv == 1 ? "no fill" : bv == 2 ? "IDCT4" : "IDCT4 no fill";
    const std::size_t n = cap.rows.size();
    if (n == 0) {
        std::printf("[mpeg2] MPEG_BENCH %s IDCT replay: no blocks captured (the sparse IDCT off?)\n", what);
        std::fflush(stdout);
        return;
    }
    std::vector<std::int16_t> ring(16 * 64);
    std::uint64_t hz = 0xCBF29CE484222325ull, hn = hz;
    for (std::size_t i = 0; i < n; ++i) {
        mpeg_dsp::idct_sparse(&cap.coef[i * 64], cap.rows[i], cap.ac[i], ring.data());
        hz = bench_fnv(hz, reinterpret_cast<const std::uint8_t*>(ring.data()), 128);
        replay_idct(bv, &cap.coef[i * 64], cap.rows[i], cap.ac[i], ring.data() + 64);
        hn = bench_fnv(hn, reinterpret_cast<const std::uint8_t*>(ring.data() + 64), 128);
    }
    constexpr int kRounds = 4, kPasses = 16;
    double cpu[2] = {}, wall[2] = {};
    for (int round = 0; round < kRounds; ++round)
        for (int v = 0; v < 2; ++v) {
            const int which = (round & 1) ? 1 - v : v;   // (the order alternates: ABBA)
            const Clock::time_point t0 = Clock::now();
            const double c0 = thread_cpu_ms();
            for (int pass = 0; pass < kPasses; ++pass)
                for (std::size_t i = 0; i < n; ++i) {
                    std::int16_t* o = ring.data() + (i & 15u) * 64u;
                    if (which == 0) mpeg_dsp::idct_sparse(&cap.coef[i * 64], cap.rows[i], cap.ac[i], o);
                    else replay_idct(bv, &cap.coef[i * 64], cap.rows[i], cap.ac[i], o);
                }
            cpu[which] += thread_cpu_ms() - c0;
            wall[which] += ms_since(t0);
        }
    int sink = 0;
    for (std::int16_t v : ring) sink += v;
    static volatile int g_sink;
    g_sink = sink;
    const double blocks = double(n) * kRounds * kPasses;
    const double per_pic = pictures > 0 ? double(cap.seen) / double(pictures) : 0.0;
    const double z_cpu = cpu[0] * 1e6 / blocks, nn_cpu = cpu[1] * 1e6 / blocks;
    std::printf("[mpeg2] MPEG_BENCH %s IDCT replay: %zu blocks (every 8th of %llu sparse-IDCT blocks in %d pictures, %.0f a "
                "picture), %d rounds x %d passes; ns a block CPU / wall: zero-filled scratch %.1f / %.1f, %s %.1f / %.1f; "
                "saving %.3f ms CPU a picture; outputs %016llx / %016llx: %s\n",
                what, n, static_cast<unsigned long long>(cap.seen), pictures, per_pic, kRounds, kPasses, z_cpu,
                wall[0] * 1e6 / blocks, bname, nn_cpu, wall[1] * 1e6 / blocks, (z_cpu - nn_cpu) * per_pic / 1e6,
                static_cast<unsigned long long>(hz), static_cast<unsigned long long>(hn), hz == hn ? "the same" : "DIFFER");
    std::fflush(stdout);
}
}  // namespace

void mpeg2_bench(const std::uint8_t* es, std::size_t bytes, int passes, const char* what) {
    passes = std::max(1, passes);
    std::vector<std::uint8_t> strips, linear;
    double sum_wall[kBenchLevels] = {}, sum_cpu[kBenchLevels] = {}, min_cpu[kBenchLevels] = {};
    int pics[kBenchLevels] = {};
    for (int pass = 0; pass < passes; ++pass) {
        BenchOut r[kBenchLevels];
        for (int l = 0; l < kBenchLevels; ++l) r[l] = bench_level(es, bytes, l, false, strips, linear);
        char line[1024];
        int k = std::snprintf(line, sizeof line, "[mpeg2] MPEG_BENCH %s pass %d of %d: %d pictures (%llu decoded, %dx%d, %zu bytes%s); ms a picture "
                              "wall / CPU (the stage's own CPU):", what, pass + 1, passes, r[3].pictures,
                              static_cast<unsigned long long>(r[3].decoded), r[3].w, r[3].h, bytes, r[3].failed ? ", THE DECODE FAILED" : "");
        for (int l = 0; l < kBenchLevels && k > 0 && k < int(sizeof line); ++l) {
            const double n = double(std::max(1, r[l].pictures));
            const double own = (r[l].cpu_ms - (l ? r[l - 1].cpu_ms : 0.0)) / n;
            k += std::snprintf(line + k, sizeof line - std::size_t(k), "%s %s %.2f / %.2f (%.2f)", l ? "," : "", kBenchName[l],
                               r[l].wall_ms / n, r[l].cpu_ms / n, own);
            sum_wall[l] += r[l].wall_ms / n;
            sum_cpu[l] += r[l].cpu_ms / n;
            min_cpu[l] = pass == 0 ? r[l].cpu_ms / n : std::min(min_cpu[l], r[l].cpu_ms / n);
            pics[l] = r[l].pictures;
        }
        std::printf("%s\n", line);
        std::fflush(stdout);
    }
    {
        char line[1024];
        int k = std::snprintf(line, sizeof line, "[mpeg2] MPEG_BENCH %s summary over %d passes: ms a picture, mean wall / mean CPU / least CPU "
                              "(the stage's own mean CPU):", what, passes);
        for (int l = 0; l < kBenchLevels && k > 0 && k < int(sizeof line); ++l)
            k += std::snprintf(line + k, sizeof line - std::size_t(k), "%s %s %.2f / %.2f / %.2f (%.2f)", l ? "," : "", kBenchName[l],
                               sum_wall[l] / passes, sum_cpu[l] / passes, min_cpu[l], (sum_cpu[l] - (l ? sum_cpu[l - 1] : 0.0)) / passes);
        std::printf("%s\n", line);
        std::fflush(stdout);
    }
    // the untimed check pass: the decode's planes, and the strips with and without the linear image
    NzCapture nz_cap;   // the IDCT replay's blocks (IDCT_NOZERO or D4's IDCT4 on; this thread's bench decoders only)
    const bool i4_on = idct4_mode() != 0, nz_on = idct_nozero_mode() != 0;
    const bool nz_replay = nz_on || i4_on;
    const int replay_bv = i4_on ? (nz_on ? 3 : 2) : 1;
    if (nz_replay) {   // (review: reserved once, so the capture never holds a doubled vector at the bench's memory)
        nz_cap.coef.reserve(NzCapture::kCap * 64u);
        nz_cap.rows.reserve(NzCapture::kCap);
        nz_cap.ac.reserve(NzCapture::kCap);
        g_nz_capture = &nz_cap;
    }
    const BenchOut c3 = bench_level(es, bytes, 3, true, strips, linear);
    g_nz_capture = nullptr;
    const BenchOut c4 = bench_level(es, bytes, 4, true, strips, linear);
    const BenchOut c5 = bench_level(es, bytes, 5, true, strips, linear);
    bool same_pics = true;
    for (int l = 0; l < kBenchLevels; ++l) same_pics = same_pics && pics[l] == c3.pictures;
    std::printf("[mpeg2] MPEG_BENCH %s check: planes %016llx (+store), strips %016llx (+strips) %016llx (+linear): %s, linear image "
                "%016llx; pictures %d at every level: %s%s\n",
                what, static_cast<unsigned long long>(c3.h_planes), static_cast<unsigned long long>(c4.h_strips),
                static_cast<unsigned long long>(c5.h_strips), c4.h_strips == c5.h_strips ? "the same" : "DIFFER",
                static_cast<unsigned long long>(c5.h_linear), c3.pictures, same_pics && c4.pictures == c3.pictures && c5.pictures == c3.pictures ? "yes" : "NO",
                c3.failed || c4.failed || c5.failed ? "; THE DECODE FAILED" : "");
    std::fflush(stdout);
    if (nz_replay) nozero_replay(nz_cap, c3.pictures, what, replay_bv);
    // B3NATIVE_MPEG_NOSTRIPS set: +linear (the strips and the linear image) against the linear image alone
    // (linear_range, the worker's conversion with the switch on), alternating (ABBA)
    if (const char* e = std::getenv("B3NATIVE_MPEG_NOSTRIPS"); e && *e && *e != '0') {
        const int rounds = std::max(2, passes);
        double cpu[2] = {}, least[2] = {1e30, 1e30};
        for (int round = 0; round < rounds; ++round)
            for (int v = 0; v < 2; ++v) {
                const int which = (round & 1) ? 1 - v : v;   // 0 +linear, 1 the linear image only
                const BenchOut o = bench_level(es, bytes, which ? 6 : 5, false, strips, linear);
                const double per = o.cpu_ms / double(std::max(1, o.pictures));
                cpu[which] += per;
                least[which] = std::min(least[which], per);
            }
        const BenchOut c6 = bench_level(es, bytes, 6, true, strips, linear);
        std::printf("[mpeg2] MPEG_BENCH %s NOSTRIPS: ms CPU a picture, mean / least of %d runs each: +linear %.2f / %.2f, the linear "
                    "image only %.2f / %.2f: saving %.2f ms (least %.2f); linear image %016llx without the strips, %016llx at +linear: "
                    "%s; pictures %d\n",
                    what, rounds, cpu[0] / rounds, least[0], cpu[1] / rounds, least[1], (cpu[0] - cpu[1]) / rounds, least[0] - least[1],
                    static_cast<unsigned long long>(c6.h_linear), static_cast<unsigned long long>(c5.h_linear),
                    c6.h_linear == c5.h_linear && c6.pictures == c5.pictures ? "the same" : "DIFFER", c6.pictures);
        std::fflush(stdout);
    }
}

void Mpeg2Decoder::feed(const std::uint8_t* data, std::size_t n) {
    DecodePhase phase(m_->bench);
    // a movie thread's allocation failure ends this movie as a decode error does (platform_movie.cpp: "movie3: ... (the
    // movie ends here)"); reset() (the next movie) clears it
    auto dropped = [this] {
        if (error_.empty()) error_ = "OWN-A1: a movie thread could not allocate memory (the movie dropped)";
    };
    if (ahead_ && ahead_->oom.load()) { dropped(); return; }
    if (ahead_) ahead_->feed_check(data, n);   // the worker's bytes are these bytes (else it is off)
    try {
        m_->buf.insert(m_->buf.end(), data, data + n);
        m_->pump();
    } catch (const std::bad_alloc&) {   // the decoder in step (the game thread's) too
        movie_oom("the decoder in step");
        dropped();
        return;
    }
    if (ahead_ && ahead_->oom.load()) dropped();
}
void Mpeg2Decoder::finish() {
    DecodePhase phase(m_->bench);
    m_->eos = true;
    m_->pump();
    if (m_->held) { m_->emit(m_->held); m_->held.reset(); }
    if (ahead_) {   // the stream ends here (the worker read on); nothing more until reset()
        std::lock_guard<std::mutex> l(ahead_->mu);
        ahead_->stopped = true;
        ahead_->recs.clear();
        ahead_->store.clear();
    }
}
bool Mpeg2Decoder::next_picture(Mpeg2Picture& out) {
    if (m_->out.empty()) return false;
    out = std::move(m_->out.front());
    m_->out.pop_front();
    return true;
}
bool Mpeg2Decoder::ended() const { return m_->ended; }
void Mpeg2Decoder::reset() {
    auto err = m_->err; auto dec = m_->decoded;
    const bool planes = m_->planes;
    const int bench_stage = m_->bench_stage;   // MENU-30 P2 (3 outside the bench)
    const bool bench = m_->bench;
    m_ = std::make_unique<Impl>();
    m_->err = err; m_->decoded = dec;
    m_->planes = planes;
    m_->bench_stage = bench_stage;
    m_->bench = bench;
    m_->ahead = ahead_.get();
    error_.clear();
    if (ahead_) ahead_->restart();
}

void Mpeg2Decoder::to_rgba(const Mpeg2Picture& p, std::vector<std::uint8_t>& rgba, int th0, int th1) {
    rgba.assign(std::size_t(std::max(p.display_w, 0)) * std::size_t(std::max(p.display_h, 0)) * 4, 0);
    // only the part the planes hold (a picture made elsewhere may claim a display size past its coded one): the rest
    // stays 0
    const int cw = p.width / 2;
    const int w = std::min(p.display_w, cw * 2), h = std::min(p.display_h, (p.height / 2) * 2);
    const std::size_t csz = std::size_t(std::max(cw, 0)) * std::size_t(std::max(p.height / 2, 0));
    if (w <= 0 || h <= 0 || p.y.size() < std::size_t(p.width) * std::size_t(p.height) || p.cb.size() < csz ||
        p.cr.size() < csz)
        return;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const std::size_t c = std::size_t(y / 2) * std::size_t(cw) + std::size_t(x / 2);
            mpeg_dsp::csc_pixel(p.y[std::size_t(y) * std::size_t(p.width) + std::size_t(x)], mpeg_dsp::csc_chroma(p.cb[c], p.cr[c]), th0, th1,
                                &rgba[(std::size_t(y) * std::size_t(p.display_w) + std::size_t(x)) * 4]);
        }
}

}  // namespace b3native
