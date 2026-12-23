// the race route's load on worker threads (B3NATIVE_FAST_ROUTE, default 1).
//    (b3gfx::Device::prepare_texture: the backend's CPU half of create_texture) as soon as the high model's table is
//    read, while the decode worker reads the LOD model;
//    its models decoded (b3view::decode_car_model) or its paint atlases decoded, their textures converted;
#ifndef B3REPLAY_FASTROUTE_H
#define B3REPLAY_FASTROUTE_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#if defined(__GLIBC__) || defined(__vita__)
#include <malloc.h>
#endif

#include "b3asset/gs_memory.h"
#include "b3asset/model.h"
#include "b3live/clock.h"
#include "b3gfx/b3gfx.h"
#include "b3live/core_mask.h"
#include "../b3view/scene.h"
#include "loadarena.h"   // B3NATIVE_LOAD_ARENA: the workers' large buffers in the load arena

#if defined(__vita__)
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>
#endif

namespace b3replay {
namespace fastroute {

inline bool on() {
    static const bool v = [] { const char* e = std::getenv("B3NATIVE_FAST_ROUTE"); return e && *e && *e != '0'; }();   // default off (crashes on the Vita: core dumps)
    return v;
}
inline int env_int(const char* name, int dflt) {
    const char* e = std::getenv(name);
    return e && *e ? std::atoi(e) : dflt;
}
inline std::uint64_t now_ns() { return b3live::clock_ns(); }   // FE-9 A6 (b3live/clock.h)
// the heap in use (malloc's statistics: bytes; 0 where there are none). the arenas' block carved from the heap at the
// start (B3NATIVE_LOAD_ARENA 1) left out.
inline std::size_t heap_used() {
#if defined(__GLIBC__)
    return ::mallinfo2().uordblks;
#elif defined(__vita__)
    const std::size_t u = std::size_t(::mallinfo().uordblks), cut = loadarena::carved();
    return (u > cut ? u - cut : 0) + loadarena::top_inuse();
#else
    return 0;
#endif
}
// the heap the workers' results may fill up to (bytes; 0: no bound). The Vita: newlib's heap less 64 MB.
inline std::size_t heap_ceiling_default() {
#if defined(__vita__)
#if defined(B3_VITA_HEAP_MB)
    const int heap_mb = B3_VITA_HEAP_MB;
#else
    const int heap_mb = 224;
#endif
    // B3NATIVE_LOAD_ARENA 1: the carved block is not the heap's (heap_used leaves it out): the bound with it
    const std::size_t b = std::size_t(std::max(0, heap_mb - 64)) << 20, cut = loadarena::carved();
    return b > cut ? b - cut : 0;
#else
    return 0;
#endif
}

// a worker's own scratch (a GS memory for the raster decodes: 4 MB, made at its first job)
struct Scratch {
    std::unique_ptr<b3asset::GsMemory> gs_;
    b3asset::GsMemory& gs() {
        if (!gs_) gs_ = std::make_unique<b3asset::GsMemory>();
        return *gs_;
    }
};

class Pool {
public:
    using Job = std::function<void(Scratch&)>;
    // `threads` workers; on the Vita each pinned to `mask` (0: no pin) at priority `prio` (0: as created)
    Pool(int threads, unsigned mask, int prio) : mask_(mask), prio_(prio) {
        for (int i = 0; i < threads; ++i) {
#if defined(__vita__)
            pthread_attr_t a;
            pthread_attr_init(&a);
            pthread_attr_setstacksize(&a, std::size_t{1} << 20);
            pthread_t t;
            if (pthread_create(&t, &a, [](void* p) -> void* { static_cast<Pool*>(p)->run(); return nullptr; }, this) == 0) th_.push_back(t);
            pthread_attr_destroy(&a);
#else
            th_.emplace_back([this] { run(); });
#endif
        }
    }
    ~Pool() {
        {
            std::lock_guard<std::mutex> l(mu_);
            stop_ = true;
        }
        cv_.notify_all();
#if defined(__vita__)
        for (pthread_t t : th_) pthread_join(t, nullptr);
#else
        for (auto& t : th_) t.join();
#endif
    }
    int threads() const { return int(th_.size()); }
    void submit(Job j) {
        {
            std::lock_guard<std::mutex> l(mu_);
            q_.push_back(std::move(j));
            ++submitted_;
        }
        cv_.notify_one();
    }
    // the caller runs queued jobs too, and returns when none is queued or running
    void help_until_idle(Scratch& s) {
        std::unique_lock<std::mutex> l(mu_);
        for (;;) {
            if (!q_.empty()) {
                Job j = std::move(q_.front());
                q_.pop_front();
                ++running_;
                l.unlock();
                run_one(j, s);
                l.lock();
                if (--running_ == 0 && q_.empty()) idle_cv_.notify_all();
                continue;
            }
            if (running_ == 0) return;
            idle_cv_.wait(l);
        }
    }
    std::uint64_t submitted() const { return submitted_; }
    int failed() const { return failed_.load(); }   // jobs that threw
    double job_ms() const { return double(job_ns_.load()) / 1e6; }
    unsigned mask() const { return mask_; }
    int prio() const { return prio_now_.load(); }

private:
    void run_one(Job& j, Scratch& s) {
        const std::uint64_t t0 = now_ns();
        // a route load's job fills the load arena (a car job names the route arena itself); off: nothing
        loadarena::Scope arena(loadarena::kLoad);
        try {   // a job that throws (std::bad_alloc) leaves its work to the render thread
            j(s);
        } catch (...) {
            ++failed_;
        }
        job_ns_ += now_ns() - t0;
    }
    void run() {
#if defined(__vita__)
        if (mask_ && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask_)) < 0 && (mask_ & 0x80000u))
            sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask_ & ~0x80000u));   // (core 3 refused: the others)
        if (prio_ >= 64 && prio_ <= 191 && sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, prio_) >= 0) prio_now_ = prio_;
        b3live::thread_label("route_pool");   // the meter's thread map
