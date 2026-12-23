// The native platform's side of RW Audio's IOP executor: RWA's EE library sends SIF command 0 (0x30-byte packets,
// sceSifSendCmd) to RWA.IRX on the IOP
#include "platform.h"
#include "audio_sink.h"
#include "platform_disc.h"
#include "platform_sif.h"
#include "rwa_iop.h"
#include "../audio/b3route.h"
#include "../audio/spu2_mixer_impl.h"
#include "../audio/spu2_mixer_split.h"
#include "../audio/spu2_mixer_rec.h"
#include "../audio/spu2_stub_mixer.h"

#include "b3asset/discfs.h"
#include "b3port/fileio.h"   // UTF-8 paths
#include "b3host/call.h"
#include "b3host/host.h"
#include "b3live/core_mask.h"   // the audio worker's cores
#include "b3live/game_waits.h"  // the join's wait in the crash spans' game-thread meter (B3NATIVE_GAME_WAITS)
#include "b3live/audio_step.h"  // CRASH60-C AUDIO_STEP_JOIN: the guest step's serial (the game view's poll)

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <memory>
#include <string>

#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
extern "C" volatile int b3host_phase;   // src/b3host/hw.cpp: the host phase for the Vita's sampler
namespace {
struct HostPhase {
    int saved;
    explicit HostPhase(int p) : saved(b3host_phase) { b3host_phase = p; }
    ~HostPhase() { b3host_phase = saved; }
};
}  // namespace
#define B3_HOST_PHASE(p) HostPhase host_phase_scope(p)
#else
#include <time.h>
#define B3_HOST_PHASE(p) ((void)0)
#endif

