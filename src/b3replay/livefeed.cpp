// LiveFeed (src/b3replay/live.h): the live session's records decoded into ticks, from the shared-memory ring or the
// in-process feed. No SDL here (tests/test_inproc.cpp links it alone).
#include "live.h"
#include "garagecam.h"
#include "orbitcam.h"
#include "finishcam.h"
#include "replaycams.h"  // replaycams

#include "b3asset/hdpack.h"   // an HD pack keeps the decode on the render thread
#include "b3gfx/perf.h"   // the records counted (B3_PERF_LOG)
#include "b3host/movie_pictures.h"   // the handed images dropped (movie_drop)
#include "b3live/core_mask.h"
#include "b3live/fe_cores.h"
#include "b3live/longframe.h"   // the loop's lock wait (kLpFeedLock)
#include "b3live/loop_stall.h"   // the lock wait as a LOOP-STALL phase (B3NATIVE_LOOP_STALL_MS)
#include "b3live/wake.h"
#include "feedmark.h"   // the decoder's phase marks / B3_FEED_SPLIT

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <utility>

#if defined(__vita__)
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#include <iterator>
#if (defined(__SSE__) || defined(_M_X64)) && !defined(__arm__)
#include <xmmintrin.h>   // the decode worker's float control word
#endif

namespace b3replay {

namespace {

#if defined(__vita__)
// 0.8 s (a front-end tick may hold its own ~1.1 MB movie picture: 1,200 of them ran the 192 MB heap out); still 6x the
// camera keys' reach (kCameraKeyReach 8)
constexpr std::size_t kKeepTicksDefault = 48;
#else
constexpr std::size_t kKeepTicksDefault = 1200;      // 20 s of decoded ticks (display delay and camera keys need a few)
#endif
// (the decoded ticks kept: LiveFeed::keep_ticks, 1200 = 20 s by default; display delay and camera keys need a few)
constexpr std::size_t kGapTicks = 60;          // the offline reader's segment gap (capture.cpp)
// the worker's decoded ticks not yet taken by the render thread, at most (more records wait raw, under the in-process
// feed's byte cap, as on the synchronous path).
#if defined(__vita__)
constexpr std::size_t kWorkerAheadDefault = 16;
#else
constexpr std::size_t kWorkerAheadDefault = 64;
#endif
// B3NATIVE_KEEP_TICKS=<n> / B3NATIVE_FEED_AHEAD=<n> override the two (the PC measures the Vita's heap with its values)
std::size_t env_size(const char* name, std::size_t dflt) {
    const char* e = std::getenv(name);
    return e && *e && std::atoi(e) > 0 ? std::size_t(std::atoi(e)) : dflt;
}
// (read at first use: the Vita sets its environment in vita_main, after static initialisation)
std::size_t vita_keep_ticks() { static const std::size_t n = env_size("B3NATIVE_KEEP_TICKS", kKeepTicksDefault); return n; }
std::size_t worker_ahead() { static const std::size_t n = env_size("B3NATIVE_FEED_AHEAD", kWorkerAheadDefault); return n; }

// The decode worker holds the same mutex for its three short queue sections (the closed-feed end, the "queue full?"
// look and the push of a decoded tick)
struct FeedLockBoost {
    int to = 0;     // the priority for a section (0: off)
    int from = 0;   // the thread's own priority (restored after each section)
    static FeedLockBoost make(int render_prio, int own_prio) {
        FeedLockBoost b;
        const char* e = std::getenv("B3NATIVE_FEED_LOCK_BOOST");
        if (!(e && *e && std::atoi(e) > 0)) return b;
        int at = 0;
        if (const char* a = std::getenv("B3NATIVE_FEED_LOCK_BOOST_AT"); a && *a) at = std::atoi(a);
        const int to = render_prio + at;
        if (to < 64 || to > 191 || to >= own_prio) {   // (a lower number is a higher priority: no raise, no boost)
            std::printf("[b3live] FEED-LOCK: B3NATIVE_FEED_LOCK_BOOST 1, priority %d (render %d %+d) not above the worker's %d: off\n",
                        to, render_prio, at, own_prio);
            std::fflush(stdout);
            return b;
        }
        b.to = to;
        b.from = own_prio;
        std::printf("[b3live] FEED-LOCK: the feed decode worker's queue-lock sections at priority %d (its own %d; B3NATIVE_FEED_LOCK_BOOST 1, AT %+d)\n",
                    to, own_prio, at);
        std::fflush(stdout);
        return b;
    }
};
// one section's raise (RAII: declared before the section's lock_guard, so the mutex is released first, then the
// priority restored)
struct FeedLockRaise {
#if defined(__vita__)
    int restore = 0;
    explicit FeedLockRaise(const FeedLockBoost& b) {
        if (!b.to) return;
        if (sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, b.to) >= 0) {
            restore = b.from;
            return;
        }
        static bool said = false;   // (the decode worker's own: one thread)
        if (!said) {
            said = true;
            std::printf("[b3live] FEED-LOCK: priority %d refused (the section runs at %d)\n", b.to, b.from);
            std::fflush(stdout);
        }
    }
    ~FeedLockRaise() {
        if (restore) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, restore);
    }
#else
    explicit FeedLockRaise(const FeedLockBoost&) {}
#endif
    FeedLockRaise(const FeedLockRaise&) = delete;
    FeedLockRaise& operator=(const FeedLockRaise&) = delete;
};

}  // namespace

// the in-process feed decoded on a worker thread. The worker takes the records, decodes each into a tick exactly as
// drain_inproc() would
struct LiveFeed::Worker {
    struct Done {
        Tick t;
        std::uint64_t ns = 0, sched = 0;
        float ms = 0;
        std::size_t bytes = 0;
        bool keyframe = false;   // the record was a keyframe (counted)
        bool resync = false;     // the record did not decode: a keyframe requested (no tick)
    };
    using TexAdd = std::pair<std::uint64_t, std::shared_ptr<const HudTexture>>;
    std::mutex mu;                       // guards the four below
    std::vector<Done> done;              // decoded, not yet taken (oldest first)
    std::vector<ModelHead> heads_add;    // cap_.heads' new entries, in order
    std::vector<TexAdd> tex_add;         // cap_.hud.textures' new entries
    State state = State::kNoWriter;      // the records' state after the last queued record
    int base_prio = 0;                   // Vita: the creating (render) thread's priority
    std::atomic<bool> stop{false};
    std::vector<Done> taken;             // the render thread's (drain_worker), its capacity reused
    // the worker's own (the decoder state's, under dmu: the decode worker or a direct decode holds it)
    std::size_t heads_seen = 0, tex_seen = 0;
    std::unordered_set<std::uint64_t> tex_known;
    // ---- live.h direct_submit ----
    std::mutex dmu;                      // image_, cap_, st and the three above
    State st = State::kNoWriter;         // the records' state as decoded (dmu)
    std::uint32_t fpc = 0;               // the decode worker's float control bits (set before its first record)
    unsigned race_mask = 0, fe_mask = 0; // its placement (FE-4's two), for B3NATIVE_FEED_DIRECT_PLACE
    int race_prio = -1, fe_prio = -1;
    std::atomic<std::uint64_t> d_direct{0}, d_ns{0}, d_busy{0}, d_order{0}, d_room{0}, d_key{0}, d_queued{0};
    struct Check {   // B3_FEED_DIRECT_CHECK: a second decoder state, fed every record in order on the decode worker
        int every = 0;
        Image image;
        Capture cap;
        Capture heads_view;   // a direct tick's model table at its decode (same_tick reads only heads)
        std::mutex mu;        // saved (the capture worker adds, the decode worker takes)
        std::map<std::uint32_t, std::pair<Tick, std::vector<ModelHead>>> saved;
        std::uint64_t n = 0, compared = 0, differ = 0, lost = 0, copies = 0;
        std::atomic<std::uint64_t> copy_drops{0};
    };
    std::unique_ptr<Check> check;
#if defined(__vita__)
    pthread_t th{};
    bool joinable = false;
#else
    std::thread th;
#endif
};