#endif
        Scratch s;
        std::unique_lock<std::mutex> l(mu_);
        for (;;) {
            if (!q_.empty()) {
                Job j = std::move(q_.front());
                q_.pop_front();
                ++running_;
                l.unlock();
                run_one(j, s);
                l.lock();
                if (--running_ == 0 && q_.empty()) idle_cv_.notify_all();
                continue;
            }
            if (stop_) return;
            cv_.wait(l);
        }
    }
    std::mutex mu_;
    std::condition_variable cv_, idle_cv_;
    std::deque<Job> q_;
    int running_ = 0;
    bool stop_ = false;
    std::uint64_t submitted_ = 0;
    std::atomic<std::uint64_t> job_ns_{0};
    std::atomic<int> failed_{0};
    unsigned mask_ = 0;
    int prio_ = 0;
    std::atomic<int> prio_now_{0};
#if defined(__vita__)
    std::vector<pthread_t> th_;
#else
    std::vector<std::thread> th_;
#endif
};

// one car model's CPU half (View::car_model's two ways): how 1 = only its paint atlas (carpre1's paint share), how 2 =
// the whole model (read_car) with its textures converted
struct CarReady {
    int how = 0;
    b3view::ReadyTexture atlas;
    b3asset::Model model;
    int block = -1;
    std::vector<b3view::ReadyTexture> tex;
};
using CarKey = std::tuple<int, int, int>;   // (file, paint, block) as View::car_models keys them

// one route load's workers and what they made for the render thread
struct Load {
    const b3gfx::Device* dev = nullptr;
    std::unique_ptr<Pool> pool;
    int base_prio = 0;                        // the creating (render) thread's priority (the Vita)
    std::size_t budget = 0;                   // converted bytes held at most
    std::atomic<std::size_t> held{0};         // converted bytes held now (route textures and car models)
    // the heap bound (bytes; 0: none), a job's own allowance, the decode thread's reserve while it reads the models,
    // the jobs refused or dropped by the bound, the highest heap the checks saw
    std::size_t ceiling = 0, job_reserve = 0, decode_mb_reserve = 0;
    std::atomic<std::size_t> decode_reserve{0};
    std::atomic<int> heap_over{0};
    std::atomic<std::size_t> heap_peak{0};
    std::atomic<int> tex_ready{0}, tex_over{0}, tex_failed{0};   // route textures converted / left (budget) / not decoded
    std::atomic<int> car_ready{0}, car_failed{0};
    std::mutex mu;
    std::map<CarKey, CarReady> cars;          // by the normalised key
    std::map<int, std::vector<std::uint8_t>> car_files;   // file index -> its bytes (read by a worker)
    std::set<int> car_queue_done;             // the files whose queue jobs ended
    std::uint64_t t0 = 0;
    double car_set_ms = 0;                    // the car set's jobs: first start to last end (wall)
    std::atomic<std::uint64_t> car_first{0}, car_last{0};
    ~Load() { pool.reset(); }   // (the workers done before the rest goes)
    // the heap now (noted into heap_peak)
    std::size_t heap_now() {
        const std::size_t h = heap_used();
        std::size_t pk = heap_peak.load();
        while (h > pk && !heap_peak.compare_exchange_weak(pk, h)) {}
        return h;
    }
    // room for a job to start (its allowance and the decode's reserve under the bound).
    bool room() {
        if (loadarena::room_ok(job_reserve) == 1) return true;   // (no hole: the allocations go to the heap: its bound below)
        if (!ceiling) return true;
        if (heap_now() + job_reserve + decode_reserve.load() <= ceiling) return true;
        ++heap_over;
        return false;
    }
    // try to hold `bytes` more (false: over the budget or, the heap over its bound: nothing held). The bytes are
    // allocated already: the heap with them (and the decode's reserve) must still be under the bound.
    bool take(std::size_t bytes) {
        // while the thread's arena still has a job's room the bytes are in it (not the heap's concern)
        if (ceiling && loadarena::room_ok(job_reserve) != 1 && heap_now() + decode_reserve.load() > ceiling) {
            ++heap_over;
            return false;
        }
        std::size_t cur = held.load();
        while (cur + bytes <= budget)
            if (held.compare_exchange_weak(cur, cur + bytes)) return true;
        return false;
    }
    void note_car_time() {
        const std::uint64_t t = now_ns();
        std::uint64_t z = 0;
        car_first.compare_exchange_strong(z, t);
        std::uint64_t l = car_last.load();
        while (t > l && !car_last.compare_exchange_weak(l, t)) {}
    }
};