namespace b3native::platform {
namespace {

std::unique_ptr<b3audio::Spu2Mixer> g_mixer;
b3audio::Spu2MixerSplit* g_split = nullptr;   // g_mixer when B3_SPU_SPLIT=1
b3audio::Spu2MixerImpl* g_impl = nullptr;     // g_mixer when it is the one-thread SPU2 mixer
uint64_t g_split_unsafe = 0;                  // the unsafe events reported so far
uint64_t g_split_unsafe_v = 0;                // the VBlank of the last such line (at most one a second)
// since the split's fetch (spu2_mixer_split.h) the state side reads the rings / reverb areas exactly: an unsafe event
// left is a real inexact read (none in K2, now exact)
void note_split_unsafe(uint64_t unsafe, uint64_t vblank) {
    if (unsafe == g_split_unsafe || (g_split_unsafe_v && vblank < g_split_unsafe_v + 60)) return;
    g_split_unsafe = unsafe;
    g_split_unsafe_v = vblank;
    std::fprintf(stderr, "spu2 split: %llu unsafe events (state-only mixer inexact) by VBlank %llu; %llu exact reads from the audio side\n",
                 (unsigned long long)unsafe, (unsigned long long)vblank, (unsigned long long)(g_split ? g_split->fetched() : 0));
}
std::atomic<int> g_sound_original{-1};   // SOUND OUTPUT as last set (-1: not yet; the mixer's own default)
int g_sound_applied = -1;
// sound-RAM uploads take the IRX's time, 0x18C0 bytes less 0x80 a job per channel per IRQ wake-up [docs/audio-irx.md ],
// instead of completing at once.
RwaIopOptions product_rwa_options() {
    RwaIopOptions o{};
    const char* e = std::getenv("B3_RWA_INSTANT_UPLOAD");
    if (!(e && *e && *e != '0')) o.upload_bytes_per_irq = 0x18C0 - 0x80;
    return o;
}
std::unique_ptr<RwaIop> g_rwa;
// IOP / SPU2 time follows virtual EE time continuously, one sample per 6,144 EE cycles (every audio timeline derives
// from the EE cycle counter), from an anchor (the executor's creation)
std::uint64_t g_anchor_cycles = 0, g_anchor_samples = 0;
bool g_anchored = false;   // the anchor is set (the first command; the game thread's)
std::uint64_t sample_now() {   // the IOP sample time of the EE's virtual time now
    const std::uint64_t c = virtual_cycles();
    return g_anchor_samples + (c > g_anchor_cycles ? (c - g_anchor_cycles) / 6144u : 0u);
}
// where a catch-up runs. The clock's time check (the executor's time source) and a VBlank are where the port delivers
// every interrupt, so B3ROUTE's command 6 may be delivered there too (when sif::can_deliver_now).
enum class At { time_check, vblank, row };
bool route_on();
bool route_held();
bool route_deliver(At at, std::uint64_t iop_target);
constexpr std::uint64_t kRouteSlice = 64;   // samples: B3ROUTE's phases are 128 apart (engfix, RoutePlatform below)
void catch_up_to(std::uint64_t t, At at = At::row) {
    const std::uint64_t slice = route_on() ? kRouteSlice : 0x10000000u;
    for (;;) {
        // a held command 6 is answered here, between slices, or the IOP waits at this boundary for a point that can
        // deliver it (the time source is due at once meanwhile)
        if (route_held() && !route_deliver(at, t)) return;
        if (g_rwa->now() >= t) return;
        const std::uint64_t d = t - g_rwa->now();
        g_rwa->advance(static_cast<std::uint32_t>(d > slice ? slice : d));
    }
}
void rwa_catch_up(At at) {
    if (!g_rwa) return;
    // not again from inside the catch-up (B3ROUTE's command-6 handler runs between slices, and its calls reach the
    // clock's time checks) (off)
    static bool busy = false;
    if (busy && route_on()) return;
    const bool was = busy;
    busy = true;
    struct Done { bool was; ~Done() { busy = was; } } done{was};
    B3_HOST_PHASE(5);   // RW Audio's IOP side and the SPU2 mixer, for the Vita's sampler
    catch_up_to(sample_now(), at);
}
std::FILE* rwa_log() {
    static std::FILE* f = [] { const char* e = std::getenv("B3NATIVE_RWA_LOG"); return e && *e ? std::fopen(e, "w") : nullptr; }();
    return f;
}

// N7, B3NATIVE_AUDIO_TIMES=1: the game thread's time in RW Audio's IOP side and the mixer (the command sink, the
// executor's own events, the VBlank hook; lagged: the record, the join, the delivery)
struct AudioTimes {
    bool on = false;   // install_rwa_iop (read there, not at static initialisation -- the Vita sets its env in main)
    std::uint64_t ns = 0, join_ns = 0, calls = 0, sends = 0, t_all = 0, v0 = 0, lagged = 0;
    std::atomic<std::uint64_t> worker_ns{0};   // the lagged IOP's worker in its intervals
    // , B3NATIVE_AUDIO_TIMES=2: the worker's intervals by part (worker_parts): wall, the thread's own run time (the
    // Vita's runClocks: wall less preemption)
    int level = 0;
    std::atomic<std::uint64_t> p_wall{0}, p_run{0}, p_state{0}, p_audio{0}, p_idle{0}, p_jobs{0}, p_sends{0}, p_state_calls{0}, p_audio_calls{0};
    // one stdout line "audio worker parts 3" with level 2's
    std::atomic<std::uint64_t> p_catch{0}, p_cmd{0}, p_read{0}, p_file{0}, p_file_n{0}, p_file_bytes{0}, p_voices{0}, p_post{0},
        p_vsamples{0}, p_ablocks{0};
    std::atomic<bool> p_threaded{false};   // the audio side on a worker of its own (B3NATIVE_AUDIOFAST=2)
    std::atomic<std::uint64_t> p_hist[9] = {}, p_asamples{0}, p_sblk{0}, p_sone{0}, p_sundo{0};
    static std::uint64_t now_ns() {
#if defined(__vita__)
        return static_cast<std::uint64_t>(sceKernelGetProcessTimeWide()) * 1000u;
#else
        timespec ts;
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000u + static_cast<std::uint64_t>(ts.tv_nsec);
#endif
    }
    static std::uint64_t wall_ns() {
#if defined(__vita__)
        return static_cast<std::uint64_t>(sceKernelGetProcessTimeWide()) * 1000u;
#else
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000u + static_cast<std::uint64_t>(ts.tv_nsec);
#endif
    }
    void vblank(std::uint64_t v) {   // the game thread, once a VBlank
        if (!on) return;
        const std::uint64_t t = now_ns();
        if (v0 == 0) { v0 = v; t_all = t; ns = join_ns = calls = sends = lagged = 0; worker_ns = 0; return; }
        if (v - v0 < 600) return;
        const double n = static_cast<double>(v - v0);
        std::fprintf(stderr, "audio times: VBlanks %llu-%llu (%llu lagged): game thread %.3f ms a VBlank in audio (join wait %.3f "
                             "wall; %.1f spans, %.1f commands a VBlank) of %.3f ms a VBlank in all; the worker %.3f ms a VBlank\n",
                     (unsigned long long)v0, (unsigned long long)v, (unsigned long long)lagged, ns / n / 1e6, join_ns / n / 1e6,
                     calls / n, sends / n, (t - t_all) / n / 1e6, worker_ns.exchange(0) / n / 1e6);
        if (level >= 2) parts_line(n);
        ns = join_ns = calls = sends = lagged = 0;
        v0 = v;
        t_all = t;
    }
    void parts_line(double n) {   // the game thread, with the line above
        const double wall = p_wall.exchange(0) / n / 1e6, run = p_run.exchange(0) / n / 1e6, st = p_state.exchange(0) / n / 1e6,
                     au = p_audio.exchange(0) / n / 1e6, idle = p_idle.exchange(0) / n / 1e6;
        const std::uint64_t jobs = p_jobs.exchange(0), sends_n = p_sends.exchange(0), sc = p_state_calls.exchange(0), ac = p_audio_calls.exchange(0);
        std::uint64_t h[9], blocks = 0;
        for (int i = 0; i < 9; ++i) blocks += (h[i] = p_hist[i].exchange(0));
        const std::uint64_t samples = p_asamples.exchange(0), sblk = p_sblk.exchange(0), sone = p_sone.exchange(0), sundo = p_sundo.exchange(0);
        std::uint64_t below = 0;
        unsigned med = 0;   // the median block's length bucket (by blocks)
        for (unsigned i = 0; i < 9; ++i) {
            below += h[i];
            if (2 * below >= blocks) { med = i; break; }
        }
        const double long_share = samples ? 100.0 * (double(h[7]) * 128.0 + double(h[8]) * 256.0) / double(samples) : 0.0;   // (a lower bound)
        std::fprintf(stderr, "audio worker parts (PL-1, B3NATIVE_AUDIO_TIMES=2), a VBlank: wall %.3f ms (runClocks %.3f), state side %.3f ms "
                             "(%.1f runs), audio side %.3f ms (%.1f catch-ups), executor + copies %.3f ms, idle wait %.3f ms; %.1f intervals, "
                             "%.1f commands; audio blocks %.1f a VBlank, %.1f samples each (median %u-%u; by length 1/2/4/8/16/32/64/"
                             "128/256: %llu %llu %llu %llu %llu %llu %llu %llu %llu; >= %.0f%% of samples in blocks >= 128); state side %.1f "
                             "blocks, %.1f samples one by one, %.2f undos a VBlank\n",
                     wall, run, st, sc / n, au, ac / n, wall - st - au, idle, jobs / n, sends_n / n, blocks / n,
                     blocks ? double(samples) / double(blocks) : 0.0, 1u << med, (2u << med) - 1u, (unsigned long long)h[0],
                     (unsigned long long)h[1], (unsigned long long)h[2], (unsigned long long)h[3], (unsigned long long)h[4],
                     (unsigned long long)h[5], (unsigned long long)h[6], (unsigned long long)h[7], (unsigned long long)h[8], long_share,
                     sblk / n, sone / n, sundo / n);
        if (level >= 3) parts3_line(n, wall, st, au, samples);
    }
    void parts3_line(double n, double wall, double st, double au, std::uint64_t samples) {
        const double c = p_catch.exchange(0) / n / 1e6, m = p_cmd.exchange(0) / n / 1e6, rd = p_read.exchange(0) / n / 1e6,
                     f = p_file.exchange(0) / n / 1e6, vo = p_voices.exchange(0) / n / 1e6, po = p_post.exchange(0) / n / 1e6;
        const std::uint64_t fn = p_file_n.exchange(0), fb = p_file_bytes.exchange(0), vs = p_vsamples.exchange(0), ab = p_ablocks.exchange(0);
        const double exec = std::max(0.0, c + m + rd - st - au - f);
        std::printf("[b3native] RACE-60 audio worker parts 3 (B3NATIVE_AUDIO_TIMES=3), a VBlank: wall %.3f ms = catch-ups %.3f + commands "
                    "%.3f + output reads %.3f + the rest %.3f; in them: state side %.3f, audio side %.3f (%s: voices %.3f ms, %.1f active "
                    "voice-samples = %.2f voices a sample, %.1f ns each; per-core mixing + reverb %.3f ms; %.1f blocks), disc reads (the "
                    "streams) %.3f ms (%.2f reads, %.1f KB), the executor's own %.3f ms (catch-ups + commands + reads - state - audio - "
                    "disc)\n",
                    wall, c, m, rd, std::max(0.0, wall - c - m - rd), st, au, p_threaded.load() ? "threaded, its parts not seen" : "this thread",
                    vo, vs / n, samples ? double(vs) / double(samples) : 0.0, vs ? vo * n * 1e6 / double(vs) : 0.0, po, ab / n, f, fn / n,
                    fb / n / 1024.0, exec);
        std::fflush(stdout);
    }
};
AudioTimes g_times;
struct AudioSpan {   // one game-thread span in audio
    std::uint64_t t0 = 0;
    AudioSpan() { if (g_times.on) { t0 = AudioTimes::now_ns(); ++g_times.calls; } }
    ~AudioSpan() { if (g_times.on) g_times.ns += AudioTimes::now_ns() - t0; }
};

// ---- the lagged IOP's interval jobs
struct AsyncSend {   // a command as the game thread recorded it
    std::uint64_t t = 0;   // its sample time
    std::uint32_t pkt[12] = {};
    std::vector<std::uint8_t> data;   // its SIF DMA bytes (read from the EE at the send)
    std::uint32_t src_ee = 0, dst = 0, size = 0;
    std::uint64_t poll = 0, vblank = 0, cycles = 0;   // for B3NATIVE_RWA_LOG
};
struct AsyncEffect {   // an IOP -> EE event, in the executor's order
    bool reply = false;
    std::uint32_t addr = 0;            // write_ee
    std::vector<std::uint8_t> bytes;   // write_ee
    std::uint32_t pkt[12] = {};        // reply
    std::uint64_t t = 0;               // the IOP time (the log)
};
struct AsyncJob {
    std::vector<AsyncSend> sends;
    std::uint64_t target = 0;   // the interval's end (the VBlank's sample time)
    std::uint64_t vblank = 0;
    std::vector<AsyncEffect> effects;
    std::vector<std::int16_t> audio;   // L, R
    std::uint64_t unsafe = 0;          // the split mixer's unsafe events at the interval's end
    std::uint64_t step = 0;            // CRASH60-C AUDIO_STEP_JOIN: b3live::g_audio_step when handed over
    void clear() {
        sends.clear();
        effects.clear();
        audio.clear();
    }
    void clear_fx() {   // the effects delivered, the sound later
        sends.clear();
        effects.clear();
    }
};

struct Platform final : RwaIopPlatform {
    AsyncJob* job = nullptr;              // the worker's interval (EE writes and replies recorded)
    const AsyncSend* staged = nullptr;    // the command being sent (its SIF DMA bytes)
    void read_ee(std::uint32_t a, void* dst, std::uint32_t n) override {
        if (staged) {   // the bytes the game thread read at the send (RwaIop::send_cmd's only EE read)
            if (n != staged->data.size() || a != staged->src_ee)
                b3host::fatal("platform_rwa: the lagged IOP read EE memory other than a command's SIF DMA bytes");
            std::memcpy(dst, staged->data.data(), n);
            return;
        }
        std::memcpy(dst, b3host::host_pointer(a & 0x1FFFFFFFu, n), n);
        std::memcpy(dst, b3host::host_pointer_checked(a & 0x1FFFFFFFu, n), n);
    }
    void write_ee(std::uint32_t a, const void* src, std::uint32_t n) override {
        if (job) {
            AsyncEffect e;
            e.addr = a;
            e.bytes.assign(static_cast<const std::uint8_t*>(src), static_cast<const std::uint8_t*>(src) + n);
            e.t = g_rwa ? g_rwa->now() : 0;
            job->effects.push_back(std::move(e));
            return;
        }
        if (n == 0x680u)
            if (std::FILE* f = rwa_log()) {   // the 0x14 reply area (the siflog's A lines)
                std::fprintf(f, "A %llu ", (unsigned long long)log_poll);
                for (std::uint32_t k = 0; k < n; ++k) std::fprintf(f, "%02x", static_cast<const std::uint8_t*>(src)[k]);
                std::fprintf(f, "\n");
            }
        std::memcpy(b3host::host_pointer_checked(a & 0x1FFFFFFFu, n), src, n);
    }
    void reply(const std::uint32_t packet[12]) override {
        if (job) {
            AsyncEffect e;
            e.reply = true;
            std::memcpy(e.pkt, packet, sizeof e.pkt);
            e.t = g_rwa ? g_rwa->now() : 0;
            job->effects.push_back(std::move(e));
            return;
        }
        if (std::FILE* f = rwa_log())   // v= VBlank, c= virtual EE cycles (as the siflog's c=)
            std::fprintf(f, "U %llu %x %x %x t=%llu v=%llu c=%llu\n", (unsigned long long)log_poll, packet[4], packet[9], packet[10],
                         (unsigned long long)(g_rwa ? g_rwa->now() : 0), (unsigned long long)kernel().vblanks,
                         (unsigned long long)virtual_cycles());
        sif::queue_cmd_reply(1, packet, 0x30);
    }
    // the executor's handles are > 0; the disc's from 0
    int file_open(const char* name) override {
        const int h = disc::open(name);
        return h < 0 ? -1 : h + 1;
    }
    int file_read(int h, void* dst, std::uint32_t n) override {
        if (job && g_times.level >= 3) {   // the worker's stream reads
            const std::uint64_t t0 = AudioTimes::wall_ns();
            const int r = static_cast<int>(disc::read(h - 1, dst, n));
            g_times.p_file += AudioTimes::wall_ns() - t0;
            ++g_times.p_file_n;
            if (r > 0) g_times.p_file_bytes += std::uint64_t(r);
            return r;
        }
        return static_cast<int>(disc::read(h - 1, dst, n));
    }
    int file_seek(int h, std::uint32_t pos) override { return disc::seek(h - 1, pos, 0) < 0 ? -1 : 0; }
    void file_close(int h) override { disc::close(h - 1); }
};

Platform g_platform;
b3audio::AudioSink* g_sink = nullptr;

// B3ROUTE.IRX, Criterion's distortion router (docs/audio-b3route.md, src/audio/b3route.h), beside the executor as on a
// PS2 (loaded right after RWA.IRX).
constexpr std::uint64_t kRouteMaxWait = 800;   // samples (a VBlank): past it, the command is queued and the IOP goes on
struct RoutePlatform final : B3RoutePlatform {
    void write_ee(std::uint32_t a, const void* src, std::uint32_t n) override { b3host::copy_to_guest(a, src, n); }
    void send_cmd(const std::uint32_t* packet, std::uint32_t size) override {
        if (held) late();   // two sends with no catch-up boundary between them (cannot happen with 64-sample slices)
        std::memcpy(pkt, packet, std::min<std::uint32_t>(size, sizeof pkt));
        pkt_size = std::min<std::uint32_t>(size, sizeof pkt);
        held = true;
    }
    // libsif's dispatch of the command, in interrupt context: now, at a point that delivers interrupts (no handler
    // registered, or the channel closed: queued, and dropped there with a note)
    bool deliver(At at, std::uint64_t iop_target) {
        if (at != At::row && sif::can_deliver_now() && b3host::host_thread()->bounce_n == 0) {
            held = false;
            ++(at == At::vblank ? stats.at_vblank : stats.at_time_check);
            if (!sif::deliver_cmd_now(6, pkt, pkt_size)) sif::queue_cmd_reply(6, pkt, pkt_size);
            return true;
        }
        const std::uint64_t wait = iop_target > g_rwa->now() ? iop_target - g_rwa->now() : 0;
        if (wait > stats.max_wait) stats.max_wait = wait;
        if (wait <= kRouteMaxWait) {
            ++(at == At::row ? stats.waits_row : stats.waits_point);
            return false;
        }
        late();
        return true;
    }
    void late() {   // the old way (engpan): at the next safe point, after the IOP has gone on (a repeated frame)
        held = false;
        ++stats.late;
        sif::queue_cmd_reply(6, pkt, pkt_size);
    }
    std::uint32_t pkt[8] = {};
    std::uint32_t pkt_size = 0;
    bool held = false;
    struct {   // printed with B3_B3ROUTE_STATS=1 (print_route_stats)
        std::uint64_t at_time_check = 0, at_vblank = 0, waits_point = 0, waits_row = 0, late = 0, max_wait = 0;
    } stats;
};
RoutePlatform g_route_platform;
std::unique_ptr<B3Route> g_route;
std::vector<std::vector<std::uint8_t>> g_route_early;   // command lists sent before the executor exists
// B3_B3ROUTE=1 turns it on (the synchronous IOP only)
bool route_enabled() {
    static const bool on = [] { const char* e = std::getenv("B3_B3ROUTE"); return e && *e == '1'; }();
    return on;
}
bool route_on() { return g_route != nullptr; }
bool route_held() { return g_route_platform.held; }
bool route_deliver(At at, std::uint64_t iop_target) { return g_route_platform.deliver(at, iop_target); }
void route_call(const std::uint8_t* list, std::uint32_t bytes) {
    g_route->call(B3Route::kRpcId, list, bytes, nullptr, 0);
}
// B3_B3ROUTE_STATS=1 prints the module's counts and where command 6 was delivered, at exit (stderr)
void print_route_stats() {
    if (!g_route) return;
    const B3RouteStats& r = g_route->stats();
    const auto& p = g_route_platform.stats;
    std::fprintf(stderr,
                 "B3ROUTE sends %llu ee_dmas %llu writes %llu fresh %llu stale %llu skipped_busy %llu | command 6 "
                 "delivered at time checks %llu, VBlanks %llu; waits at a point %llu, in a row %llu; late %llu; max "
                 "wait %llu samples\n",
                 (unsigned long long)r.sends, (unsigned long long)r.ee_dmas, (unsigned long long)r.writes,
                 (unsigned long long)r.writes_fresh, (unsigned long long)r.writes_stale,
                 (unsigned long long)r.skipped_busy, (unsigned long long)p.at_time_check,
                 (unsigned long long)p.at_vblank, (unsigned long long)p.waits_point, (unsigned long long)p.waits_row,
                 (unsigned long long)p.late, (unsigned long long)p.max_wait);
}
// the executor's creation (its first command): B3ROUTE hooks its SPU2 interrupt, then takes any earlier lists
void create_route() {
    if (!route_enabled() || g_route) return;
    if (const char* e = std::getenv("B3_B3ROUTE_STATS"); e && *e == '1') std::atexit(print_route_stats);
    g_route = std::make_unique<B3Route>(g_route_platform, *g_rwa);
    for (const auto& l : g_route_early) route_call(l.data(), static_cast<std::uint32_t>(l.size()));
    g_route_early.clear();
}
void (*g_music_overlay)(std::int16_t*, std::size_t) = nullptr;   // set_music_overlay

void log_send(const std::uint32_t pkt[12], std::uint64_t poll, std::uint64_t t, std::uint64_t v, std::uint64_t c,
              const std::uint8_t* payload, std::uint32_t payload_size) {
    std::FILE* f = rwa_log();
    if (!f) return;
    std::fprintf(f, "S %llu %x t=%llu v=%llu c=%llu ", (unsigned long long)poll, pkt[4], (unsigned long long)t, (unsigned long long)v, (unsigned long long)c);
    for (int k = 0; k < 12; ++k) std::fprintf(f, "%08x", pkt[k]);
    std::fprintf(f, " ");
    if (payload)
        for (std::uint32_t k = 0; k < payload_size; ++k) std::fprintf(f, "%02x", payload[k]);
    std::fprintf(f, "\n");
}

void push_output(std::int16_t* buf, std::size_t n) {   // the game thread: the mixer's frames to the overlay and the sink
    if (g_music_overlay) g_music_overlay(buf, n);   // the custom soundtrack (custom_music.h); headless too
    if (g_sink) g_sink->push(buf, n);
}

// the lagged IOP's worker and the game thread's side of it. The exact Vita eboot compiles it out (kAsyncBuild: every
// use below is behind it); the PC's exact build keeps it, off unless B3NATIVE_AUDIO_ASYNC is set (the PC proofs).
#if defined(__vita__) && !defined(B3_NATIVE_MODE)
constexpr bool kAsyncBuild = false;
#else
constexpr bool kAsyncBuild = true;
#endif
class AsyncRwa {
public:
    // B3NATIVE_AUDIO_ASYNC: 0 off, 1 from the start, N > 1 from VBlank N (the switch made at that VBlank's hook). The
    // native eboot's stage AUDIO (B3NM_AUDIO) makes 1 the default.
    std::uint64_t from = 0;
    bool active = false;