LiveFeed::LiveFeed(std::string name) : name_(std::move(name)) { keep_ticks = vita_keep_ticks(); }

// ---- L60 WP-6 (B3_FEED_HANDOVER_CHECK; src/gameview/scene_capture.cpp B3NATIVE_FEED_HANDOVER) ----
// A record block handed over whole carries the producer's FNV-1a 64 of its bytes (InprocRecord::check); the decoder
// hashes the bytes it is about to decode and compares (a block reused or freed while still queued would differ).
namespace {
std::atomic<std::uint64_t> g_ho_checked{0}, g_ho_differ{0}, g_ho_blocks{0};
void handover_check(const b3live::InprocRecord& r) {
    if (r.block != 0) g_ho_blocks.fetch_add(1, std::memory_order_relaxed);
    if (r.check == 0) return;
    const std::uint64_t n = g_ho_checked.fetch_add(1, std::memory_order_relaxed) + 1;
    if (b3live::record_fnv(const_cast<b3live::InprocRecord&>(r).body(), r.size) != r.check &&
        g_ho_differ.fetch_add(1, std::memory_order_relaxed) < 5)
        std::fprintf(stderr, "[b3live] L60 WP-6 feed handover check: record %llu (%u bytes) DIFFERS from the producer's\n",
                     static_cast<unsigned long long>(n), r.size);
    if (n % 1800 == 0)
        std::printf("[b3live] L60 WP-6 feed handover check (B3_FEED_HANDOVER_CHECK 1): %llu records checked, %llu differ\n",
                    static_cast<unsigned long long>(n), static_cast<unsigned long long>(g_ho_differ.load()));
}
void handover_line() {
    const std::uint64_t b = g_ho_blocks.load(), c = g_ho_checked.load();
    if (b == 0 && c == 0) return;
    for (std::FILE* f : {stderr, stdout}) {
        std::fprintf(f, "[b3live] L60 WP-6 feed handover: %llu records decoded from handed-over blocks (no copy); check (B3_FEED_HANDOVER_CHECK):"
                     " %llu checked, %llu differ\n", static_cast<unsigned long long>(b), static_cast<unsigned long long>(c),
                     static_cast<unsigned long long>(g_ho_differ.load()));
        std::fflush(f);
    }
}
}  // namespace

// ---- live.h direct_submit ----
namespace {
std::mutex g_direct_mu;            // held by a direct decode and by the feed's unregistering
LiveFeed* g_direct = nullptr;      // the feed taking direct records (its decode worker running)
bool feed_direct_env() {
    static const bool on = [] {
        const char* e = std::getenv("B3NATIVE_FEED_DIRECT");
#if defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
        return !(e && *e == '0');
#else
        return e && *e && *e != '0';
#endif
    }();
    return on;
}
// the float control bits (rounding, flush-to-zero, default NaN; not the sticky flags), as fxworker.h's SideWorker
// copies them
std::uint32_t fp_ctl_read() {
#if defined(__arm__) && defined(__ARM_FP) && (defined(__GNUC__) || defined(__clang__))
    std::uint32_t v;
    __asm__ __volatile__("vmrs %0, fpscr" : "=r"(v) : : "memory");
    return v & ~std::uint32_t{0x9F};
#elif defined(__SSE__) || defined(_M_X64)
    return _mm_getcsr() & ~0x3Fu;
#else
    return 0;
#endif
}
void fp_ctl_write(std::uint32_t v) {
#if defined(__arm__) && defined(__ARM_FP) && (defined(__GNUC__) || defined(__clang__))
    __asm__ __volatile__("vmsr fpscr, %0" : : "r"(v) : "memory");
#elif defined(__SSE__) || defined(_M_X64)
    _mm_setcsr(unsigned(v));
#else
    (void)v;
#endif
}
}  // namespace

bool LiveFeed::direct_submit(std::uint32_t kind, const void* body, std::size_t n, std::uint64_t sched) {
    std::lock_guard<std::mutex> g(g_direct_mu);
    return g_direct != nullptr && g_direct->direct_take(kind, body, n, sched);
}

bool LiveFeed::direct_take(std::uint32_t kind, const void* body, std::size_t n, std::uint64_t sched) {
    Worker& w = *worker_;
    if (kind == b3live::kKeyframe) { w.d_key.fetch_add(1, std::memory_order_relaxed); return false; }   // (the queue's key rules)
    std::unique_lock<std::mutex> dl(w.dmu, std::try_to_lock);
    if (!dl.owns_lock()) { w.d_busy.fetch_add(1, std::memory_order_relaxed); return false; }   // the decode worker is decoding
    if (w.st != State::kSynced || inproc->real_pending() != 0) { w.d_order.fetch_add(1, std::memory_order_relaxed); return false; }
    {
        std::lock_guard<std::mutex> l(w.mu);
        if (w.done.size() >= worker_ahead()) { w.d_room.fetch_add(1, std::memory_order_relaxed); return false; }
    }
    const std::uint64_t t0 = b3live::now_ns();
    // the decode worker's float control word and (B3NATIVE_FEED_DIRECT_PLACE) its cores and priority for the decode
    const std::uint32_t own_fp = fp_ctl_read();
    fp_ctl_write(w.fpc);
#if defined(__vita__)
    static const bool place = [] { const char* e = std::getenv("B3NATIVE_FEED_DIRECT_PLACE"); return !(e && *e == '0'); }();
    int old_mask = -1, old_prio = -1;
    if (place) {
        const bool fe = b3live::fe_cores::enabled() && b3live::fe_cores::state().load(std::memory_order_relaxed) == 1 && w.fe_mask != 0;
        const unsigned mask = fe ? w.fe_mask : w.race_mask;
        const int prio = fe ? w.fe_prio : w.race_prio;
        old_mask = sceKernelGetThreadCpuAffinityMask(sceKernelGetThreadId());
        old_prio = sceKernelGetThreadCurrentPriority();
        if (mask) sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask));
        if (prio >= 64 && prio <= 191 && prio != old_prio) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio);
    }