// the calling thread's priority (the Vita; 0 elsewhere)
inline int current_prio() {
#if defined(__vita__)
    return sceKernelGetThreadCurrentPriority();
#else
    return 0;
#endif
}

// a Load with its pool, placed as the switches say (`base_prio`: the creating (render) thread's priority on the Vita)
inline std::shared_ptr<Load> make_load(const b3gfx::Device* dev, int base_prio) {
    auto L = std::make_shared<Load>();
    L->dev = dev;
    L->t0 = now_ns();
    L->base_prio = base_prio;
    L->budget = std::size_t(std::max(0, env_int("B3NATIVE_FAST_ROUTE_MB", 64))) << 20;
    {   // the heap bound
        const int c = env_int("B3NATIVE_FAST_ROUTE_HEAP_MB", -1);
        L->ceiling = c >= 0 ? std::size_t(c) << 20 : heap_ceiling_default();
        L->job_reserve = std::size_t(std::max(0, env_int("B3NATIVE_FAST_ROUTE_JOB_MB", 4))) << 20;
        L->decode_mb_reserve = std::size_t(std::max(0, env_int("B3NATIVE_FAST_ROUTE_DECODE_MB", 24))) << 20;
    }
    const int n = std::max(0, env_int("B3NATIVE_FAST_ROUTE_THREADS", 3));
    unsigned mask = 0;
    int prio = 0;
#if defined(__vita__)
    mask = b3live::core_spec(std::getenv("B3NATIVE_FAST_ROUTE_CORE"), "0123").mask;
    prio = base_prio > 0 ? base_prio + env_int("B3NATIVE_FAST_ROUTE_PRIO", 2) : 0;
#else
    (void)base_prio;
#endif
    L->pool = std::make_unique<Pool>(n, mask, prio);
    L->decode_reserve = L->decode_mb_reserve;   // until prepare_track's models are read
    return L;
}

// the pool's jobs all done before the scope's end, also when it is left by a throw (the jobs point into the decode's
// TrackPrep and its locals); the decode's reserve dropped
struct DrainGuard {
    Load* L = nullptr;
    ~DrainGuard() {
        if (!L || !L->pool) return;
        try {
            Scratch s;
            L->pool->help_until_idle(s);
        } catch (...) {
        }
        L->decode_reserve = 0;
    }
};

// the route's decode thread (the load's critical path: the files, the models, then the textures' jobs): on the Vita one
// step below the render thread, above the workers, on their cores
template <class F>
inline void place_decode_thread(const Load& L, F&& fallback) {
#if defined(__vita__)
    const unsigned mask = b3live::core_spec(std::getenv("B3NATIVE_FAST_ROUTE_CORE"), "0123").mask;
    if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0 && (mask & 0x80000u))
        sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask & ~0x80000u));
    if (L.base_prio > 0 && L.base_prio + 1 <= 191) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, L.base_prio + 1);
    else fallback();
#else
    (void)L;
    fallback();
#endif
}

}  // namespace fastroute
}  // namespace b3replay

#endif