    void configure() {
        from = []() -> std::uint64_t {
            if (!kAsyncBuild) return std::uint64_t{0};   // native mode only: the exact eboot never lags its IOP
            const char* e = std::getenv("B3NATIVE_AUDIO_ASYNC");
#if defined(B3NM_AUDIO)
            if (!(e && *e)) return std::uint64_t{1};
#endif
            return e && *e ? std::strtoull(e, nullptr, 0) : std::uint64_t{0};
        }();
        sync_ops = parse_sync_ops();
        race_holds = [] {
            const char* e = std::getenv("B3NATIVE_AUDIO_SYNC_RACE");
            if (e && *e) return *e != '0';
#if defined(B3NM_AUDIO)
            return false;
#else
            return true;
#endif
        }();
        lag = [] {
            const char* e = std::getenv("B3NATIVE_AUDIO_LAG");
            if (e && *e >= '1' && *e <= '4') return static_cast<unsigned>(*e - '0');
            const char* h = std::getenv("B3NATIVE_STEP_HZ");
            return h && std::strtoul(h, nullptr, 10) == 30 ? 2u : 1u;
        }();
        step_join = [] { const char* e = std::getenv("B3NATIVE_AUDIO_STEP_JOIN"); return e && *e == '1'; }();
        defer = [] { const char* e = std::getenv("B3NATIVE_AUDIO_DEFER"); return e && *e == '1'; }();
        if (from == 0) return;
        std::string ops;
        for (const SyncOp& s : sync_ops) ops += (ops.empty() ? "" : ",") + hex(s.op) + ":" + std::to_string(s.hold);
        std::printf("rwa: the lagged IOP (N7) armed: from VBlank %llu, lag %u VBlank%s, the plain path for sync ops %s "
                    "(and until the first op 5)%s; state every %u VBlanks; STEP_JOIN %d (B3NATIVE_AUDIO_STEP_JOIN%s)\n",
                    (unsigned long long)from, lag, lag == 1 ? "" : "s", ops.empty() ? "none" : ops.c_str(),
                    race_holds ? "" : ", none in a race (B3NATIVE_AUDIO_SYNC_RACE=0)", kReportEvery, step_join ? 1 : 0,
                    step_join ? ": a VBlank's interval is joined at the first hook of a later guest step, at most lag + 4 pending" : "");
        std::fflush(stdout);
    }