#endif
    Worker::Done d;
    d.keyframe = false;
    d.ns = t0;
    d.sched = sched;
    d.bytes = n;
    const bool ok = decode_record(kind, static_cast<const std::uint8_t*>(body), n, d.t, d.ms);
    if (!ok) {
        d.t = Tick{};
        d.resync = true;
        w.st = State::kWaitKey;
        inproc->request_key();
        std::fprintf(stderr, "[b3live] %s: malformed record (direct), keyframe requested\n", name_.c_str());
    }
    if (w.check && ok) {   // B3_FEED_DIRECT_CHECK: the copy for the check's decoder (every one)
        Worker::Check& c = *w.check;
        if (!inproc->push_copy(kind, body, n, sched)) c.copy_drops.fetch_add(1, std::memory_order_relaxed);
        if (++c.n % std::uint64_t(c.every) == 0) {
            std::lock_guard<std::mutex> l(c.mu);
            if (c.saved.size() < 64) c.saved.emplace(d.t.poll, std::make_pair(d.t, cap_.heads));
        }
    }
    // the model table's additions (append-only), queued with (before) the tick that may use them (as worker_run)
    std::vector<ModelHead> hadd;
    std::vector<Worker::TexAdd> tadd;
    if (cap_.heads.size() > w.heads_seen) {
        hadd.assign(cap_.heads.begin() + std::ptrdiff_t(w.heads_seen), cap_.heads.end());
        w.heads_seen = cap_.heads.size();
    }
    if (cap_.hud.textures.size() != w.tex_seen) {
        for (const auto& kv : cap_.hud.textures)
            if (w.tex_known.insert(kv.first).second) tadd.emplace_back(kv.first, kv.second);
        w.tex_seen = cap_.hud.textures.size();
    }
    {
        std::lock_guard<std::mutex> l(w.mu);
        w.heads_add.insert(w.heads_add.end(), hadd.begin(), hadd.end());
        for (Worker::TexAdd& kv : tadd) w.tex_add.push_back(std::move(kv));
        w.done.push_back(std::move(d));
        w.state = w.st;
    }
    inproc->count_direct(kind);
    b3feedmark::g_phase = b3feedmark::kIdle;
    dl.unlock();
#if defined(__vita__)
    if (old_mask > 0) sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, old_mask);
    if (old_prio >= 64 && old_prio <= 191 && old_prio != sceKernelGetThreadCurrentPriority()) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, old_prio);
#endif
    fp_ctl_write(own_fp);
    if (b3live::event_wake_on()) b3live::wakes().ticks.notify();   // the render loop's "nothing new yet" wait
    w.d_ns.fetch_add(b3live::now_ns() - t0, std::memory_order_relaxed);
    if (w.d_direct.fetch_add(1, std::memory_order_relaxed) % 1800 == 1799) direct_line(false);
    return true;
}

// B3_FEED_DIRECT_CHECK (the decode worker): a record into the check's decoder state; `compare`: a direct record's copy,
// its tick compared with the direct tick kept for its poll (if one was)
void LiveFeed::check_decode(std::uint32_t kind, const std::uint8_t* body, std::size_t n, bool compare) {
    Worker::Check& c = *worker_->check;
    if (kind == b3live::kKeyframe) c.image.clear();
    Tick t;
    if (!c.cap.apply_record(c.image, body, n, t) || !compare) return;
    std::pair<Tick, std::vector<ModelHead>> kept;
    {
        std::lock_guard<std::mutex> l(c.mu);
        const auto it = c.saved.find(t.poll);
        if (it == c.saved.end()) return;
        kept = std::move(it->second);
        c.saved.erase(it);
    }
    c.heads_view.heads = std::move(kept.second);
    std::string what;
    const bool same = same_tick(kept.first, c.heads_view, t, c.cap, &what);
    ++c.compared;
    c.differ += !same;
    if (!same || c.compared % 300 == 1)
        std::fprintf(stderr, "[b3live] WP-F feed direct check (B3_FEED_DIRECT_CHECK %d): %llu direct ticks compared with the queue's decode, %llu "
                             "differ%s%s; %llu copies dropped\n", c.every, (unsigned long long)c.compared, (unsigned long long)c.differ,
                     same ? "" : ": poll differs in ", same ? "" : what.c_str(), (unsigned long long)c.copy_drops.load());
}

void LiveFeed::direct_line(bool at_exit) const {
    if (!worker_) return;
    const Worker& w = *worker_;
    const std::uint64_t dn = w.d_direct.load();
    if (!dn && !at_exit) return;
    std::fprintf(stderr, "[b3live] WP-F feed direct (B3NATIVE_FEED_DIRECT 1)%s: %llu records decoded by the capture worker (%.3f ms a record); not "
                         "taken (queued as before): %llu decoder busy, %llu order (records queued before / not synced), %llu room, %llu keyframes\n",
                 at_exit ? " at exit" : "", (unsigned long long)dn, dn ? double(w.d_ns.load()) * 1e-6 / double(dn) : 0.0,
                 (unsigned long long)w.d_busy.load(), (unsigned long long)w.d_order.load(), (unsigned long long)w.d_room.load(),
                 (unsigned long long)w.d_key.load());
    if (w.check)
        std::fprintf(stderr, "[b3live] WP-F feed direct check (B3_FEED_DIRECT_CHECK %d)%s: %llu compared, %llu differ; %llu copies dropped\n",
                     w.check->every, at_exit ? " at exit" : "", (unsigned long long)w.check->compared, (unsigned long long)w.check->differ,
                     (unsigned long long)w.check->copy_drops.load());
}

// the contact arrays' memo (Capture::RangeMemo, B3_FEED_FAST / B3_FEED_CHECK)
static void memo_report(const Capture& c, const char* name) {
    if (!c.memo_arrays) return;
    const char* f = std::getenv("B3_FEED_FAST");
    std::fprintf(stderr, "[b3live] WP-B feed memo (%s, B3_FEED_FAST %s): %llu contact arrays, %llu kept from the last copy (%.1f%%); check (B3_FEED_CHECK) %llu compared, %llu differ\n",
                 name, f && *f == '0' ? "0" : "1", (unsigned long long)c.memo_arrays, (unsigned long long)c.memo_hits,
                 100.0 * double(c.memo_hits) / double(c.memo_arrays), (unsigned long long)c.memo_checked, (unsigned long long)c.memo_differ);
}

LiveFeed::~LiveFeed() {
    {   // no direct record from here on (a direct decode in progress holds the lock)
        std::lock_guard<std::mutex> g(g_direct_mu);
        if (g_direct == this) g_direct = nullptr;
    }
    direct_line(true);
    handover_line();
    if (worker_) {
        worker_->stop.store(true, std::memory_order_release);
#if defined(__vita__)
        if (worker_->joinable) pthread_join(worker_->th, nullptr);
#else
        if (worker_->th.joinable()) worker_->th.join();
#endif
    }
    if (inproc) inproc->release(pending_);
    b3feedmark::split_report(name_.c_str(), true);
    memo_report(cap_, name_.c_str());
}

void LiveFeed::worker_start() {
    worker_ = std::make_unique<Worker>();
    view_.heads = cap_.heads;   // (empty at the first drain: as the decoder has it)
    view_.hud.textures = cap_.hud.textures;
    worker_->heads_seen = cap_.heads.size();
    worker_->tex_seen = cap_.hud.textures.size();
    for (const auto& kv : cap_.hud.textures) worker_->tex_known.insert(kv.first);
    worker_->state = state_;
    worker_->st = state_;
    if (const char* e = std::getenv("B3_FEED_DIRECT_CHECK"); e && std::atoi(e) > 0 && feed_direct_env()) {
        worker_->check = std::make_unique<Worker::Check>();
        worker_->check->every = std::atoi(e);
    }
#if defined(__vita__)
    worker_->base_prio = sceKernelGetThreadCurrentPriority();
    // the decode wants more than the default pthread stack: 1 MB (the start hook pins only a 16 MB stack to the game's
    // core)
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, std::size_t{1} << 20);
    worker_->joinable = pthread_create(&worker_->th, &a, [](void* p) -> void* { static_cast<LiveFeed*>(p)->worker_run(); return nullptr; }, this) == 0;
    pthread_attr_destroy(&a);
    if (!worker_->joinable) {
        std::fprintf(stderr, "[b3live] %s: the feed decode worker did not start: decoding on the render thread\n", name_.c_str());
        worker_.reset();
        return;
    }
