// r9B: the tick-prep worker, one persistent thread that builds parts of a frame's draw list while the render thread
// builds the rest
#ifndef B3REPLAY_PREPWORKER_H
#define B3REPLAY_PREPWORKER_H

#include "b3live/core_mask.h"
#include "b3live/fe_cores.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#if defined(__vita__)
#include <pthread.h>
#include <psp2/kernel/threadmgr.h>
#endif

namespace b3replay {

class PrepWorker {
public:
    // view.h prep_hud_worker: a second worker for the HUD's jobs takes its core list from `core_env` (unset or empty:
    // B3NATIVE_PREP_CORE's) and its own thread label
    explicit PrepWorker(const char* core_env = nullptr, const char* label = "prep") : core_env_(core_env), label_(label ? label : "prep") {
#if defined(__vita__)
        base_prio_ = sceKernelGetThreadCurrentPriority();
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, std::size_t{512} << 10);
        joinable_ = pthread_create(&th_, &a, [](void* p) -> void* { static_cast<PrepWorker*>(p)->run(); return nullptr; }, this) == 0;
        pthread_attr_destroy(&a);
#else
        th_ = std::thread([this] { run(); });
        joinable_ = true;
#endif
    }
    ~PrepWorker() {
        {
            std::lock_guard<std::mutex> l(mu_);
            stop_ = true;
        }
        cv_.notify_one();
        if (!joinable_) return;
#if defined(__vita__)
        pthread_join(th_, nullptr);
#else
        th_.join();
#endif
    }
    PrepWorker(const PrepWorker&) = delete;
    PrepWorker& operator=(const PrepWorker&) = delete;
    bool ok() const { return joinable_; }
    // B3NATIVE_PREP_RAISE_SAFE: the core mask place() applied (0: not pinned, or not placed yet)
    unsigned mask() const { return mask_.load(std::memory_order_relaxed); }
    // view.h prep_pull: the worker's thread id (-1 until its thread has started; elsewhere than the Vita -1)
    int thid() {
        std::lock_guard<std::mutex> l(mu_);
        return thid_;
    }
    unsigned long long wakes() {   // submit_at calls that raised the worker
        std::lock_guard<std::mutex> l(mu_);
        return wakes_;
    }