    // the lagged IOP's state in the log (stdout: the Vita's run log keeps it), every kReportEvery VBlanks: the VBlanks
    // lagged and plain, the plain ones by cause. The game thread, once a VBlank hook.
    enum class Plain { kNoExecutor, kBeforeFrom, kBoot, kHold, kStopped, kCount };
    static constexpr unsigned kReportEvery = 600;
    std::uint64_t n_lagged = 0, n_plain[static_cast<int>(Plain::kCount)] = {}, lag_stops = 0, report_v0 = 0;
    void tally_lagged() { ++n_lagged; report(); }
    void tally_plain(Plain why) { ++n_plain[static_cast<int>(why)]; report(); }
    Plain plain_cause() const {   // the plain path at this VBlank: why (start() not taken)
        if (kernel().vblanks < from) return Plain::kBeforeFrom;
        return booted ? Plain::kHold : Plain::kBoot;
    }
    void report() {
        if (from == 0) return;
        const std::uint64_t v = kernel().vblanks;
        if (report_v0 == 0) report_v0 = v;
        if (v - report_v0 < kReportEvery) return;
        std::uint64_t plain = 0;
        for (std::uint64_t n : n_plain) plain += n;
        const auto p = [this](Plain w) { return (unsigned long long)n_plain[static_cast<int>(w)]; };
        std::printf("rwa: VBlanks %llu-%llu: %llu lagged, %llu plain (%llu no executor yet, %llu before VBlank %llu, %llu before "
                    "the first op 5, %llu sync-op holds, %llu stops); %s, %llu starts, %llu stops in all; %llu race sync ops lagged%s",
                    (unsigned long long)report_v0, (unsigned long long)v, (unsigned long long)n_lagged, (unsigned long long)plain,
                    p(Plain::kNoExecutor), p(Plain::kBeforeFrom), (unsigned long long)from, p(Plain::kBoot), p(Plain::kHold),
                    p(Plain::kStopped), active ? "lagged" : "plain", (unsigned long long)lag_starts, (unsigned long long)lag_stops,
                    (unsigned long long)race_ops, in_race ? " (in a race)" : "");
        if (step_join)   // the hooks whose plain join was put off to a later step, and those the cap forced
            std::printf("; STEP_JOIN: %llu joins put off, %llu forced by the cap, %llu pending at most", (unsigned long long)sj_deferred,
                        (unsigned long long)sj_capped, (unsigned long long)sj_max_pending);
        if (defer)   // the worker's two halves, the sound's delay, the game thread's waits for a free slot
            std::printf("; AUDIO_DEFER: worker effects %.1f ms, sound %.1f ms (%llu intervals), sound delivered up to %llu "
                        "VBlanks after its effects, %llu slot waits (%.1f ms)",
                        df_fx_ns.exchange(0) / 1e6, df_au_ns.exchange(0) / 1e6, (unsigned long long)df_au_n.exchange(0),
                        (unsigned long long)df_max_late, (unsigned long long)df_slot_waits, df_slot_ns / 1e6);
        std::printf("\n");
        std::fflush(stdout);
        df_max_late = df_slot_waits = df_slot_ns = 0;
        sj_deferred = sj_capped = sj_max_pending = 0;
        race_ops = 0;
        n_lagged = 0;
        for (std::uint64_t& n : n_plain) n = 0;
        report_v0 = v;
    }
    static std::string hex(std::uint32_t x) {
        char b[16];
        std::snprintf(b, sizeof b, "%x", x);
        return b;
    }