#else
    worker_->th = std::thread([this] { worker_run(); });
#endif
    std::fprintf(stderr, "[b3live] %s: feed decode on a worker thread (natfps R3)\n", name_.c_str());
    if (feed_direct_env() && inproc) {   // live.h direct_submit
        std::lock_guard<std::mutex> g(g_direct_mu);
        if (!g_direct) {
            g_direct = this;
            std::fprintf(stderr, "[b3live] %s: WP-F the capture worker decodes its records itself when it can (B3NATIVE_FEED_DIRECT 1%s)\n",
                         name_.c_str(), worker_->check ? ", check on" : "");
        }
    }
}

void LiveFeed::worker_run() {
    Worker& w = *worker_;
    b3live::fe_cores::Placement fe_place;   // b3live/fe_cores.h: outside a race core 0 too, at its own priority
    FeedLockBoost lock_boost;   // B3NATIVE_FEED_LOCK_BOOST; above: off unless set below
#if defined(__vita__)
    // B3NATIVE_FEED_CORE=<0..3> (default 3 since capc: core 2 was 85% busy with the audio worker, this decoder, the
    // capture and effects workers; any other value: where the start hook put it): the worker's user core.
    const b3live::CoreSpec spec = b3live::core_spec(std::getenv("B3NATIVE_FEED_CORE"), "013");
    unsigned mask = spec.mask;
    if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) {
        const unsigned alt = (mask & 0x80000u) ? ((mask & ~0x80000u) | 0x40000u) : 0u;
        std::printf("[b3live] feed decode worker: mask 0x%x refused, 0x%x instead\n", mask, alt);
        mask = alt && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(alt)) >= 0 ? alt : 0u;
    }
    char ctext[16];
    int down = 1;
    if (const char* e = std::getenv("B3NATIVE_FEED_PRIO"); e && *e) down = std::atoi(e);
    const int prio = w.base_prio;
    int now = prio;
    if (down != 0 && prio + down >= 64 && prio + down <= 191 && sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio + down) >= 0)
        now = prio + down;
    std::printf("[b3live] feed decode worker: core %s, priority %d (the render thread's %d)\n", b3live::core_text(mask, ctext), now, prio);
    std::fflush(stdout);
    b3live::thread_label("feed");   // the meter's thread map
    fe_place.set("feed decode worker", mask, now, now);
    // FE-4's two placements both use `now` as the priority (set just above), so `now` is what each section's raise
    // restores, in a race and in the front end alike
    lock_boost = FeedLockBoost::make(prio, now);
    w.race_mask = fe_place.race_mask;   // B3NATIVE_FEED_DIRECT_PLACE's
    w.race_prio = fe_place.race_prio;
    w.fe_mask = fe_place.fe_mask;
    w.fe_prio = fe_place.fe_prio;
#elif defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // as the render thread (inproc.cpp render_main)
#endif
#if defined(__vita__)
    b3feedmark::g_tid = sceKernelGetThreadId();   // vita_main's feed sampler (B3VITA_FPROF)