    std::future<void> submit(std::function<void()> f) {
        auto task = std::make_shared<std::packaged_task<void()>>(std::move(f));
        std::future<void> fut = task->get_future();
        if (!joinable_) { (*task)(); return fut; }   // no thread: in place
        {
            std::lock_guard<std::mutex> l(mu_);
            q_.emplace_back([task] { (*task)(); });
        }
        cv_.notify_one();
        return fut;
    }
    // view.h prep_wake, B3NATIVE_PREP_WAKE: submit() with the worker raised to `prio` (64..191, above its own resting
    // priority) before it is woken, so the wake competes at `prio` and not at its resting priority.
    std::future<void> submit_at(std::function<void()> f, int prio) {
#if defined(__vita__)
        auto task = std::make_shared<std::packaged_task<void()>>(std::move(f));
        std::future<void> fut = task->get_future();
        if (!joinable_) { (*task)(); return fut; }   // no thread: in place
        {
            std::lock_guard<std::mutex> l(mu_);
            q_.emplace_back([task] { (*task)(); });
            wake_used_ = true;
            if (thid_ >= 0 && rest_prio_ > 0 && prio >= 64 && prio <= 191 && prio < rest_prio_ &&
                sceKernelChangeThreadPriority(thid_, prio) >= 0) {
                boosted_ = true;
                boost_prio_ = prio;
                ++wakes_;
            }
        }
        cv_.notify_one();
        return fut;
#else
        (void)prio;
        return submit(std::move(f));
#endif
    }

private:
    void place() {
#if defined(__vita__)
#ifndef SCE_KERNEL_CPU_MASK_USER_3
#define SCE_KERNEL_CPU_MASK_USER_3 0x00080000
#endif
        // B3NATIVE_PREP_CORE takes several digits too (b3live/core_mask.h); a refused mask with core 3 in it: core 3
        // replaced by core 2
        const char* own_cores = core_env_ ? std::getenv(core_env_) : nullptr;
        const b3live::CoreSpec spec = b3live::core_spec(own_cores && *own_cores ? own_cores : std::getenv("B3NATIVE_PREP_CORE"), "3");
        unsigned mask = spec.mask;
        if (mask && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(mask)) < 0) {
            const unsigned alt = (mask & 0x80000u) ? ((mask & ~0x80000u) | 0x40000u) : 0u;
            mask = alt && sceKernelChangeThreadCpuAffinityMask(SCE_KERNEL_THREAD_ID_SELF, int(alt)) >= 0 ? alt : 0u;
        }
        mask_.store(mask, std::memory_order_relaxed);   // CRASH60-D B (mask())
        char ctext[16];
        int want = base_prio_;
        if (const char* e = std::getenv("B3NATIVE_PREP_PRIO"); e && *e) want = base_prio_ + std::atoi(e);
        if (const char* e = std::getenv("B3NATIVE_PREP_PRIO_AT"); e && *e) want = std::atoi(e);
        if (want != base_prio_ && want >= 64 && want <= 191) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, want);
        // B3NATIVE_PREP_RAISE_SAFE (view.cpp steal_submit) said on this line too
        const char* rs = std::getenv("B3NATIVE_PREP_RAISE_SAFE");
        const int rsv = rs && *rs ? std::atoi(rs) : 0;
        std::printf("[b3live] tick-prep worker (r9B%s): core %s, priority %d (the render thread's %d)%s\n",
                    std::strcmp(label_, "prep") == 0 ? "" : "; HEAVY-VIEW H1: the HUD jobs' own worker", b3live::core_text(mask, ctext),
                    sceKernelGetThreadCurrentPriority(), base_prio_,
                    rsv <= 0                ? ""
                    : !(mask & 0x20000u)    ? "; PREP_RAISE_SAFE on, core 1 not in the mask: inert"
                    : rsv == 1              ? "; PREP_RAISE_SAFE 1: no raise on core 1, raised jobs kept off core 1"
                                            : "; PREP_RAISE_SAFE 2: raised only on core 3 and kept there, core 0 / 1 jobs unraised");
        std::fflush(stdout);
        b3live::thread_label(label_);   // the meter's thread map ("prephud" for the HUD jobs' worker)
        // b3live/fe_cores.h: outside a race core 0 too, at B3NATIVE_FE_PREP_PRIO (default 162: below the game thread,
        // the movie worker and the feed decoder there)
        int fe_prio = 162;
        if (const char* e = std::getenv("B3NATIVE_FE_PREP_PRIO"); e && *e) fe_prio = std::atoi(e);
        fe_place_.set("tick-prep worker", mask, sceKernelGetThreadCurrentPriority(), fe_prio);
        // B3NATIVE_FE_PREP_CORES=<cores>, default unset: FE-4's own cores + core 0: the front end's cores for this
        // worker.
        if (const char* e = std::getenv("B3NATIVE_FE_PREP_CORES"); e && *e && mask) {
            const unsigned m = b3live::core_spec(e, "3").mask;
            if (m) fe_place_.fe_mask = m;
            std::printf("[b3live] PLAY-3 tick-prep worker's front-end cores (B3NATIVE_FE_PREP_CORES %s): %s\n", e, b3live::core_text(fe_place_.fe_mask, ctext));
        }
        // b3live/fe_cores.h prep_away_mask: on a front-end frame whose HUD has globes, these cores instead
        if (const unsigned away = b3live::fe_cores::prep_away_mask(); away && mask) {
            fe_place_.away_mask = away;
            char atext[16];
            std::printf("[b3live] MENU-30 G5 tick-prep worker's front-end cores with globes (B3NATIVE_FE_PREP_AWAY %s): %s (else %s)\n",
                        std::getenv("B3NATIVE_FE_PREP_AWAY"), b3live::core_text(away, atext), b3live::core_text(fe_place_.fe_mask, ctext));
        }
#endif
    }
    void run() {
        place();
#if defined(__vita__)
        {
            std::lock_guard<std::mutex> l(mu_);
            thid_ = sceKernelGetThreadId();   // RACE-60 F2 (submit_at)
        }
#endif
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> l(mu_);
#if defined(__vita__)
                if (wake_used_) {   // idle again: the resting priority back (if submit_at raised it), then noted
                    if (boosted_ && q_.empty()) {
                        if (sceKernelGetThreadCurrentPriority() == boost_prio_) sceKernelChangeThreadPriority(SCE_KERNEL_THREAD_ID_SELF, rest_prio_);
                        boosted_ = false;
                    }
                    if (!boosted_) rest_prio_ = sceKernelGetThreadCurrentPriority();
                }
#endif
                cv_.wait(l, [this] { return stop_ || !q_.empty(); });
                if (q_.empty()) return;   // stop with nothing left
                job = std::move(q_.front());
                q_.pop_front();
            }
            fe_place_.apply();
            job();
        }
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> q_;
    bool stop_ = false;
    bool joinable_ = false;
    int base_prio_ = 0;
    // the worker's thread id, its resting priority (read when idle and not raised), whether submit_at raised it and to
    // what, submits that did
    int thid_ = -1, rest_prio_ = 0, boost_prio_ = 0;
    bool wake_used_ = false, boosted_ = false;
    unsigned long long wakes_ = 0;
    std::atomic<unsigned> mask_{0};   // CRASH60-D B (place(); mask())
    const char* core_env_ = nullptr;   // the core list's variable (null: B3NATIVE_PREP_CORE)
    const char* label_ = "prep";       // the thread label
    b3live::fe_cores::Placement fe_place_;
#if defined(__vita__)
    pthread_t th_{};
#else
    std::thread th_;
#endif
};

}  // namespace b3replay

#endif