    ~AsyncRwa() {
        if (!started_) return;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this] { return done_ == sent_ && adone_ == done_; });
            stop_ = true;
        }
        cv_.notify_all();
#if defined(__vita__)
        pthread_join(thread_, nullptr);
#else
        thread_.join();
#endif
    }

    // the game thread, at a VBlank hook (the executor at the VBlank's sample time, its output delivered): from now on
    // the worker owns the executor and the mixer
    void start() {
        active = true;
        ++lag_starts;
        if (defer && g_split) g_split->set_deferred(true);   // the audio side's commands queued from here
        if (g_split) g_split->set_phase_marks(false);   // b3host_phase is the game thread's (the Vita's sampler)
        if (g_impl) g_impl->set_phase_marks(false);
        if (verbose() || lag_starts == 1) {   // the first on stdout (the Vita's run log keeps it), the rest stderr
            std::fprintf(lag_starts == 1 ? stdout : stderr, "rwa: the lagged IOP (N7, B3NATIVE_AUDIO_ASYNC): RW Audio's IOP side and the "
                         "SPU2 mixer on a worker, %u VBlank%s behind, from VBlank %llu\n", lag, lag == 1 ? "" : "s",
                         (unsigned long long)kernel().vblanks);
            if (lag_starts == 1) std::fflush(stdout);
        }
        vblank();   // the first interval: nothing to deliver yet, the one just begun handed over (empty)
        tally_lagged();
        if (started_) return;
        started_ = true;
#if defined(__vita__)
        // the Vita: an explicit stack (the executor, the mixer and the disc reads), as platform_threads' host threads
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, std::size_t{512} << 10);
        if (pthread_create(&thread_, &attr, [](void* self) -> void* { static_cast<AsyncRwa*>(self)->worker(); return nullptr; }, this) != 0)
            b3host::fatal("platform_rwa: the lagged IOP's worker thread could not be created");
        pthread_attr_destroy(&attr);
#else
        thread_ = std::thread([this] { worker(); });
#endif
    }
    // the game thread, at a VBlank hook: back to the game thread's executor (the loading phases, below).
    void stop() {
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this] { return done_ == sent_ && adone_ == done_; });
        }
        if (defer) {   // every effect, then every sound, in order
            for (; delivered_ < sent_; ++delivered_) {
                deliver_fx(slot(delivered_));
                slot(delivered_).clear_fx();
            }
            for (; adelivered_ < sent_; ++adelivered_) {
                deliver_audio(slot(adelivered_));
                slot(adelivered_).clear();
            }
        }
        for (; delivered_ < sent_; ++delivered_) {
            deliver(slot(delivered_));
            slot(delivered_).clear();
        }
        adelivered_ = delivered_;
        AsyncJob& f = slot(sent_);
        f.target = sample_now();
        f.vblank = kernel().vblanks;
        run(f, false);   // (its read_output applies the queue first)
        deliver(f);
        f.clear();
        if (g_split) g_split->set_deferred(false);
        active = false;
        ++lag_stops;
        if (g_split) g_split->set_phase_marks(true);
        if (g_impl) g_impl->set_phase_marks(true);
        if (verbose())
            std::fprintf(stderr, "rwa: the lagged IOP off at VBlank %llu (a sound bank or file exchange: the plain path)\n",
                         (unsigned long long)kernel().vblanks);
    }
    // The loading switch. Each round trip to the IOP costs the lagged EE `lag` to `lag` + 1 VBlanks
    struct SyncOp { std::uint32_t op; std::uint64_t hold; };
    std::vector<SyncOp> sync_ops;   // configure()
    static std::vector<SyncOp> parse_sync_ops() {
        std::vector<SyncOp> v;
        const char* e = std::getenv("B3NATIVE_AUDIO_SYNC_OPS");
        if (!(e && *e)) e = "5:120,32:8";
        if (std::strcmp(e, "none") == 0) return v;
        for (const char* q = e; *q;) {
            char* end = nullptr;
            const unsigned long op = std::strtoul(q, &end, 16);
            if (end == q || *end != ':') break;
            q = end + 1;
            const unsigned long long hold = std::strtoull(q, &end, 10);
            if (end == q) break;
            v.push_back({static_cast<std::uint32_t>(op), hold});
            q = *end == ',' ? end + 1 : end;
            if (end == q && *q) break;
        }
        return v;
    }
    std::uint64_t sync_until = 0;   // the plain path through this VBlank
    bool booted = false;            // the first op 5 came
    // B3NATIVE_AUDIO_SYNC_RACE=0 -- the native eboot's default (B3NM_AUDIO); 1 elsewhere -- starts no sync-op hold in a
    // race (set_audio_race: the race probe's test with no loading screen up; native_play)
    bool race_holds = true;       // configure()
    bool in_race = false;         // set_audio_race
    std::uint64_t race_ops = 0;   // sync ops seen in a race without a hold (the report)
    void saw(const void* packet) {   // the game thread, every command
        std::uint32_t op;
        std::memcpy(&op, static_cast<const std::uint8_t*>(packet) + 0x10, 4);
        if (op == 5) booted = true;
        for (const SyncOp& s : sync_ops)
            if (op == s.op) {
                if (!race_holds && in_race && booted) { ++race_ops; continue; }
                sync_until = std::max(sync_until, kernel().vblanks + s.hold);
            }
    }
    bool loading() const {
        return !sync_ops.empty() && (!booted || ((race_holds || !in_race) && kernel().vblanks <= sync_until));
    }
    static bool verbose() { static const bool on = [] { const char* e = std::getenv("B3NATIVE_AUDIO_VERBOSE"); return e && *e == '1'; }(); return on; }
    std::uint64_t lag_starts = 0;
    // the game thread: a command (sceSifSendCmd)
    void record(const sif::SentCmd& c) {
        AsyncSend s;
        s.t = sample_now();
        std::memcpy(s.pkt, b3host::host_pointer(c.packet, 0x30), 0x30);
        s.src_ee = c.extra;
        s.dst = c.extra_dest;
        s.size = c.extra_size;
        if (s.size != 0 && s.src_ee != 0) {   // RwaIop::send_cmd's EE read, now (the SIF DMA's bytes as sent)
            s.data.resize(s.size);
            std::memcpy(s.data.data(), b3host::host_pointer(s.src_ee & 0x1FFFFFFFu, s.size), s.size);
        }
        if (rwa_log()) {
            s.poll = log_poll;
            s.vblank = kernel().vblanks;
            s.cycles = virtual_cycles();
        }
        slot(sent_).sends.push_back(std::move(s));
    }
    // The lag in VBlanks (B3NATIVE_AUDIO_LAG, 1..4; 4 at the 30 Hz step gives each join a whole tick, 3 half): the
    // interval handed over at a VBlank is joined `lag` VBlanks later.
    unsigned lag = 1;   // configure()
    // CRASH60-C AUDIO_STEP_JOIN (B3NATIVE_AUDIO_STEP_JOIN=1; default 0; batch 1b): an interval handed over in this
    // guest step's VBlank burst
    static constexpr unsigned kStepCap = 4;
    bool step_join = false;   // configure()
    std::uint64_t sj_deferred = 0, sj_capped = 0, sj_max_pending = 0;
    // B3NATIVE_AUDIO_DEFER=1; default 0; native eboot, B3NATIVE_AUDIOFAST 1 only: install_rwa_iop turns it off
    // otherwise
    static constexpr unsigned kDeferSlack = 4;
    bool defer = false;   // configure(), install_rwa_iop
    std::uint64_t df_max_late = 0, df_slot_waits = 0, df_slot_ns = 0;
    std::atomic<std::uint64_t> df_fx_ns{0}, df_au_ns{0}, df_au_n{0};   // the worker's halves (wall), the report
    // the game thread, the VBlank hook: hand over the interval just ended, join and deliver the one handed over `lag`
    // VBlanks ago
    void vblank() {
        AsyncJob& f = slot(sent_);
        f.target = sample_now();
        f.vblank = kernel().vblanks;
        f.step = b3live::g_audio_step;   // CRASH60-C AUDIO_STEP_JOIN
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++sent_;
        }
        cv_.notify_all();
        if (step_join && b3live::g_audio_step != 0) {
            const std::uint64_t pend = sent_ - delivered_;
            if (pend > sj_max_pending) sj_max_pending = pend;
            if (pend > lag && slot(delivered_).step >= b3live::g_audio_step) {
                if (pend > lag + kStepCap) ++sj_capped;
                else ++sj_deferred;
            }
        }
        while (sent_ - delivered_ > lag &&
               (!step_join || b3live::g_audio_step == 0 || slot(delivered_).step < b3live::g_audio_step ||
                sent_ - delivered_ > lag + kStepCap)) {
            {
                const bool gw = b3live::game_waits::on();   // RACE-60 M3 (default off: no clock read)
                const std::uint64_t t0 = g_times.on || gw ? AudioTimes::wall_ns() : 0;
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return done_ > delivered_; });
                if (g_times.on || gw) {
                    const std::uint64_t w = AudioTimes::wall_ns() - t0;
                    if (g_times.on) g_times.join_ns += w;
                    if (gw) b3live::game_waits::add(b3live::game_waits::kAudioJoin, w);
                }
            }
            if (defer) {
                deliver_fx(slot(delivered_));
                slot(delivered_).clear_fx();
            } else {
                deliver(slot(delivered_));
                slot(delivered_).clear();
            }
            ++delivered_;
        }
        if (defer) defer_sound();
    }