#endif
    w.fpc = fp_ctl_read();   // a direct decode runs under these bits (read before the first record: dmu orders it)
    std::vector<ModelHead> hadd;
    std::vector<Worker::TexAdd> tadd;
    const bool wake = b3live::event_wake_on();   // b3live/wake.h: woken at push / the render thread's take
    b3live::Wakes& wk = b3live::wakes();
    while (!w.stop.load(std::memory_order_acquire)) {
        const std::uint32_t rec_seen = wake ? wk.records.ticket() : 0u;
        const std::uint32_t room_seen = wake ? wk.room.ticket() : 0u;
        const bool closed = inproc->closed();   // before take(): closed and nothing left = every record seen
        if (b3live::InprocRecord* got = inproc->take()) {
            if (!pending_) pending_ = got;
            else { b3live::InprocRecord* e = pending_; while (e->next) e = e->next; e->next = got; }
        }
        if (!pending_) {
            if (closed) {
                std::lock_guard<std::mutex> dl(w.dmu);   // (a direct decode's tick queued first)
                const FeedLockRaise raise(lock_boost);
                std::lock_guard<std::mutex> l(w.mu);
                w.st = w.state = State::kEnded;
                break;
            }
            if (wake) wk.records.wait(rec_seen, 5000);   // until a record (5 ms at most)
            else std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        bool full;   // kWorkerAhead decoded and not taken yet: the records wait (raw, in pending_)
        {
            const FeedLockRaise raise(lock_boost);
            std::lock_guard<std::mutex> l(w.mu);
            full = w.done.size() >= worker_ahead();
        }
        if (full) {
            if (wake) wk.room.wait(room_seen, 5000);   // until the render thread takes ticks (5 ms at most)
            else std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        b3live::InprocRecord* r = pending_;
        pending_ = r->next;
        if (r->copy) {   // B3_FEED_DIRECT_CHECK: a direct record's copy, for the check's decoder only
            if (w.check) check_decode(r->kind, r->body(), r->size, true);
            inproc->release_one(r);
            continue;
        }
        fe_place.apply();
        handover_check(*r);
        std::unique_lock<std::mutex> dl(w.dmu);   // the decoder state (a direct decode holds it too)
        if (w.st != State::kSynced) {
            if (r->kind != b3live::kKeyframe) {   // after a drop: up to the next keyframe
                inproc->real_done();
                dl.unlock();
                inproc->release_one(r);
                continue;
            }
            if (w.st == State::kNoWriter) std::fprintf(stderr, "[b3live] %s: in-process feed, first record\n", name_.c_str());
            w.st = State::kSynced;
            image_.clear();
        }
        Worker::Done d;
        d.keyframe = r->kind == b3live::kKeyframe;
        d.ns = r->ns;
        d.sched = r->sched;
        d.bytes = r->size;
        const bool ok = decode_record(r->kind, r->body(), r->size, d.t, d.ms);
        if (!ok) {
            d.t = Tick{};
            d.resync = true;
            w.st = State::kWaitKey;
            inproc->request_key();
            std::fprintf(stderr, "[b3live] %s: malformed record, keyframe requested\n", name_.c_str());
        }
        if (w.check) check_decode(r->kind, r->body(), r->size, false);   // the check's decoder sees every record
        w.d_queued.fetch_add(1, std::memory_order_relaxed);
        // the model table's additions (append-only), queued with (before) the tick that may use them
        hadd.clear();
        tadd.clear();
        if (cap_.heads.size() > w.heads_seen) {
            hadd.assign(cap_.heads.begin() + std::ptrdiff_t(w.heads_seen), cap_.heads.end());
            w.heads_seen = cap_.heads.size();
        }
        if (cap_.hud.textures.size() != w.tex_seen) {
            for (const auto& kv : cap_.hud.textures)
                if (w.tex_known.insert(kv.first).second) tadd.emplace_back(kv.first, kv.second);
            w.tex_seen = cap_.hud.textures.size();
        }
        {
            const FeedLockRaise raise(lock_boost);
            std::lock_guard<std::mutex> l(w.mu);
            w.heads_add.insert(w.heads_add.end(), hadd.begin(), hadd.end());
            for (Worker::TexAdd& kv : tadd) w.tex_add.push_back(std::move(kv));
            w.done.push_back(std::move(d));
            w.state = w.st;
        }
        inproc->real_done();   // this record's tick is queued (a direct decode may follow it now)
        dl.unlock();
        if (wake) wk.ticks.notify();   // the render loop's "nothing new yet" wait
        // released once its tick can be taken: the feed's queued bytes reach 0 only when every tick is drainable
        // (loadlag1's b3r_scene_wait reads them)
        inproc->release_one(r);
        b3feedmark::g_phase = b3feedmark::kIdle;
    }
}

int LiveFeed::drain_worker() {
    Worker& w = *worker_;
    State st;
    std::vector<ModelHead> hadd;
    std::vector<Worker::TexAdd> tadd;
    // Off: one cached flag, no clock read.
    static const bool lf_split = b3live::longframe_split_on();
    const std::uint64_t lk0 = lf_split ? b3live::now_ns() : 0;
    const b3live::LoopStallMark stall0 = b3live::loop_stall_mark();
    std::uint64_t stall_w1 = 0, stall_c1 = 0;
    bool stalled = false;
    {
        std::lock_guard<std::mutex> l(w.mu);
        stalled = b3live::loop_stall_take(stall0, stall_w1, stall_c1);   // (the end taken under the lock, the line after it)
        if (lf_split) b3live::loop_phase_add(b3live::kLpFeedLock, b3live::now_ns() - lk0);
        w.taken.swap(w.done);   // (w.done gets the cleared vector back: its capacity reused)
        hadd.swap(w.heads_add);
        tadd.swap(w.tex_add);
        st = w.state;
    }
    if (stalled)   // printed with Worker::mu let go (the decode worker never waits on the line's printf)
        b3live::loop_stall_report("feed lock", "drain_worker: Worker::mu (the decode worker inside its section)", stall0.w, stall_w1, stall0.c,
                                  stall_c1);
    if (!w.taken.empty() && b3live::event_wake_on()) b3live::wakes().room.notify();   // a full decoder goes on
    view_.heads.insert(view_.heads.end(), hadd.begin(), hadd.end());
    for (Worker::TexAdd& kv : tadd) view_.hud.textures.emplace(kv.first, std::move(kv.second));
    int n = 0;
    for (Worker::Done& d : w.taken) {
        if (d.keyframe) ++keyframes;
        if (d.resync) { ++resyncs; seg_.active = false; continue; }
        publish(std::move(d.t), d.ms, d.bytes, d.ns, d.sched);
        ++n;
    }
    w.taken.clear();
    state_ = st;
    return n;
}

// SIXTY-OPT FEED_KICK (live.h fx_feed_kick): the inputs as view.cpp frame_at copies them into spark_next /
// particle_next
void LiveFeed::fx_feed_kick(Effects& fx) {
    if (!Effects::feed_kick_on() || !worker_) return;
    SparkTickIn s;
    ParticleTickIn p;
    bool any = false;
    {
        Worker& w = *worker_;
        std::lock_guard<std::mutex> l(w.mu);
        for (const Worker::Done& d : w.done) {
            if (d.resync) continue;
            const Tick& b = d.t;
            if (b.host_hold || (seg_.active && !race_tick(b))) break;   // (push() publishes the previous tick's state)
            const ContactFx& nc = b.contact;
            s.valid = b.effects_valid && b.effects_on && nc.sparks_valid;
            if (s.valid) {
                std::memcpy(s.statics, nc.spark_statics, sizeof s.statics);
                std::memcpy(s.d1e31a20, nc.spark_d1e31a20, sizeof s.d1e31a20);
                s.cam_index = nc.cam_index;
                s.history_valid = nc.history_valid;
                s.history = nc.history;
                for (int k = 0; k < 6; ++k) s.sparks[k] = nc.sparks[k];
                s.cam914[0] = b.trail_cam[5][0];
                s.cam914[1] = b.trail_cam[5][1];
                s.cam914[2] = b.trail_cam[5][2];
                s.cam914[3] = b.trail_cam[4][2];
            }
            p.valid = b.effects_valid && b.effects_on && nc.particles_valid && nc.particle_prog && nc.particle_cam;
            if (p.valid) {
                p.skip = nc.particle_skip;
                p.crash = nc.scrapes_valid && nc.scrape_gate;
                p.prog = nc.particle_prog;
                p.cam = nc.particle_cam;
                for (int k = 0; k < 24; ++k) p.arrays[k] = nc.particles[k];
            }
            any = true;
            break;
        }
    }
    if (any) fx.feed_kick(s, p);
}

void VehicleMotion::apply(Tick& t) {
    const auto key = [](const Vehicle& v) { return std::uint64_t(v.id) << 32 | v.data; };
    const auto moved = [](const Mem& m, const Vehicle& v) {
        for (int k = 0; k < 3; ++k) if (std::fabs(v.main.r[3][k] - m.pos[k]) > 1e-5f) return true;
        return false;
    };
    bool world = false;   // something moves in this tick: the game is running
    for (const Vehicle& v : t.vehicles) {
        const auto it = mem_.find(key(v));
        if (it != mem_.end() && moved(it->second, v)) { world = true; break; }
    }
    for (Vehicle& v : t.vehicles) {
        auto [it, fresh] = mem_.try_emplace(key(v));
        Mem& m = it->second;
        const float* p = v.main.r[3];
        if (fresh) {
            std::memcpy(m.pos, p, sizeof m.pos);
            m.poll = t.poll;
            m.now = t.now;
        } else if (moved(m, v)) {
            const std::uint32_t gap = t.poll - m.poll;
            // the time between: the game's own timer (gWorld+0x20: a 50 Hz disc's ticks are 1/50 s), else the polls at
            // 60
            const float dn = t.now - m.now;
            // (CATCHUP, tools/native/catchup.h: a catch-up record is 2-4 steps of 1/30 s after the one before: up to
            // 0.133 s)
            const float dt = dn > 0.001f && dn < 0.2f ? dn : float(gap) / 60.0f;
            float vel[3], s2 = 0;
            for (int k = 0; k < 3; ++k) {
                vel[k] = gap > 0 ? (p[k] - m.pos[k]) / dt : 0.0f;
                s2 += vel[k] * vel[k];
            }
            m.known = gap >= 1 && gap <= 4 && s2 < 150.0f * 150.0f;
            if (m.known) std::memcpy(m.vel, vel, sizeof m.vel);
            else std::memset(m.vel, 0, sizeof m.vel);
            std::memcpy(m.pos, p, sizeof m.pos);
            m.poll = t.poll;
            m.now = t.now;
            m.still = 0;
        } else if (world && ++m.still >= 3) {   // the others move, this one does not: stopped
            std::memset(m.vel, 0, sizeof m.vel);
            m.known = true;
            m.poll = t.poll;
            m.now = t.now;
        }
        m.seen = t.poll;
        std::memcpy(v.motion, m.vel, sizeof v.motion);
        v.motion_known = m.known;
    }
    if (!t.vehicles.empty())
        for (auto it = mem_.begin(); it != mem_.end();)
            it = t.poll - it->second.seen > 600u ? mem_.erase(it) : std::next(it);
}

long LiveFeed::index_of_poll(std::uint32_t poll) const {
    for (std::size_t k = ticks_.size(); k-- > 0;)
        if (ticks_[k].poll == poll) return long(base_ + k);
    return -1;
}

int LiveFeed::drain(int max_records) {
    if (inproc && !worker_decided_) {   // natfps R3
        worker_decided_ = true;
        int on = worker;
        if (on < 0) {
            const char* e = std::getenv("B3NATIVE_FEED_WORKER");
            if (e && *e) on = std::atoi(e) != 0 ? 1 : 0;
#if defined(__vita__) && defined(B3_NATIVE_MODE) && B3_NATIVE_MODE
            else on = 1;
#else
            else on = 0;
#endif
        }
        if (on && b3asset::hd_textures()) {   // its texture lookups and prefetch are one thread's
            on = 0;
            std::fprintf(stderr, "[b3live] %s: HD pack on: the feed decode stays on the render thread\n", name_.c_str());
        }
        if (on) worker_start();
    }
    if (worker_) return drain_worker();
    if (inproc) return drain_inproc(max_records);
    if (state_ == State::kEnded) return 0;
    if (state_ == State::kNoWriter) {
        const std::uint64_t now = b3live::now_ns();
        if (now < next_open_ns_) return 0;
        next_open_ns_ = now + 250000000ull;
        if (!map_.open(name_, nullptr)) return 0;
        b3live::Header* h = map_.header();
        const std::uint64_t head = h->head.load(std::memory_order_acquire), key = h->key_at.load(std::memory_order_acquire);
        if (key != b3live::kNoKey && head - key <= h->capacity) {   // the latest keyframe is still in the ring
            pos_ = key;
            state_ = State::kSynced;
            image_.clear();
        } else {
            request_at_ = head;
            h->want_key.store(1, std::memory_order_release);
            state_ = State::kWaitKey;
        }
        std::fprintf(stderr, "[b3live] %s: writer found (%llu MB ring), %s\n", name_.c_str(),
                     static_cast<unsigned long long>(h->capacity >> 20), state_ == State::kSynced ? "starting at its keyframe" : "keyframe requested");
    }
    b3live::Header* h = map_.header();
    if (state_ == State::kWaitKey) {
        const std::uint64_t key = h->key_at.load(std::memory_order_acquire);
        if (key == b3live::kNoKey || key < request_at_) {
            const std::uint64_t now = b3live::now_ns();
            if (h->closed.load(std::memory_order_acquire)) state_ = State::kEnded;
            else if (now >= next_alive_ns_) { next_alive_ns_ = now + 1000000000ull; if (!b3live::writer_alive(h)) state_ = State::kEnded; }
            return 0;
        }
        pos_ = key;
        state_ = State::kSynced;
        image_.clear();
    }
    int n = 0;
    b3live::RecordHead rh{};
    auto resync = [&](const char* what) {
        ++resyncs;
        h->reader_resyncs.fetch_add(1, std::memory_order_relaxed);
        request_at_ = h->head.load(std::memory_order_acquire);
        h->want_key.store(1, std::memory_order_release);
        state_ = State::kWaitKey;
        seg_.active = false;
        std::fprintf(stderr, "[b3live] %s: %s at %llu, keyframe requested\n", name_.c_str(), what, static_cast<unsigned long long>(pos_));
    };
    while (n < max_records) {
        const int r = b3live::next_record(map_, pos_, rh, body_);
        if (r == 0) {
            if (h->closed.load(std::memory_order_acquire) && pos_ == h->head.load(std::memory_order_acquire)) state_ = State::kEnded;
            else if (const std::uint64_t now = b3live::now_ns(); now >= next_alive_ns_) {   // a game that ended without closing
                next_alive_ns_ = now + 1000000000ull;
                if (!b3live::writer_alive(h) && pos_ == h->head.load(std::memory_order_acquire)) {
                    std::fprintf(stderr, "[b3live] %s: the writer's process ended without closing the feed\n", name_.c_str());
                    state_ = State::kEnded;
                }
            }
            break;
        }
        if (r < 0) { resync("reader lapped"); break; }   // we fell a whole ring behind (or read a torn record)
        if (!decode(rh.kind, reinterpret_cast<const std::uint8_t*>(body_.data()), body_.size(), rh.ns)) { resync("malformed record"); break; }
        ++n;
    }
    h->reader_pos.store(pos_, std::memory_order_relaxed);
    return n;
}

// One record into the image and the kept ticks (both sources).
bool LiveFeed::decode(std::uint32_t kind, const std::uint8_t* body, std::size_t n, std::uint64_t ns, std::uint64_t sched) {
    if (kind == b3live::kKeyframe) ++keyframes;
    Tick t;
    float ms = 0;
    if (!decode_record(kind, body, n, t, ms)) return false;
    publish(std::move(t), ms, n, ns, sched);
    return true;
}

bool LiveFeed::decode_record(std::uint32_t kind, const std::uint8_t* body, std::size_t n, Tick& t, float& ms) {
    const std::uint64_t t0 = b3live::now_ns();   // perf
    if (b3feedmark::split_on()) b3feedmark::split_begin();
    if (kind == b3live::kKeyframe) image_.clear();
    if (!cap_.apply_record(image_, body, n, t)) { b3feedmark::mark(b3feedmark::kHand); return false; }
    ms = float(double(b3live::now_ns() - t0) * 1e-6) * (race_tick(t) ? -1.0f : 1.0f);
    // b3live/hud_prewarm.h; B3NATIVE_HUD_KEYS_CACHE / B3NATIVE_HUD_GSMEM_REUSE, default 0: nothing: the keys file's
    // textures the game thread grabbed, decoded ahead of their first use (4 a record; after the tick)
    if (b3live::hud_prewarm::keys_on() || b3live::hud_prewarm::gsmem_reuse()) cap_.hud.prewarm(image_, 4);
    if (b3feedmark::split_on()) {
        b3feedmark::split_end(race_tick(t));
        b3feedmark::split_report(name_.c_str(), false);
    }
    static std::uint64_t memo_records = 0;   // the decoder thread's
    if (++memo_records % 3600 == 0) memo_report(cap_, name_.c_str());   // every ~2 minutes of ticks
    b3feedmark::mark(b3feedmark::kHand);
    return true;
}

void LiveFeed::publish(Tick&& t, float ms, std::size_t n, std::uint64_t ns, std::uint64_t sched) {
#if defined(__vita__)
    // a statistic only (live.cpp's decode summary): on the Vita at most 64 K samples, reserved once (no regrowth copies
    // of a vector of up to 16 MB on the frame loop)
    constexpr std::size_t kDecodeSamples = 1u << 16;
    if (decode_ms.capacity() < kDecodeSamples) decode_ms.reserve(kDecodeSamples);
#else
    constexpr std::size_t kDecodeSamples = 4u << 20;
#endif
    if (decode_ms.size() < kDecodeSamples) decode_ms.push_back(ms);
    ++records;
    b3perf::count(b3perf::kRecords);   // natperf R1
    b3perf::count(b3perf::kFeedBytes, n);
    if (verify) {
        const auto it = verify_index.find(t.poll);
        std::string what;
        if (it == verify_index.end()) ++verify_missing;
        else if (same_tick(t, models(), verify->ticks[it->second], *verify, &what)) ++verified;
        else if (++verify_differ <= 5) std::fprintf(stderr, "[b3live] verify: poll %u differs (%s)\n", t.poll, what.c_str());
    }
    push(std::move(t), ns, sched);
}

// the in-process feed. Records arrive in order and are never overwritten, so the only keyframe is the producer's first
// (or one after a dropped record, over the feed's byte cap).
int LiveFeed::drain_inproc(int max_records) {
    if (state_ == State::kEnded) return 0;
    const bool closed = inproc->closed();   // before take(): closed and nothing left = every record seen
    if (b3live::InprocRecord* got = inproc->take()) {
        if (!pending_) pending_ = got;
        else { b3live::InprocRecord* e = pending_; while (e->next) e = e->next; e->next = got; }
    }
    int n = 0;
    while (pending_ && n < max_records) {
        b3live::InprocRecord* r = pending_;
        pending_ = r->next;
        if (state_ != State::kSynced) {
            if (r->kind != b3live::kKeyframe) { inproc->release_one(r); continue; }   // after a drop: up to the next keyframe
            if (state_ == State::kNoWriter) std::fprintf(stderr, "[b3live] %s: in-process feed, first record\n", name_.c_str());
            state_ = State::kSynced;
            image_.clear();
        }
        handover_check(*r);
        const bool ok = decode(r->kind, r->body(), r->size, r->ns, r->sched);
        inproc->release_one(r);
        if (!ok) {
            ++resyncs;
            state_ = State::kWaitKey;
            seg_.active = false;
            inproc->request_key();
            std::fprintf(stderr, "[b3live] %s: malformed record, keyframe requested\n", name_.c_str());
            continue;
        }
        ++n;
    }
    if (!pending_ && closed && state_ != State::kEnded) state_ = State::kEnded;
    return n;
}

std::optional<LiveFeed::Seg> LiveFeed::segment_at(std::size_t idx) const {
    if (seg_.id && idx >= seg_.first) return seg_;
    for (auto it = past_.rbegin(); it != past_.rend(); ++it)
        if (idx >= it->first && idx <= it->last_race + kGapTicks) return *it;
    return std::nullopt;
}

void LiveFeed::push(Tick&& t, std::uint64_t ns, std::uint64_t sched) {
    const std::size_t idx = base_ + ticks_.size();
    ++ticks_total;
    if (race_tick(t)) {
        if (!seg_.active || t.route_size != seg_.route_size || t.route_units != seg_.route_units || idx - seg_.last_race > kGapTicks) {
            if (seg_.id) {   // (kept for a late offscreen shot of one of its ticks: segment_at)
                past_.push_back(seg_);
                if (past_.size() > kPastSegments) past_.pop_front();
            }
            seg_ = Seg{true, seg_.id + 1, idx, idx, t.route_size, t.route_units, 0};
        }
        seg_.last_race = idx;
        ++seg_.race_ticks;
    } else if (seg_.active && idx - seg_.last_race <= kGapTicks && !ticks_.empty()) {
        // a gap inside a race (pause, camera cut): the last race state, as capture.cpp fills segment gaps
        const auto poll = t.poll, vb = t.vblank;
        t = ticks_.back();
        t.poll = poll;
        t.vblank = vb;
    } else if (seg_.active) {
        seg_.active = false;
    }
    if (t.host_hold && !ticks_.empty()) {
        // tools/native/save_screens.h: the game is on its AUTOSAVE page and the player is not to see it: this tick
        // shows what the previous one did (the page's own draws are dropped), as a gap inside a race does above
        const auto poll = t.poll, vb = t.vblank;
        const auto skip = t.skip_hint;
        const HostRaceTime race_time = t.race_time;
        const HostPaintSel paint_sel = t.paint_sel;   // paintsel
        const std::uint8_t replay = t.replay;         // replayview
        const HostElimTimer elim_timer = t.elim_timer;
        const HostGear gear = t.gear;   // gearbox
        t = ticks_.back();
        t.poll = poll;
        t.vblank = vb;
        t.skip_hint = skip;
        t.race_time = race_time;   // todrace
        t.paint_sel = paint_sel;   // paintsel
        t.replay = replay;         // replayview
        t.elim_timer = elim_timer;
        t.gear = gear;   // gearbox
        t.host_hold = true;
    }
    if (!warned_unbound_ && t.hud && t.hud->stats.unbound_texture) {   // text would draw as solid blocks
        warned_unbound_ = true;
        std::fprintf(stderr, "[b3live] %s: poll %u: %u textured 2D triangles without a raster (the game's SetTexture calls not all"
                     " captured: a SetTexture path the capture does not hook?)\n", name_.c_str(), t.poll, t.hud->stats.unbound_texture);
    }
    if (!noted_movie_not_tile_ && t.hud && t.hud->stats.movie_not_tile) {
        noted_movie_not_tile_ = true;
        std::printf("[b3live] CNAV-SQ %s: poll %u: %u textured 2D triangles drawn while a movie object was current kept their own"
                    " texture (not movie tiles: a texture set since the tile's Resume; B3_HUD_MOVIE_TILE_TEX=0: tiles as before)\n",
                    name_.c_str(), t.poll, t.hud->stats.movie_not_tile);
        std::fflush(stdout);
    }
    GarageCam::instance().on_tick(t);   // the car pages' view (no input: 0 0)
    OrbitCam::instance().on_tick(t);    // the race chase view's look (no input: 0 0)
    FinishCam::instance().on_tick(t);   // the set pieces after the finish (FINISH CAMERA; off: none)
    ReplayCams::instance().on_tick(t);  // the replay viewer's angles (only while the game's replay plays)
#if !defined(__vita__)
    motion_.apply(t);   // the vehicles' velocities (Vehicle::motion)
#endif
    ticks_.push_back(std::move(t));
    ns_.push_back(ns);
    sched_.push_back(sched);
    bytes_of_.push_back(tick_bytes(ticks_.back()));   // trafmem
    bytes_ += bytes_of_.back();
    if (on_push) on_push(ticks_.back());
    trim();
}

// live.h note_shown
void LiveFeed::note_shown(double x) {
    static const bool on = [] { const char* e = std::getenv("B3NATIVE_DROP_PICTURES"); return !(e && *e == '0'); }();
    if (!on || ticks_.empty()) return;
    x = std::min(x, double(last()));   // (the display may run past the newest tick: frontend_frame clamps it there)
    if (!(x >= 2.0)) return;
    const std::size_t floor = std::size_t(x) - 2;
    for (std::size_t i = std::max(pic_done_, base_); i < floor && i - base_ < ticks_.size(); ++i) {
        const Tick& t = ticks_[i - base_];
        if (!t.hud || t.hud.use_count() != 1 || t.hud->videos.empty()) continue;
        auto& hf = const_cast<HudFrame&>(*t.hud);   // (this tick's alone: no other holder can see it change)
        for (HudVideo& v : hf.videos) v.picture.reset();
    }
    pic_done_ = std::max(pic_done_, floor);
}

// B3NATIVE_MEM_LOG's feed part
LiveFeed::Mem LiveFeed::mem() const {
    Mem m;
    std::unordered_set<const void*> seen;
    auto once = [&seen](const void* p) { return p != nullptr && seen.insert(p).second; };
    m.ticks = ticks_.size();
    for (const Tick& t : ticks_) {
        m.tick_bytes += sizeof(Tick) + t.vehicles.capacity() * sizeof(Vehicle) + t.props.capacity() * sizeof(Prop) +
                        t.hidden.capacity() * 2 + t.anim.capacity() * sizeof(AnimMaterial) +
                        t.trails.capacity() * sizeof(t.trails[0]);
        for (const auto& e : t.trails) if (once(e.get())) m.fx_bytes += sizeof(TrailEmitter);
        for (const auto& s : t.contact.sparks) if (once(s.get())) m.fx_bytes += sizeof(SparkArrayState);
        for (const auto& s : t.contact.popcorn) if (once(s.get())) m.fx_bytes += sizeof(PopcornArrayState);
        for (const auto& s : t.contact.particles) if (once(s.get())) m.fx_bytes += sizeof(ParticleArrayState);
        if (const HudFrame* h = t.hud.get(); once(h)) {
            m.hud_bytes += sizeof(HudFrame) + h->draws.capacity() * sizeof(HudDraw) + h->objects.capacity() * sizeof(HudObject) +
                           h->components.capacity() * sizeof(HudComponent) + h->markers.capacity() * sizeof(HudMarker) +
                           h->videos.capacity() * sizeof(HudVideo);
            for (const HudDraw& d : h->draws) m.hud_bytes += d.tri.capacity() * sizeof(HudVertex);
            for (const HudVideo& v : h->videos)
                if (once(v.picture.get())) { ++m.pictures; m.picture_bytes += sizeof(HudPicture) + v.picture->px_bytes(); }
        }
    }
    for (const auto& [k, tex] : models().hud.textures)
        if (tex) { ++m.hud_tex; m.hud_tex_bytes += sizeof(HudTexture) + tex->rgba.capacity(); }
    if (inproc) m.queued_bytes = inproc->queued_bytes();
    if (worker_) {
        std::lock_guard<std::mutex> l(worker_->mu);
        m.ahead = worker_->done.size();
    }
    return m;
}


// live.h
void LiveFeed::movie_drop(std::size_t& pictures, std::size_t& mapped, std::size_t& handed) {
    mapped = 0;
    if (!worker_) pictures = cap_.hud.drop_pictures(&mapped);   // (one thread: the decoder's map is the render thread's)
    else {
        std::lock_guard<std::mutex> dl(worker_->dmu);   // the decoder's state (cap_)
        pictures = cap_.hud.drop_pictures(&mapped);
    }
    handed = b3host::movie_pictures().drop_handed();
}

// REL-2 MEM-EVICT (live.h)
HudDecoder::Evict LiveFeed::hud_evict(std::uint32_t keep, bool next_epoch, std::size_t min_bytes, const std::vector<std::uint32_t>& protect,
                                      std::uint64_t& rd_same, std::uint64_t& rd_differ) {
    std::vector<std::uint64_t> gone;
    HudDecoder::Evict e;
    if (!worker_) {   // (one thread: the decoder's map is the render thread's)
        e = cap_.hud.evict_old(image_, keep, next_epoch, min_bytes, protect, gone);
        rd_same = cap_.hud.redecoded_same;
        rd_differ = cap_.hud.redecoded_differ;
        return e;
    }
    Worker& w = *worker_;
    {
        std::lock_guard<std::mutex> dl(w.dmu);   // the decoder's state (image_, cap_) and its known keys
        e = cap_.hud.evict_old(image_, keep, next_epoch, min_bytes, protect, gone);
        for (const std::uint64_t k : gone) w.tex_known.erase(k);
        w.tex_seen = cap_.hud.textures.size();
        rd_same = cap_.hud.redecoded_same;
        rd_differ = cap_.hud.redecoded_differ;
        if (!gone.empty()) {   // (additions queued before the eviction and not drained yet: never hand a dropped key
                               // over; under dmu
            const std::unordered_set<std::uint64_t> g(gone.begin(), gone.end());
            std::lock_guard<std::mutex> l(w.mu);
            w.tex_add.erase(std::remove_if(w.tex_add.begin(), w.tex_add.end(), [&g](const Worker::TexAdd& kv) { return g.count(kv.first) != 0; }),
                            w.tex_add.end());
        }
    }
    if (gone.empty()) return e;
    for (const std::uint64_t k : gone) view_.hud.textures.erase(k);
    return e;
}

// a decoded tick's own bytes (its vectors; the shared records -- HUD, settings, fonts, trails -- are shared with the
// ticks around it and not counted)
std::size_t LiveFeed::tick_bytes(const Tick& t) {
    return sizeof(Tick) + t.vehicles.capacity() * sizeof(Vehicle) + t.hidden.capacity() * sizeof(std::uint16_t) +
           t.props.capacity() * sizeof(Prop) + t.anim.capacity() * sizeof(AnimMaterial) +
           t.trails.capacity() * sizeof(std::shared_ptr<const TrailEmitter>);
}

std::atomic<bool>& feed_hold_full() { static std::atomic<bool> f{false}; return f; }
std::atomic<std::uint32_t>& feed_hold_poll() { static std::atomic<std::uint32_t> p{0xFFFFFFFFu}; return p; }
std::atomic<std::size_t>& feed_tick_bytes() { static std::atomic<std::size_t> b{0}; return b; }

void LiveFeed::trim() {
    // (a longer keep_ticks holds race ticks only: a front-end tick carries the movie's captured picture, so 3600 of
    // them would hold gigabytes) (a race tick a pending shot still needs is kept past keep_ticks, up to kHoldCap)
    bool held = false;   // the hold is what keeps the oldest tick
#if defined(__vita__)
    constexpr std::size_t kTrimFloor = 0;
#else
    constexpr std::size_t kTrimFloor = 64;
#endif
    while (ticks_.size() > std::max<std::size_t>(keep_ticks, kTrimFloor) || (ticks_.size() > kWindowTicks && !(seg_.active && base_ >= seg_.first)) ||
           (ticks_.size() > kWindowTicks && bytes_ > hold_wait_bytes())) {
        const bool race_trim = !(ticks_.size() > kWindowTicks && !(seg_.active && base_ >= seg_.first));
        const bool hold = race_trim && ticks_.front().poll >= hold_poll.load(std::memory_order_relaxed);
        if (race_trim && hold_keeps(ticks_.front().poll, hold_poll.load(std::memory_order_relaxed), ticks_.size(), bytes_)) { held = true; break; }
        if (hold && !warned_hold_) {
            warned_hold_ = true;
            std::fprintf(stderr, "[b3live] %s: the shot hold reached %zu ticks (%zu MB): a later shot's bloom warm-up may be short\n", name_.c_str(),
                         ticks_.size(), bytes_ >> 20);
        }
        ticks_.pop_front(); ns_.pop_front(); sched_.pop_front(); ++base_;
        bytes_ -= bytes_of_.front();
        bytes_of_.pop_front();
    }
    feed_hold_full().store(hold_full(held, bytes_), std::memory_order_release);
    feed_hold_poll().store(hold_poll.load(std::memory_order_relaxed), std::memory_order_release);
    feed_tick_bytes().store(ticks_.empty() ? 0 : bytes_ / ticks_.size(), std::memory_order_release);
}

}  // namespace b3replay