private:
    // AUDIO-DEFER, the game thread at each hook after the joins: the sound of the intervals whose effects are delivered
    // and whose audio side the worker has run, in order
    void defer_sound() {
        std::uint64_t ad;
        {
            std::lock_guard<std::mutex> lk(mu_);
            ad = adone_;
        }
        for (; adelivered_ < delivered_ && adelivered_ < ad; ++adelivered_) {
            const std::uint64_t late = kernel().vblanks - slot(adelivered_).vblank;
            if (late > df_max_late) df_max_late = late;
            deliver_audio(slot(adelivered_));
            slot(adelivered_).clear();
        }
        while (sent_ - adelivered_ + 1 > nslots()) {
            const std::uint64_t t0 = AudioTimes::wall_ns();
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return adone_ > adelivered_ && done_ > adelivered_; });
            }
            const std::uint64_t w = AudioTimes::wall_ns() - t0;
            ++df_slot_waits;
            df_slot_ns += w;
            if (b3live::game_waits::on()) b3live::game_waits::add(b3live::game_waits::kAudioJoin, w);
            // (never an effect early: after the joins sent_ - delivered_ <= nslots() - kDeferSlack - 1, so here
            // adelivered_ < delivered_ - kDeferSlack + 1 <= delivered_: this sound's effects are delivered)
            deliver_audio(slot(adelivered_));
            slot(adelivered_).clear();
            ++adelivered_;
        }
    }
    void deliver_audio(AsyncJob& j) {
        for (std::size_t at = 0; at < j.audio.size();) {
            const std::size_t n = std::min<std::size_t>(2048, (j.audio.size() - at) / 2);
            push_output(j.audio.data() + at, n);
            at += 2 * n;
        }
    }
    void deliver(AsyncJob& j) {
        deliver_fx(j);
        deliver_audio(j);
    }
    void deliver_fx(AsyncJob& j) {
        for (AsyncEffect& e : j.effects) {
            if (e.reply) {
                if (std::FILE* f = rwa_log())
                    std::fprintf(f, "U %llu %x %x %x t=%llu v=%llu c=%llu\n", (unsigned long long)log_poll, e.pkt[4], e.pkt[9], e.pkt[10],
                                 (unsigned long long)e.t, (unsigned long long)kernel().vblanks, (unsigned long long)virtual_cycles());
                sif::queue_cmd_reply(1, e.pkt, 0x30);
            } else {
                const std::uint32_t n = static_cast<std::uint32_t>(e.bytes.size());
                if (n == 0x680u)
                    if (std::FILE* f = rwa_log()) {
                        std::fprintf(f, "A %llu ", (unsigned long long)log_poll);
                        for (std::uint32_t k = 0; k < n; ++k) std::fprintf(f, "%02x", e.bytes[k]);
                        std::fprintf(f, "\n");
                    }
                std::memcpy(b3host::host_pointer(e.addr & 0x1FFFFFFFu, n), e.bytes.data(), n);
            }
        }
        note_split_unsafe(j.unsafe, j.vblank);
    }
    // the worker (or the game thread, stop()): one interval; defer_out (the worker): the interval's sound left queued
    // on the split's audio side (run_audio, later)
    void run(AsyncJob& j, bool defer_out) {
        const bool t3 = g_times.level >= 3;   // the stages' wall times
        std::uint64_t ta = 0, tb = 0;
        g_platform.job = &j;
        for (const AsyncSend& s : j.sends) {
            if (!g_rwa) g_rwa = std::make_unique<RwaIop>(g_platform, *g_mixer, product_rwa_options());
            if (t3) ta = AudioTimes::wall_ns();
            catch_up_to(s.t);
            if (t3) tb = AudioTimes::wall_ns();
            log_send(s.pkt, s.poll, g_rwa->now(), s.vblank, s.cycles, s.data.empty() ? nullptr : s.data.data(),
                     s.size <= 0x1000u ? s.size : 0);
            g_platform.staged = &s;
            g_rwa->send_cmd(s.pkt, s.src_ee, s.dst, s.size);
            g_platform.staged = nullptr;
            if (t3) {
                g_times.p_catch += tb - ta;
                g_times.p_cmd += AudioTimes::wall_ns() - tb;
            }
        }
        if (g_rwa) {
            if (t3) ta = AudioTimes::wall_ns();
            catch_up_to(j.target);
            if (t3) tb = AudioTimes::wall_ns();
            if (g_split) j.unsafe = g_split->unsafe_events();
            std::int16_t buf[2 * 2048];
            if (defer_out && g_split && g_split->deferred()) g_split->defer_advance();   // the sound later
            else
                for (std::size_t n; (n = g_mixer->read_output(buf, 2048)) > 0;) j.audio.insert(j.audio.end(), buf, buf + 2 * n);
            if (t3) {
                g_times.p_catch += tb - ta;
                g_times.p_read += AudioTimes::wall_ns() - tb;
            }
        }
        g_platform.job = nullptr;
    }
    // the interval's parts (B3NATIVE_AUDIO_TIMES=2; the worker)
    std::uint64_t run0_ = 0;
    static std::uint64_t run_clock_ns() {   // the thread's own run time (the Vita's runClocks, us)
#if defined(__vita__)
        SceKernelThreadInfo ti{};
        ti.size = sizeof ti;
        return sceKernelGetThreadInfo(sceKernelGetThreadId(), &ti) >= 0 ? std::uint64_t(ti.runClocks) * 1000u : 0;
#else
        return AudioTimes::now_ns();
#endif
    }
    static std::uint64_t probe_now() { return AudioTimes::wall_ns(); }
    void parts_begin() {
        run0_ = run_clock_ns();
        if (g_split) g_split->set_probe(&probe_now);
        if (g_split && g_times.level >= 3) {   // the audio side's parts
            g_split->set_part_probe(&probe_now);
            g_times.p_threaded.store(g_split->threaded());
        }
    }
    void parts_end(const AsyncJob& j, std::uint64_t w0) {
        g_times.p_wall += AudioTimes::wall_ns() - w0;
        g_times.p_run += run_clock_ns() - run0_;
        ++g_times.p_jobs;
        g_times.p_sends += j.sends.size();
        if (!g_split) return;
        const b3audio::Spu2MixerSplit::Probe p = g_split->take_probe();
        g_times.p_state += p.state_ns;
        g_times.p_audio += p.audio_ns;
        g_times.p_state_calls += p.state_calls;
        g_times.p_audio_calls += p.audio_calls;
        if (g_times.level >= 3) {
            const b3audio::Spu2MixerImpl::PartProbe pp = g_split->take_part_probe();
            g_times.p_voices += pp.voices_ns;
            g_times.p_post += pp.post_ns;
            g_times.p_vsamples += pp.voice_samples;
            g_times.p_ablocks += pp.blocks;
        }
        const b3audio::Spu2MixerImpl& a = g_split->audio_side();
        const b3audio::Spu2MixerImpl& st = g_split->state_side();
        const std::uint64_t* h = a.audio_block_hist();
        for (int i = 0; i < 9; ++i) {   // (totals since the start: the differences)
            g_times.p_hist[i] += h[i] - hist_last_[i];
            hist_last_[i] = h[i];
        }
        g_times.p_asamples += a.audio_block_samples() - asamp_last_;
        asamp_last_ = a.audio_block_samples();
        g_times.p_sblk += st.state_blocks() - sblk_last_;
        sblk_last_ = st.state_blocks();
        g_times.p_sone += st.state_ones() - sone_last_;
        sone_last_ = st.state_ones();
        g_times.p_sundo += st.state_undos() - sundo_last_;
        sundo_last_ = st.state_undos();
    }
    std::uint64_t hist_last_[9] = {}, asamp_last_ = 0, sblk_last_ = 0, sone_last_ = 0, sundo_last_ = 0;
    void worker() {
#if defined(__vita__)
        // B3NATIVE_AUDIO_CORE=<0..2> (default 2): the worker's user core (the game thread has core 0).
        {
            unsigned mask = b3live::core_spec(std::getenv("B3NATIVE_AUDIO_CORE"), "2").mask;
            if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) {
                const unsigned alt = (mask & 0x80000u) ? ((mask & ~0x80000u) | 0x40000u) : 0u;
                mask = alt && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(alt)) >= 0 ? alt : 0u;
            }
            if (const char* e = std::getenv("B3NATIVE_AUDIO_PRIO_AT"); e && *e) {
                const int p = std::atoi(e);
                if (p >= 64 && p <= 191) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, p);
            }
            char ctext[16];
            std::printf("[b3native] audio worker (WP-A2): core %s, priority %d\n", b3live::core_text(mask, ctext), sceKernelGetThreadCurrentPriority());
            std::fflush(stdout);
            b3live::thread_label("rwa_audio");   // the meter's thread map
        }
#endif
        for (;;) {
            AsyncJob* j;
            bool sound = false;   // an interval's sound (the effects of every interval handed over first)
            {
                const std::uint64_t i0 = g_times.level >= 2 ? AudioTimes::wall_ns() : 0;   // the idle wait
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return done_ < sent_ || adone_ < done_ || stop_; });
                if (g_times.level >= 2) g_times.p_idle += AudioTimes::wall_ns() - i0;
                if (stop_) return;
                sound = done_ == sent_;
                j = &slot(sound ? adone_ : done_);
            }
            if (sound) {
                run_audio(*j);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    ++adone_;
                }
                cv_.notify_all();
                continue;
            }
            const std::uint64_t w0 = g_times.on ? AudioTimes::now_ns() : 0;
            const std::uint64_t f0 = defer ? AudioTimes::wall_ns() : 0;
            if (g_times.level >= 2) parts_begin();
            run(*j, defer);
            if (defer) df_fx_ns += AudioTimes::wall_ns() - f0;
            if (g_times.on) g_times.worker_ns += AudioTimes::now_ns() - w0;
            if (g_times.level >= 2) parts_end(*j, w0);
            {
                std::lock_guard<std::mutex> lk(mu_);
                ++done_;
                if (!defer) adone_ = done_;
            }
            cv_.notify_all();
        }
    }
    // AUDIO-DEFER, the worker: an interval's sound -- the split's audio side through the interval's end (and anything a
    // fetch already applied), its frames into the job
    void run_audio(AsyncJob& j) {
        const std::uint64_t w0 = g_times.on ? AudioTimes::now_ns() : 0;
        const std::uint64_t a0 = AudioTimes::wall_ns();
        if (g_split) {
            g_split->drain_one();
            std::int16_t buf[2 * 2048];
            for (std::size_t n; (n = g_split->read_audio(buf, 2048)) > 0;) j.audio.insert(j.audio.end(), buf, buf + 2 * n);
        }
        const std::uint64_t w = AudioTimes::wall_ns() - a0;
        df_au_ns += w;
        ++df_au_n;
        if (g_times.on) g_times.worker_ns += AudioTimes::now_ns() - w0;
        if (g_times.level >= 2) {   // (the audio side's time in the parts line: its probe)
            g_times.p_wall += w;
            if (g_split) {
                const b3audio::Spu2MixerSplit::Probe p = g_split->take_probe();
                g_times.p_state += p.state_ns;
                g_times.p_audio += p.audio_ns;
                g_times.p_state_calls += p.state_calls;
                g_times.p_audio_calls += p.audio_calls;
            }
        }
    }

    // The intervals by number: sent_ (the next to hand over; slot(sent_) is the one being recorded, the game thread's),
    // done_ (the worker's next to run; sent_ and done_ under mu_), delivered_ (the game thread's next to deliver).
    AsyncJob jobs_[4 + kStepCap + 1 + kDeferSlack];   // lag + kStepCap + 1 (lag up to 4) + kDeferSlack
    unsigned nslots() const { return (step_join ? lag + kStepCap + 1 : lag + 1) + (defer ? kDeferSlack : 0); }
    AsyncJob& slot(std::uint64_t n) { return jobs_[n % nslots()]; }
    std::uint64_t sent_ = 0, done_ = 0, delivered_ = 0;
    std::uint64_t adone_ = 0, adelivered_ = 0;   // the intervals whose sound the worker ran / the game thread delivered
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool started_ = false;
#if defined(__vita__)
    pthread_t thread_{};
#else
    std::thread thread_;
#endif
};
AsyncRwa g_async;   // after g_rwa / g_mixer / g_platform: stopped before they go

}  // namespace

void set_sound_output_original(bool original) { g_sound_original.store(original ? 1 : 0); }

void install_rwa_iop(b3audio::AudioSink* sink) {
    g_sink = sink;
    // the env switches read now (the Vita's plan env is set in main, after the statics)
    {   // (2 = also the worker's parts)
        const char* e = std::getenv("B3NATIVE_AUDIO_TIMES");
        g_times.level = e && *e >= '1' && *e <= '3' ? *e - '0' : 0;
        g_times.on = g_times.level > 0;
    }
    if (kAsyncBuild) g_async.configure();
    // the SPU2-equivalent mixer by default -- the stub answered ENVX / NAX reads (RW Audio's voice state, which the EE
    // reads back through replies) unlike an SPU2, so the mixer is part of the game's behaviour
    const char* m = std::getenv("B3NATIVE_MIXER");
    if (m && std::string(m) == "stub") {
        g_mixer = std::make_unique<b3audio::Spu2StubMixer>();
        stub_note("RW Audio mixer", "B3NATIVE_MIXER=stub: the stub mixer (positions and the clock, no sound)");
    } else {
        // B3_SPU_SPLIT=1, the sample arithmetic on a worker thread (spu2_mixer_split.h; the same state and output)
        const char* sp = std::getenv("B3_SPU_SPLIT");
        // native mode, stage AUDIO; B3NATIVE_AUDIOFAST=0 turns it off: the split with its audio side in the audio-only
        // mode (Spu2MixerImpl::set_audio_fast: render_one's sound in blocks, voices off skipped)
        int fast = 0;
#if defined(B3NM_AUDIO)
        fast = 1;
        if (const char* e = std::getenv("B3NATIVE_AUDIOFAST"); e && *e >= '0' && *e <= '2') fast = *e - '0';
#endif
        if (fast) {
            auto split = std::make_unique<b3audio::Spu2MixerSplit>(std::size_t{1} << 16, true, true, fast == 2);
            g_split = split.get();
            g_mixer = std::move(split);
            std::fprintf(stderr, "spu2: mixfast (B3NATIVE_AUDIOFAST=%d): the state-only mixer and the audio-only blocks%s\n", fast,
                         fast == 2 ? " on a worker thread" : "");
        } else if (sp && *sp == '1') {
            auto split = std::make_unique<b3audio::Spu2MixerSplit>();
            g_split = split.get();
            g_mixer = std::move(split);
            std::fprintf(stderr, "spu2: split mixer (B3_SPU_SPLIT=1): the voices' samples, the effect and the output on a worker thread\n");
        } else {
            auto impl = std::make_unique<b3audio::Spu2MixerImpl>();
            g_impl = impl.get();
            g_mixer = std::move(impl);
        }
        const std::string libsd = disc::root() + "/IOP/LIBSD.IRX";
        std::vector<std::uint8_t> irx;   // from the disc folder or the disc image (b3asset/discfs.h)
        if (!b3asset::disc::read_file(b3io::u8path(libsd), irx) || !b3audio::load_libsd_reverb_presets_bytes(irx))
            stub_note("RW Audio mixer", "libsd reverb presets not loaded from " + libsd + ": reverb silent");
    }
    if (kAsyncBuild && g_async.defer) {   // needs the split's audio side in the worker's thread (AUDIOFAST 1)
        g_async.defer = g_split && !g_split->threaded();
        std::printf("rwa: AUDIO_DEFER %d (B3NATIVE_AUDIO_DEFER 1%s): the join waits for an interval's effects; its sound (the "
                    "voice mix) runs after them, delivered in order, never before its effects\n",
                    g_async.defer ? 1 : 0, g_async.defer ? "" : "; OFF: needs B3NATIVE_AUDIOFAST 1, the split's audio side in the worker");
        std::fflush(stdout);
    }
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
    // mixfast diagnostics: B3_SPU_REC=<file> records the mixer's calls for tools/native/mix_bench.cpp
    // (spu2_mixer_rec.h)
    if (const char* rp = std::getenv("B3_SPU_REC"); rp && *rp)
        if (std::FILE* f = std::fopen(rp, "wb")) g_mixer = std::make_unique<b3audio::Spu2MixerRec>(std::move(g_mixer), f);
#endif
    sif::set_cmd_sink(0, [](const sif::SentCmd& c) {
        AudioSpan span;
        if (!g_anchored) {
            g_anchored = true;
            g_anchor_cycles = virtual_cycles();
            g_anchor_samples = 0;
        }
        if (g_times.on) ++g_times.sends;
        if (kAsyncBuild) g_async.saw(b3host::host_pointer(c.packet, 0x30));   // the loading switch (below)
        if (kAsyncBuild && g_async.active) {   // recorded; the worker sends it at its sample time
            g_async.record(c);
            return;
        }
        if (!g_rwa) g_rwa = std::make_unique<RwaIop>(g_platform, *g_mixer, product_rwa_options());
        if (g_rwa && !g_route) create_route();   // B3ROUTE beside the executor (B3_B3ROUTE=1)
        rwa_catch_up(At::row);
        std::uint32_t pkt[12];
        std::memcpy(pkt, b3host::host_pointer_checked(c.packet, 0x30), 0x30);
        if (rwa_log()) {
            const std::uint8_t* pl = nullptr;
            if (c.extra && c.extra_size && c.extra_size <= 0x1000u)
                pl = static_cast<const std::uint8_t*>(b3host::host_pointer(c.extra & 0x1FFFFFFFu, c.extra_size));
            log_send(pkt, log_poll, g_rwa->now(), kernel().vblanks, virtual_cycles(), pl, pl ? c.extra_size : 0);
        }
        g_rwa->send_cmd(pkt, c.extra, c.extra_dest, c.extra_size);
    });
    // the executor's own next event armed on the virtual clock, so it runs at its sample time, not at the next command
    // or VBlank (not while the IOP is lagged -- the worker owns the executor, its events reach the EE at VBlanks)
    set_extra_time_source(
        [] {
            if (!g_rwa || (kAsyncBuild && g_async.active)) return ~std::uint64_t{0};
            const std::uint64_t t = g_rwa->next_event_time();
            if (t == ~std::uint64_t{0}) return ~std::uint64_t{0};
            if (route_held()) return std::uint64_t{0};   // a held command 6: due at the next time check
            return t <= g_anchor_samples ? g_anchor_cycles : g_anchor_cycles + (t - g_anchor_samples) * 6144u;
        },
        [] {
            if (kAsyncBuild && g_async.active) return;
            AudioSpan span;
            rwa_catch_up(At::time_check);
        });
    add_vblank_hook([] {
        g_times.vblank(kernel().vblanks);
        if (kAsyncBuild && g_async.active) {
            AudioSpan span;
            B3_HOST_PHASE(5);
            ++g_times.lagged;
            if (g_async.loading()) {
                g_async.stop();   // back to the plain path (it delivers this VBlank's output)
                g_async.tally_plain(AsyncRwa::Plain::kStopped);
            } else {
                g_async.vblank();
                g_async.tally_lagged();
            }
            return;
        }
        if (!g_rwa) {
            if (kAsyncBuild) g_async.tally_plain(AsyncRwa::Plain::kNoExecutor);
            return;
        }
        if (const int o = g_sound_original.load(); o != g_sound_applied && o >= 0) {   // SOUND OUTPUT
            if (auto* mi = dynamic_cast<b3audio::Spu2MixerImpl*>(g_mixer.get())) mi->set_hard_clip(o != 0);
            g_sound_applied = o;
        }
        AudioSpan span;
        rwa_catch_up(At::vblank);
        if (g_split) note_split_unsafe(g_split->unsafe_events(), kernel().vblanks);
        std::int16_t buf[2 * 2048];
        for (std::size_t n; (n = g_mixer->read_output(buf, 2048)) > 0;) push_output(buf, n);
        // the switch to the lagged IOP, at this VBlank (the executor is at its sample time, its output delivered)
        if (kAsyncBuild && g_async.from != 0 && kernel().vblanks >= g_async.from && !g_async.loading()) g_async.start();
        else if (kAsyncBuild) g_async.tally_plain(g_async.plain_cause());   // (the start's own VBlank counts as lagged: start())
    });
}

void b3route_rpc(const void* list, std::uint32_t bytes) {
    if (!route_enabled()) return;
    const auto* p = static_cast<const std::uint8_t*>(list);
    if (!g_route) {
        g_route_early.emplace_back(p, p + bytes);
        return;
    }
    rwa_catch_up(At::row);
    route_call(p, bytes);
}

bool b3route_sif_dma(std::uint32_t iop_addr, const void* src, std::uint32_t n) {
    return g_route && g_route->sif_dma_to_iop(iop_addr, src, n);
}

void set_music_overlay(void (*mix)(std::int16_t* lr, std::size_t frames)) { g_music_overlay = mix; }

void set_audio_race(bool race) {
    if (kAsyncBuild) g_async.in_race = race;
}

}  // namespace b3native::platform
